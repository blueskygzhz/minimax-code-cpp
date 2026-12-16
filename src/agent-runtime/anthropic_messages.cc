#include "agent-runtime/anthropic_messages.h"

#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>

#include "shared/strings.h"

namespace mcode::agent_runtime {
namespace {

using json = nlohmann::json;

constexpr const char* kAnthropicVersion = "2023-06-01";

std::string JoinUrl(const std::string& base, const std::string& path) {
  std::string root = base;
  while (!root.empty() && root.back() == '/') root.pop_back();
  return root + path;
}

bool SendSessionAffinityHeaders(const ModelConfig& model) {
  const bool detected = model.provider_id == "fireworks" ||
                        model.provider_id == "cloudflare-ai-gateway" ||
                        model.base_url.find("gateway.ai.cloudflare.com") != std::string::npos;
  return model.send_session_affinity_headers.value_or(detected);
}

bool SupportsCacheControlOnTools(const ModelConfig& model) {
  return model.supports_cache_control_on_tools.value_or(model.provider_id != "fireworks");
}

json EphemeralCacheControl() { return {{"type", "ephemeral"}}; }

StopReason MapStopReason(const std::string& reason, bool& is_error, std::string& error) {
  is_error = false;
  if (reason == "end_turn" || reason == "stop_sequence") return StopReason::kStop;
  if (reason == "max_tokens") return StopReason::kLength;
  if (reason == "tool_use") return StopReason::kToolUse;
  if (reason == "pause_turn") return StopReason::kStop;
  if (reason == "refusal") {
    is_error = true;
    error = "Model refused the request";
    return StopReason::kError;
  }
  if (reason == "sensitive") {
    is_error = true;
    error = "Anthropic marked the response as sensitive";
    return StopReason::kError;
  }
  is_error = true;
  error = "Unsupported Anthropic stop_reason: " + reason;
  return StopReason::kError;
}

json ConvertAssistant(const AssistantMessage& message) {
  json content = json::array();
  for (const auto& block : message.content) {
    if (const auto* text = std::get_if<TextBlock>(&block)) {
      if (!shared::Trim(text->text).empty()) {
        content.push_back({{"type", "text"}, {"text", text->text}});
      }
    } else if (const auto* thinking = std::get_if<ThinkingBlock>(&block)) {
      if (thinking->redacted) {
        if (!thinking->thinking_signature) {
          throw std::invalid_argument("redacted thinking block is missing opaque data");
        }
        content.push_back({{"type", "redacted_thinking"}, {"data", *thinking->thinking_signature}});
      } else {
        const bool has_signature = thinking->thinking_signature &&
                                   !shared::Trim(*thinking->thinking_signature).empty();
        const bool has_thinking = !shared::Trim(thinking->thinking).empty();
        if (!has_thinking && !has_signature) continue;
        if (has_signature) {
          content.push_back({{"type", "thinking"}, {"thinking", thinking->thinking},
                             {"signature", *thinking->thinking_signature}});
        } else {
          // Unsigned or empty-signature thinking cannot be replayed as a thinking block.
          // Match the provider's default compatibility behavior by preserving it as text.
          content.push_back({{"type", "text"}, {"text", thinking->thinking}});
        }
      }
    } else if (const auto* call = std::get_if<ToolCallBlock>(&block)) {
      content.push_back({{"type", "tool_use"}, {"id", call->id}, {"name", call->name},
                         {"input", call->arguments}});
    }
  }
  return {{"role", "assistant"}, {"content", content}};
}

json ToolResultBlock(const ToolResultMessage& message) {
  return {{"type", "tool_result"},
          {"tool_use_id", message.tool_call_id},
          {"content", message.text},
          {"is_error", message.is_error}};
}

class AnthropicMessagesSink : public StreamEventSink {
 public:
  AnthropicMessagesSink(ModelConfig model, StreamCallbacks callbacks)
      : model_(std::move(model)), callbacks_(std::move(callbacks)) {}

  void OnEvent(const std::string& event, const std::string& data) override {
    json payload = json::parse(data, nullptr, false);
    if (payload.is_discarded() || !payload.is_object()) return;
    const std::string type = payload.value("type", event);

    if (type == "message_start") {
      OnMessageStart(payload);
    } else if (type == "content_block_start") {
      OnBlockStart(payload);
    } else if (type == "content_block_delta") {
      OnBlockDelta(payload);
    } else if (type == "message_delta") {
      OnMessageDelta(payload);
    } else if (type == "message_stop") {
      done_ = true;
    } else if (type == "error") {
      const json err = payload.value("error", json::object());
      error_ = err.value("message", payload.dump());
    }
  }

  bool ShouldAbort() const override {
    return callbacks_.abort != nullptr && callbacks_.abort->load();
  }

  AssistantMessage Finish(int /*http_status*/) override {
    AssistantMessage out;
    out.api = ApiName(Api::kAnthropicMessages);
    out.model = model_.id;
    out.usage = usage_;
    out.timestamp_ms = NowMillis();

    for (auto& [index, block] : blocks_) {
      if (block.type == "text") {
        out.content.push_back(TextBlock{block.text});
      } else if (block.type == "thinking") {
        out.content.push_back(ThinkingBlock{block.text, block.signature, false});
      } else if (block.type == "redacted_thinking") {
        out.content.push_back(ThinkingBlock{"[Reasoning redacted]", block.data, true});
      } else if (block.type == "tool_use") {
        ToolCallBlock call;
        call.id = block.id;
        call.name = block.name;
        call.arguments = ParseInput(block.partial_json);
        out.content.push_back(std::move(call));
      }
    }

    if (!error_.empty()) {
      out.stop_reason = StopReason::kError;
      out.error_message = error_;
      return out;
    }
    if (!message_started_) {
      out.stop_reason = StopReason::kError;
      out.error_message = "Anthropic stream ended without message_start";
      return out;
    }
    if (!done_) {
      out.stop_reason = StopReason::kError;
      out.error_message = "Anthropic stream ended before message_stop";
      return out;
    }
    if (!stop_reason_ || stop_reason_->empty()) {
      out.stop_reason = StopReason::kError;
      out.error_message = "Anthropic stream ended without stop_reason";
      return out;
    }
    bool is_error = false;
    std::string error;
    out.stop_reason = MapStopReason(*stop_reason_, is_error, error);
    if (is_error) out.error_message = error;
    return out;
  }

 private:
  struct Block {
    std::string type;
    std::string text;
    std::string id;
    std::string name;
    std::string partial_json;
    std::optional<std::string> signature;
    std::string data;
  };

  void OnMessageStart(const json& payload) {
    if (!payload.contains("message") || !payload["message"].is_object()) {
      error_ = "Anthropic message_start is missing its message object";
      return;
    }
    message_started_ = true;
    const json& message = payload["message"];
    if (message.contains("usage") && message["usage"].is_object()) {
      const json& usage = message["usage"];
      usage_.input = ReadUsageField(usage, "input_tokens").value_or(0);
      usage_.output = ReadUsageField(usage, "output_tokens").value_or(0);
      usage_.cache_read = ReadUsageField(usage, "cache_read_input_tokens").value_or(0);
      usage_.cache_write = ReadUsageField(usage, "cache_creation_input_tokens").value_or(0);
      UpdateTotalUsage();
    }
  }

  void OnBlockStart(const json& payload) {
    const std::size_t index = payload.value("index", 0);
    if (!payload.contains("content_block") || !payload["content_block"].is_object()) {
      error_ = "Anthropic content_block_start is missing its content_block object";
      return;
    }
    const json& source = payload["content_block"];
    Block block;
    block.type = source.value("type", std::string());
    block.text = source.value("text", source.value("thinking", std::string()));
    block.id = source.value("id", std::string());
    block.name = source.value("name", std::string());
    if (block.type == "thinking" && source.contains("signature")) {
      if (!source["signature"].is_string()) {
        error_ = "Anthropic thinking signature is not a string";
        return;
      }
      block.signature = source["signature"].get<std::string>();
    }
    if (block.type == "redacted_thinking") {
      if (!source.contains("data") || !source["data"].is_string()) {
        error_ = "Anthropic redacted_thinking block is missing opaque data";
        return;
      }
      block.data = source["data"].get<std::string>();
    }
    if (block.type == "tool_use" && source.contains("input") && source["input"].is_object() &&
        !source["input"].empty()) {
      block.partial_json = source["input"].dump();
    }
    blocks_[index] = std::move(block);
  }

  void OnBlockDelta(const json& payload) {
    const std::size_t index = payload.value("index", 0);
    if (!payload.contains("delta") || !payload["delta"].is_object()) return;
    const json& delta = payload["delta"];
    const std::string type = delta.value("type", std::string());
    auto it = blocks_.find(index);
    if (it == blocks_.end()) return;
    Block& block = it->second;

    if (type == "text_delta") {
      const std::string piece = delta.value("text", std::string());
      block.text += piece;
      if (!piece.empty() && callbacks_.on_text_delta) callbacks_.on_text_delta(piece);
    } else if (type == "thinking_delta") {
      const std::string piece = delta.value("thinking", std::string());
      block.text += piece;
      if (!piece.empty() && callbacks_.on_thinking_delta) callbacks_.on_thinking_delta(piece);
    } else if (type == "signature_delta" && block.type == "thinking") {
      if (!delta.contains("signature") || !delta["signature"].is_string()) {
        error_ = "Anthropic signature_delta is missing its signature";
        return;
      }
      if (!block.signature) block.signature = std::string();
      *block.signature += delta["signature"].get<std::string>();
    } else if (type == "input_json_delta") {
      block.partial_json += delta.value("partial_json", std::string());
    }
  }

  void OnMessageDelta(const json& payload) {
    if (payload.contains("delta") && payload["delta"].is_object()) {
      const json& delta = payload["delta"];
      if (delta.contains("stop_reason") && delta["stop_reason"].is_string()) {
        stop_reason_ = delta["stop_reason"].get<std::string>();
      }
    }
    if (payload.contains("usage") && payload["usage"].is_object()) {
      const json& usage = payload["usage"];
      if (const auto value = ReadUsageField(usage, "input_tokens")) usage_.input = *value;
      if (const auto value = ReadUsageField(usage, "output_tokens")) usage_.output = *value;
      if (const auto value = ReadUsageField(usage, "cache_read_input_tokens")) {
        usage_.cache_read = *value;
      }
      if (const auto value = ReadUsageField(usage, "cache_creation_input_tokens")) {
        usage_.cache_write = *value;
      }
    }
    UpdateTotalUsage();
  }

  static std::optional<std::int64_t> ReadUsageField(const json& usage, const char* field) {
    if (!usage.contains(field) || usage[field].is_null() || !usage[field].is_number_integer()) {
      return std::nullopt;
    }
    if (usage[field].is_number_unsigned()) {
      const auto value = usage[field].get<std::uint64_t>();
      if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return std::nullopt;
      }
      return static_cast<std::int64_t>(value);
    }
    return usage[field].get<std::int64_t>();
  }

  void UpdateTotalUsage() {
    usage_.total_tokens = usage_.input + usage_.output + usage_.cache_read + usage_.cache_write;
  }

  static json ParseInput(const std::string& raw) {
    if (raw.empty()) return json::object();
    json parsed = json::parse(raw, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return json::object();
    return parsed;
  }

  ModelConfig model_;
  StreamCallbacks callbacks_;
  std::map<std::size_t, Block> blocks_;
  Usage usage_;
  std::optional<std::string> stop_reason_;
  std::string error_;
  bool message_started_ = false;
  bool done_ = false;
};

}  // namespace

nlohmann::json BuildAnthropicMessagesBody(const ModelConfig& model, const Context& context) {
  json messages = json::array();
  for (const Message& message : context.messages) {
    if (const auto* user = std::get_if<UserMessage>(&message)) {
      messages.push_back({{"role", "user"},
                          {"content", json::array({{{"type", "text"}, {"text", user->text}}})}});
    } else if (const auto* assistant = std::get_if<AssistantMessage>(&message)) {
      json converted = ConvertAssistant(*assistant);
      if (!converted["content"].empty()) messages.push_back(converted);
    } else if (const auto* result = std::get_if<ToolResultMessage>(&message)) {
      // Consecutive tool results share one user message, as the Messages API expects.
      json block = ToolResultBlock(*result);
      if (!messages.empty() && messages.back()["role"] == "user" &&
          messages.back()["content"].is_array() && !messages.back()["content"].empty() &&
          messages.back()["content"].back().value("type", std::string()) == "tool_result") {
        messages.back()["content"].push_back(block);
      } else {
        messages.push_back({{"role", "user"}, {"content", json::array({block})}});
      }
    }
  }

  json body = {
      {"model", model.id},
      {"max_tokens", model.max_tokens},
      {"messages", messages},
      {"stream", true},
  };
  const json cache_control = EphemeralCacheControl();
  if (!context.system_prompt.empty()) {
    body["system"] = json::array({{{"type", "text"},
                                   {"text", context.system_prompt},
                                   {"cache_control", cache_control}}});
  }
  if (!messages.empty() && messages.back().value("role", std::string()) == "user" &&
      messages.back().contains("content") && messages.back()["content"].is_array() &&
      !messages.back()["content"].empty()) {
    json& last_block = body["messages"].back()["content"].back();
    const std::string type = last_block.value("type", std::string());
    if (type == "text" || type == "image" || type == "tool_result") {
      last_block["cache_control"] = cache_control;
    }
  }
  if (!context.tools.empty()) {
    json tools = json::array();
    for (std::size_t i = 0; i < context.tools.size(); ++i) {
      const ToolSpec& tool = context.tools[i];
      json converted = {{"name", tool.name},
                        {"description", tool.description},
                        {"input_schema", tool.parameters}};
      if (SupportsCacheControlOnTools(model) && i + 1 == context.tools.size()) {
        converted["cache_control"] = cache_control;
      }
      tools.push_back(std::move(converted));
    }
    body["tools"] = tools;
  }
  return body;
}

HttpRequest BuildAnthropicMessagesRequest(const ModelConfig& model, const Context& context) {
  HttpRequest request;
  request.url = JoinUrl(model.base_url, "/v1/messages");
  request.headers = {
      {"x-api-key", model.api_key},
      {"anthropic-version", kAnthropicVersion},
      {"Content-Type", "application/json"},
      {"Accept", "text/event-stream"},
  };
  if (!model.session_id.empty() && SendSessionAffinityHeaders(model)) {
    request.headers.emplace_back("x-session-affinity", model.session_id);
  }
  request.body = BuildAnthropicMessagesBody(model, context).dump();
  return request;
}

std::unique_ptr<StreamEventSink> MakeAnthropicMessagesSink(const ModelConfig& model,
                                                          const StreamCallbacks& callbacks) {
  return std::make_unique<AnthropicMessagesSink>(model, callbacks);
}

}  // namespace mcode::agent_runtime
