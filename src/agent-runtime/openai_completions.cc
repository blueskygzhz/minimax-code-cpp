#include "agent-runtime/openai_completions.h"

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mcode::agent_runtime {
namespace {

using json = nlohmann::json;

std::string JoinUrl(const std::string& base, const std::string& path) {
  std::string root = base;
  while (!root.empty() && root.back() == '/') root.pop_back();
  return root + path;
}

std::int64_t TokenCount(const json& object, const char* key, std::int64_t fallback = 0) {
  auto value = object.find(key);
  if (value == object.end() || !value->is_number()) return fallback;
  return value->get<std::int64_t>();
}

json ConvertUser(const UserMessage& message) {
  return {{"role", "user"}, {"content", message.text}};
}

json ConvertAssistant(const AssistantMessage& message) {
  json out = {{"role", "assistant"}};
  std::string text = TextOf(message);
  std::vector<json> tool_calls;
  for (const ToolCallBlock* call : ToolCalls(message)) {
    tool_calls.push_back({{"id", call->id},
                          {"type", "function"},
                          {"function", {{"name", call->name}, {"arguments", call->arguments.dump()}}}});
  }
  if (!tool_calls.empty()) {
    out["content"] = text.empty() ? json(nullptr) : json(text);
    out["tool_calls"] = tool_calls;
  } else {
    out["content"] = text;
  }
  return out;
}

json ConvertToolResult(const ToolResultMessage& message) {
  return {{"role", "tool"}, {"tool_call_id", message.tool_call_id}, {"content", message.text}};
}

StopReason MapFinishReason(const std::string& reason, bool& is_error, std::string& error) {
  is_error = false;
  if (reason == "stop") return StopReason::kStop;
  if (reason == "length") return StopReason::kLength;
  if (reason == "tool_calls" || reason == "function_call") return StopReason::kToolUse;
  is_error = true;
  error = "Provider finish_reason: " + reason;
  return StopReason::kError;
}

class OpenAICompletionsSink : public StreamEventSink {
 public:
  OpenAICompletionsSink(ModelConfig model, StreamCallbacks callbacks)
      : model_(std::move(model)), callbacks_(std::move(callbacks)) {}

  void OnEvent(const std::string& /*event*/, const std::string& data) override {
    if (data == "[DONE]") {
      done_ = true;
      return;
    }
    json chunk = json::parse(data, nullptr, false);
    if (chunk.is_discarded() || !chunk.is_object()) return;

    if (chunk.contains("error")) {
      const json& err = chunk["error"];
      error_ = err.is_object() && err.value("message", "").size() > 0
                   ? err.value("message", std::string())
                   : err.dump();
      return;
    }

    if (chunk.contains("usage") && chunk["usage"].is_object()) {
      ParseUsage(chunk["usage"]);
    }

    if (!chunk.contains("choices") || !chunk["choices"].is_array() || chunk["choices"].empty()) {
      return;
    }
    const json& choice = chunk["choices"][0];
    if (choice.contains("delta") && choice["delta"].is_object()) {
      ParseDelta(choice["delta"]);
    }
    if (choice.contains("finish_reason") && choice["finish_reason"].is_string()) {
      finish_reason_ = choice["finish_reason"].get<std::string>();
    }
  }

  bool ShouldAbort() const override {
    return callbacks_.abort != nullptr && callbacks_.abort->load();
  }

  AssistantMessage Finish(int /*http_status*/) override {
    AssistantMessage out;
    out.api = ApiName(Api::kOpenAICompletions);
    out.model = model_.id;
    out.usage = usage_;
    out.timestamp_ms = NowMillis();

    if (!thinking_.empty()) out.content.push_back(ThinkingBlock{thinking_});
    if (!text_.empty()) out.content.push_back(TextBlock{text_});
    for (auto& [index, acc] : tools_) {
      ToolCallBlock call;
      call.id = acc.id;
      call.name = acc.name;
      call.arguments = ParseArguments(acc.arguments);
      out.content.push_back(std::move(call));
    }

    if (!error_.empty()) {
      out.stop_reason = StopReason::kError;
      out.error_message = error_;
      return out;
    }
    if (!finish_reason_.has_value()) {
      if (!done_) {
        out.stop_reason = StopReason::kError;
        out.error_message = "Stream ended without finish_reason";
        return out;
      }
      out.stop_reason = tools_.empty() ? StopReason::kStop : StopReason::kToolUse;
      return out;
    }

    bool is_error = false;
    std::string error;
    out.stop_reason = MapFinishReason(*finish_reason_, is_error, error);
    if (is_error) {
      out.error_message = error;
    } else if (!tools_.empty() && out.stop_reason == StopReason::kStop) {
      out.stop_reason = StopReason::kToolUse;
    }
    return out;
  }

 private:
  struct ToolAccumulator {
    std::string id;
    std::string name;
    std::string arguments;
  };

  void ParseDelta(const json& delta) {
    if (delta.contains("content") && delta["content"].is_string()) {
      std::string piece = delta["content"].get<std::string>();
      if (!piece.empty()) {
        text_ += piece;
        if (callbacks_.on_text_delta) callbacks_.on_text_delta(piece);
      }
    }
    const json* reasoning = nullptr;
    for (const char* field : {"reasoning_content", "reasoning", "reasoning_text"}) {
      if (delta.contains(field) && delta[field].is_string() &&
          !delta[field].get_ref<const std::string&>().empty()) {
        reasoning = &delta[field];
        break;
      }
    }
    if (reasoning != nullptr) {
      std::string piece = reasoning->get<std::string>();
      thinking_ += piece;
      if (callbacks_.on_thinking_delta) callbacks_.on_thinking_delta(piece);
    }
    if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
      int position = 0;
      for (const json& call : delta["tool_calls"]) {
        int index = call.value("index", position);
        ++position;
        ToolAccumulator& acc = tools_[index];
        if (call.contains("id") && call["id"].is_string()) acc.id = call["id"].get<std::string>();
        if (call.contains("function") && call["function"].is_object()) {
          const json& fn = call["function"];
          if (fn.contains("name") && fn["name"].is_string() && acc.name.empty()) {
            acc.name = fn["name"].get<std::string>();
          }
          if (fn.contains("arguments") && fn["arguments"].is_string()) {
            acc.arguments += fn["arguments"].get<std::string>();
          }
        }
      }
    }
  }

  void ParseUsage(const json& usage) {
    std::int64_t prompt = usage.value("prompt_tokens", 0);
    std::int64_t cached = TokenCount(usage, "prompt_cache_hit_tokens");
    std::int64_t cache_write = 0;
    if (usage.contains("prompt_tokens_details") && usage["prompt_tokens_details"].is_object()) {
      const json& details = usage["prompt_tokens_details"];
      cached = TokenCount(details, "cached_tokens", cached);
      cache_write = TokenCount(details, "cache_write_tokens");
    }
    usage_.input = std::max<std::int64_t>(0, prompt - cached - cache_write);
    usage_.cache_read = cached;
    usage_.cache_write = cache_write;
    usage_.output = usage.value("completion_tokens", 0);
    if (usage.contains("completion_tokens_details") &&
        usage["completion_tokens_details"].is_object()) {
      usage_.reasoning = usage["completion_tokens_details"].value("reasoning_tokens", 0);
    }
    usage_.total_tokens = usage_.input + usage_.output + cached + cache_write;
  }

  static json ParseArguments(const std::string& raw) {
    if (raw.empty()) return json::object();
    json parsed = json::parse(raw, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return json::object();
    return parsed;
  }

  ModelConfig model_;
  StreamCallbacks callbacks_;
  std::string text_;
  std::string thinking_;
  std::map<int, ToolAccumulator> tools_;
  Usage usage_;
  std::optional<std::string> finish_reason_;
  std::string error_;
  bool done_ = false;
};

}  // namespace

nlohmann::json BuildOpenAICompletionsBody(const ModelConfig& model, const Context& context) {
  json messages = json::array();
  if (!context.system_prompt.empty()) {
    messages.push_back({{"role", "system"}, {"content", context.system_prompt}});
  }
  for (const Message& message : context.messages) {
    if (const auto* user = std::get_if<UserMessage>(&message)) {
      messages.push_back(ConvertUser(*user));
    } else if (const auto* assistant = std::get_if<AssistantMessage>(&message)) {
      messages.push_back(ConvertAssistant(*assistant));
    } else if (const auto* result = std::get_if<ToolResultMessage>(&message)) {
      messages.push_back(ConvertToolResult(*result));
    }
  }

  json body = {
      {"model", model.id},
      {"messages", messages},
      {"stream", true},
      {"stream_options", {{"include_usage", true}}},
      {"max_tokens", model.max_tokens},
  };
  if (!context.tools.empty()) {
    json tools = json::array();
    for (const ToolSpec& tool : context.tools) {
      tools.push_back({{"type", "function"},
                       {"function",
                        {{"name", tool.name},
                         {"description", tool.description},
                         {"parameters", tool.parameters}}}});
    }
    body["tools"] = tools;
  }
  return body;
}

HttpRequest BuildOpenAICompletionsRequest(const ModelConfig& model, const Context& context) {
  HttpRequest request;
  request.url = JoinUrl(model.base_url, "/chat/completions");
  request.headers = {
      {"Authorization", "Bearer " + model.api_key},
      {"Content-Type", "application/json"},
      {"Accept", "text/event-stream"},
  };
  request.body = BuildOpenAICompletionsBody(model, context).dump();
  return request;
}

std::unique_ptr<StreamEventSink> MakeOpenAICompletionsSink(const ModelConfig& model,
                                                          const StreamCallbacks& callbacks) {
  return std::make_unique<OpenAICompletionsSink>(model, callbacks);
}

}  // namespace mcode::agent_runtime
