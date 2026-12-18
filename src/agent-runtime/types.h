#pragma once

// Message and tool model shared by providers and the agent loop.
// Mirrors the shape of @earendil-works/pi-ai (packages/ai/src/types.ts) for the
// subset used by the core loop: text, thinking and tool-call blocks, plus
// tool-result messages. Image content is not ported yet.

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

namespace mcode::agent_runtime {

struct TextBlock {
  std::string text;
};

struct ThinkingBlock {
  std::string thinking;
  // Anthropic requires the opaque signature to replay a thinking block. Empty
  // means the block predates signature capture or came from another provider.
  std::optional<std::string> thinking_signature;
  // Anthropic's redacted_thinking payload is stored in thinking_signature; the
  // display text is only a placeholder and must never be sent as plain text.
  bool redacted = false;
};

struct ToolCallBlock {
  std::string id;
  std::string name;
  nlohmann::json arguments = nlohmann::json::object();
};

using ContentBlock = std::variant<TextBlock, ThinkingBlock, ToolCallBlock>;

struct Usage {
  std::int64_t input = 0;
  std::int64_t output = 0;
  std::int64_t cache_read = 0;
  std::int64_t cache_write = 0;
  std::int64_t reasoning = 0;
  std::int64_t total_tokens = 0;
};

enum class StopReason { kStop, kLength, kToolUse, kError, kAborted };

std::string ToString(StopReason reason);
StopReason StopReasonFromString(const std::string& value);

struct UserMessage {
  std::string text;
  std::int64_t timestamp_ms = 0;
};

struct AssistantMessage {
  std::vector<ContentBlock> content;
  std::string api;       // "openai-completions" | "anthropic-messages"
  std::string model;
  Usage usage;
  StopReason stop_reason = StopReason::kStop;
  std::optional<std::string> error_message;
  // HTTP status of the request that produced this message (0 when the
  // transport failed before a status line). Retry classification reads it.
  int http_status = 0;
  // Provider-requested delay before retrying, from a Retry-After header. Empty
  // means no valid header; zero is an explicit immediate retry.
  std::optional<std::int64_t> retry_after_ms;
  std::int64_t timestamp_ms = 0;
};

struct ToolResultMessage {
  std::string tool_call_id;
  std::string tool_name;
  std::string text;  // tool output
  bool is_error = false;
  std::int64_t timestamp_ms = 0;
  // Media the tool result carries beside its text: [{"mime", "data_base64"}]. Null when none.
  // Providers do not serialize it yet.
  nlohmann::json media;
};

using Message = std::variant<UserMessage, AssistantMessage, ToolResultMessage>;

struct ToolSpec {
  std::string name;
  std::string description;
  nlohmann::json parameters;  // JSON Schema object
};

struct Context {
  std::string system_prompt;
  std::vector<Message> messages;
  std::vector<ToolSpec> tools;
};

// Helpers for reading the content of an assistant message.
std::vector<const ToolCallBlock*> ToolCalls(const AssistantMessage& message);
std::string TextOf(const AssistantMessage& message);

std::int64_t NowMillis();

}  // namespace mcode::agent_runtime
