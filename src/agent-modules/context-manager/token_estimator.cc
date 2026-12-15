#include "agent-modules/context-manager/token_estimator.h"

#include <algorithm>
#include <limits>
#include <optional>

#include "agent-modules/context-manager/o200k_bpe.h"
#include "agent-modules/context-manager/unicode_classes.h"

namespace mcode::agent_modules::context_manager {
namespace {

// packages/agent-modules/context-manager/src/token-estimator.ts
constexpr std::int64_t kMessageOverhead = 4;
// Longest letter run (code points) before the text takes the UTF-8 byte bound.
// A text up to kMaxExactSymbolRunChars UTF-16 units is counted in one call.
constexpr std::size_t kMaxExactTokenizerChars = 4096;
constexpr std::size_t kMaxExactSymbolRunChars = 256;

enum CharClass : int {
  kSpaceClass = 1,
  kLetterClass = 2,
  kNumberClass = 3,
  kMarkClass = 4,
  kSymbolClass = 5,
};

int ClassifyCharacter(char32_t c) {
  if (unicode::IsJsWhitespace(c)) return kSpaceClass;
  if (unicode::IsLetter(c)) return kLetterClass;
  if (unicode::IsNumber(c)) return kNumberClass;
  if (unicode::IsMark(c)) return kMarkClass;
  return kSymbolClass;
}

// A combining mark extends a letter or symbol piece and otherwise starts a letter piece.
int PieceClassOf(int char_class, int previous_piece_class) {
  if (char_class != kMarkClass) return char_class;
  return previous_piece_class == kSymbolClass ? kSymbolClass : kLetterClass;
}

std::size_t MaxRunLength(int piece_class) {
  if (piece_class == kNumberClass) return std::numeric_limits<std::size_t>::max();
  if (piece_class == kLetterClass) return kMaxExactTokenizerChars;
  return kMaxExactSymbolRunChars;
}

std::size_t Utf16Length(const unicode::DecodedText& decoded) {
  std::size_t units = 0;
  for (char32_t c : decoded.code_points) units += c >= 0x10000 ? 2 : 1;
  return units;
}

// Mirrors splitIntoBoundedRuns: segments that keep every o200k pre-tokenizer
// piece within a bounded length. nullopt: a letter run is too long, so the
// text takes the UTF-8 byte bound.
std::optional<std::vector<std::string>> SplitIntoBoundedRuns(const std::string& text) {
  const unicode::DecodedText decoded = unicode::DecodeUtf8(text);
  std::vector<std::string> segments;
  std::size_t segment_start = 0;
  std::size_t alphanumeric_run = 0;
  int piece_class = 0;
  std::size_t run_length = 0;
  for (std::size_t i = 0; i < decoded.code_points.size(); ++i) {
    const std::size_t offset = decoded.offsets[i];
    const int char_class = ClassifyCharacter(decoded.code_points[i]);
    if (char_class == kLetterClass || char_class == kNumberClass) {
      ++alphanumeric_run;
      if (alphanumeric_run > kMaxExactTokenizerChars) return std::nullopt;
    } else {
      alphanumeric_run = 0;
    }
    const int next_piece_class = PieceClassOf(char_class, piece_class);
    run_length = next_piece_class == piece_class ? run_length + 1 : 1;
    piece_class = next_piece_class;
    if (run_length > MaxRunLength(piece_class)) {
      segments.push_back(text.substr(segment_start, offset - segment_start));
      segment_start = offset;
      run_length = 1;
    }
  }
  segments.push_back(text.substr(segment_start));
  return segments;
}

// BpeTokenEstimator.countBoundedExactTokens; nullopt selects the byte bound
// (an oversized letter run, or the tokenizer throwing).
std::optional<std::int64_t> CountBoundedExactTokens(const std::string& text) {
  if (Utf16Length(unicode::DecodeUtf8(text)) <= kMaxExactSymbolRunChars) {
    return o200k::CountTokens(text);
  }
  const std::optional<std::vector<std::string>> segments = SplitIntoBoundedRuns(text);
  if (!segments) return std::nullopt;
  std::int64_t tokens = 0;
  for (const std::string& segment : *segments) {
    const std::optional<std::int64_t> count = o200k::CountTokens(segment);
    if (!count) return std::nullopt;
    tokens += *count;
  }
  return tokens;
}

std::int64_t EstimateSingleTool(const agent_runtime::ToolSpec& tool) {
  // estimatePiContextTokens joins name, description and parameters with newlines.
  return EstimateTextTokens(tool.name + "\n" + tool.description + "\n" + tool.parameters.dump());
}

std::int64_t EstimateBlock(const agent_runtime::ContentBlock& block) {
  if (const auto* text = std::get_if<agent_runtime::TextBlock>(&block)) {
    return EstimateTextTokens(text->text);
  }
  if (const auto* thinking = std::get_if<agent_runtime::ThinkingBlock>(&block)) {
    return EstimateTextTokens(thinking->thinking);
  }
  const auto& call = std::get<agent_runtime::ToolCallBlock>(block);
  return EstimateTextTokens(call.name) + EstimateTextTokens(call.arguments.dump());
}

// Usage of an assistant message that anchors the context (getAssistantUsage /
// calculateContextTokens): an aborted or failed response anchors nothing.
std::int64_t AnchorTokens(const agent_runtime::AssistantMessage& message) {
  if (message.stop_reason == agent_runtime::StopReason::kError ||
      message.stop_reason == agent_runtime::StopReason::kAborted) {
    return 0;
  }
  const agent_runtime::Usage& usage = message.usage;
  if (usage.total_tokens > 0) return usage.total_tokens;
  return usage.input + usage.output + usage.cache_read + usage.cache_write;
}

}  // namespace

std::int64_t EstimateTextTokens(const std::string& text) {
  if (text.empty()) return 0;
  const std::optional<std::int64_t> tokens = CountBoundedExactTokens(text);
  if (!tokens) return static_cast<std::int64_t>(text.size());
  return *tokens;
}

std::int64_t EstimateMessageTokens(const agent_runtime::Message& message) {
  std::int64_t tokens = kMessageOverhead;
  if (const auto* user = std::get_if<agent_runtime::UserMessage>(&message)) {
    tokens += EstimateTextTokens(user->text);
  } else if (const auto* assistant = std::get_if<agent_runtime::AssistantMessage>(&message)) {
    for (const auto& block : assistant->content) tokens += EstimateBlock(block);
  } else {
    // toolResult: the content only; the tool name is not part of the content.
    tokens += EstimateTextTokens(std::get<agent_runtime::ToolResultMessage>(message).text);
  }
  return tokens;
}

std::int64_t EstimateMessages(const std::vector<agent_runtime::Message>& messages) {
  std::int64_t tokens = 0;
  for (const auto& message : messages) tokens += EstimateMessageTokens(message);
  return tokens;
}

Estimate EstimateContext(const agent_runtime::Context& context) {
  Estimate estimate;
  std::int64_t prefix = 0;
  int last_usage = -1;
  for (std::size_t i = 0; i < context.messages.size(); ++i) {
    const auto* assistant = std::get_if<agent_runtime::AssistantMessage>(&context.messages[i]);
    if (assistant == nullptr) continue;
    const std::int64_t anchor = AnchorTokens(*assistant);
    if (anchor > 0) {
      prefix = anchor;
      last_usage = static_cast<int>(i);
    }
  }
  estimate.last_usage_index = last_usage;
  estimate.usage_tokens = prefix;
  std::int64_t trailing = 0;
  const std::size_t start = last_usage < 0 ? 0 : static_cast<std::size_t>(last_usage) + 1;
  for (std::size_t i = start; i < context.messages.size(); ++i) {
    trailing += EstimateMessageTokens(context.messages[i]);
  }
  std::int64_t fixed = EstimateTextTokens(context.system_prompt);
  for (const auto& tool : context.tools) fixed += EstimateSingleTool(tool);
  estimate.trailing_tokens = trailing + fixed;
  estimate.tokens = prefix + estimate.trailing_tokens;
  return estimate;
}

}  // namespace mcode::agent_modules::context_manager
