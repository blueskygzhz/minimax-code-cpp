#include "agent-modules/segment-compaction/rebuild.h"

#include <ctime>

#include <nlohmann/json.hpp>

#include "agent-modules/context-manager/compaction.h"
#include "agent-modules/context-manager/token_estimator.h"
#include "shared/strings.h"

namespace mcode::agent_modules::segment_compaction {
namespace {

#include "tables/segment_texts.inc"

namespace ar = agent_runtime;

std::string TextOfMessage(const ar::AssistantMessage& message) {
  std::string text;
  for (const ar::ContentBlock& block : message.content) {
    if (const auto* part = std::get_if<ar::TextBlock>(&block)) text += part->text;
  }
  return text;
}

// The message without its thinking blocks; false when an assistant message is left empty.
bool StripThinking(const ar::Message& message, ar::Message& out) {
  const auto* assistant = std::get_if<ar::AssistantMessage>(&message);
  if (assistant == nullptr) {
    out = message;
    return true;
  }
  ar::AssistantMessage copy = *assistant;
  copy.content.clear();
  for (const ar::ContentBlock& block : assistant->content) {
    if (std::holds_alternative<ar::ThinkingBlock>(block)) continue;
    copy.content.push_back(block);
  }
  if (copy.content.empty()) return false;
  out = std::move(copy);
  return true;
}

bool IsSummary(const ar::Message& message) {
  return context_manager::IsCompactionSummaryMessage(message);
}

// The largest prefix of `text`, cut at a code point boundary, whose estimate fits the budget.
std::string LargestFittingPrefix(const std::string& text, std::int64_t budget_tokens) {
  std::vector<std::size_t> bounds = {0};
  for (std::size_t i = 1; i <= text.size(); ++i) {
    if (i == text.size() || (static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) {
      bounds.push_back(i);
    }
  }
  std::size_t low = 0;
  std::size_t high = bounds.size() - 1;
  while (low < high) {
    const std::size_t mid = (low + high + 1) / 2;
    if (context_manager::EstimateTextTokens(text.substr(0, bounds[mid])) <= budget_tokens) {
      low = mid;
    } else {
      high = mid - 1;
    }
  }
  return text.substr(0, bounds[low]);
}

}  // namespace

std::vector<ar::Message> IsolatedTranscript(const std::vector<ar::Message>& covered) {
  std::vector<ar::Message> out;
  for (const ar::Message& message : covered) {
    ar::Message stripped;
    if (StripThinking(message, stripped)) out.push_back(std::move(stripped));
  }
  return out;
}

std::vector<ControlIndexLine> BuildMessageIndex(const std::vector<ar::Message>& covered) {
  std::vector<ControlIndexLine> index;
  for (const ar::Message& message : covered) {
    if (const auto* user = std::get_if<ar::UserMessage>(&message)) {
      if (IsSummary(message)) continue;
      index.push_back(ControlIndexLine{static_cast<int>(index.size()) + 1, "user", user->text});
      continue;
    }
    if (const auto* assistant = std::get_if<ar::AssistantMessage>(&message)) {
      const std::string text = TextOfMessage(*assistant);
      if (shared::Trim(text).empty()) continue;
      index.push_back(
          ControlIndexLine{static_cast<int>(index.size()) + 1, "coordinator", text});
    }
  }
  return index;
}

std::string CutSummaryToBudget(const std::string& summary, std::int64_t budget_tokens) {
  if (context_manager::EstimateTextTokens(summary) <= budget_tokens) return summary;
  return LargestFittingPrefix(summary, budget_tokens) + "\n" + kHandoffSummaryCutNote;
}

std::string RenderSummary(const std::vector<CheckpointSection>& sections) {
  std::vector<std::string> lines;
  for (const CheckpointSection& section : sections) {
    lines.push_back("### " + section.heading);
    lines.push_back(section.body);
  }
  return shared::Join(lines, "\n");
}

std::string RenderHandoffHeader(const std::string& summary, std::int64_t started_at_ms,
                                const std::int64_t* last_turn_at_ms) {
  std::string time_line = "本段开始：" + FormatTime(started_at_ms);
  if (last_turn_at_ms != nullptr) time_line += "；上一轮：" + FormatTime(*last_turn_at_ms);
  const std::vector<std::string> lines = {
      kHandoffOpen,
      kHandoffPreamble,
      "",
      kHandoffSummaryHeading,
      summary,
      "",
      kHandoffRetrievalHeading,
      kRetrievalHint,
      "",
      kHandoffTimeHeading,
      time_line,
      kHandoffClose,
  };
  return shared::Join(lines, "\n");
}

std::vector<ar::Message> RetainRecentTurns(const std::vector<ar::Message>& covered,
                                           std::int64_t budget_tokens) {
  // Turn starts: each user message that is not an earlier summary.
  std::vector<std::size_t> starts;
  for (std::size_t i = 0; i < covered.size(); ++i) {
    if (std::holds_alternative<ar::UserMessage>(covered[i]) && !IsSummary(covered[i])) {
      starts.push_back(i);
    }
  }
  std::vector<std::size_t> kept_starts;
  std::size_t end = covered.size();
  std::int64_t used = 0;
  for (std::size_t s = starts.size(); s-- > 0;) {
    const std::size_t begin = starts[s];
    std::vector<ar::Message> turn;
    for (std::size_t i = begin; i < end; ++i) {
      ar::Message stripped;
      if (StripThinking(covered[i], stripped)) turn.push_back(std::move(stripped));
    }
    const std::int64_t cost = context_manager::EstimateMessages(turn);
    if (used + cost > budget_tokens) break;
    used += cost;
    kept_starts.push_back(begin);
    end = begin;
  }
  std::vector<ar::Message> retained;
  if (kept_starts.empty()) return retained;
  const std::size_t first = kept_starts.back();
  for (std::size_t i = first; i < covered.size(); ++i) {
    if (IsSummary(covered[i])) continue;
    ar::Message stripped;
    if (StripThinking(covered[i], stripped)) retained.push_back(std::move(stripped));
  }
  return retained;
}

std::string FormatTime(std::int64_t ms) {
  const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
  std::tm local{};
  localtime_r(&seconds, &local);
  char buffer[32];
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &local);
  return buffer;
}

std::string ResetNote(const std::string& reset_at,
                      const std::optional<std::vector<ResetUnrepliedMessage>>& unreplied) {
  std::vector<std::string> lines = {
      kResetNoteOpenPrefix + reset_at + kResetNoteOpenSuffix,
  };
  if (!unreplied) {
    lines.push_back(kResetNoteUnreadableLine);
  } else if (unreplied->empty()) {
    lines.push_back(kResetNoteNoneLine);
  } else {
    lines.push_back(kResetNoteUnrepliedLine);
    for (const ResetUnrepliedMessage& item : *unreplied) {
      lines.push_back("- 消息 " + item.message_id + "：" + item.preview);
    }
  }
  return shared::Join(lines, "\n");
}

std::string RenderNoSummaryHeader(std::int64_t started_at_ms) {
  return RenderHandoffHeader(kHandoffNoSummary, started_at_ms, nullptr);
}

std::string RenderResetHeader(const std::string& reset_note, std::int64_t started_at_ms) {
  const std::vector<std::string> lines = {
      kHandoffOpen,
      kHandoffPreamble,
      "",
      kHandoffSummaryHeading,
      kHandoffResetNoSummary,
      "",
      kHandoffRetrievalHeading,
      kRetrievalHint,
      "",
      kHandoffTimeHeading,
      "本段开始：" + FormatTime(started_at_ms),
      "",
      kHandoffResetHeading,
      reset_note,
      kHandoffClose,
  };
  return shared::Join(lines, "\n");
}

std::string Fingerprint(const std::vector<ar::Message>& messages) {
  nlohmann::json out = nlohmann::json::array();
  for (const ar::Message& message : messages) {
    if (const auto* user = std::get_if<ar::UserMessage>(&message)) {
      out.push_back({{"u", user->text}, {"t", user->timestamp_ms}});
    } else if (const auto* assistant = std::get_if<ar::AssistantMessage>(&message)) {
      nlohmann::json blocks = nlohmann::json::array();
      for (const ar::ContentBlock& block : assistant->content) {
        if (const auto* text = std::get_if<ar::TextBlock>(&block)) {
          blocks.push_back({{"x", text->text}});
        } else if (const auto* thinking = std::get_if<ar::ThinkingBlock>(&block)) {
          blocks.push_back({{"k", thinking->thinking}});
        } else if (const auto* call = std::get_if<ar::ToolCallBlock>(&block)) {
          blocks.push_back({{"c", call->id}, {"n", call->name}, {"a", call->arguments.dump()}});
        }
      }
      out.push_back({{"a", blocks},
                     {"s", ar::ToString(assistant->stop_reason)},
                     {"t", assistant->timestamp_ms}});
    } else if (const auto* result = std::get_if<ar::ToolResultMessage>(&message)) {
      out.push_back({{"r", result->tool_call_id},
                     {"n", result->tool_name},
                     {"x", result->text},
                     {"e", result->is_error},
                     {"t", result->timestamp_ms}});
    }
  }
  return out.dump();
}

}  // namespace mcode::agent_modules::segment_compaction
