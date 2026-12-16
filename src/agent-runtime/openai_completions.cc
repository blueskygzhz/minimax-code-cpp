#include "agent-runtime/openai_completions.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <optional>
#include <regex>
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

std::string Lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return value;
}

std::string UrlHost(const std::string& url) {
  const std::size_t scheme = url.find("://");
  const std::size_t start = scheme == std::string::npos ? 0 : scheme + 3;
  const std::size_t end = url.find_first_of("/:?#", start);
  return Lower(url.substr(start, end == std::string::npos ? std::string::npos : end - start));
}

bool HostMatches(const std::string& host, const std::string& domain) {
  return host == domain ||
         (host.size() > domain.size() && host.compare(host.size() - domain.size(), domain.size(),
                                                       domain) == 0 &&
          host[host.size() - domain.size() - 1] == '.');
}

bool IsHttpUrl(const std::string& url) {
  const std::string lower = Lower(url);
  return lower.rfind("http://", 0) == 0 || lower.rfind("https://", 0) == 0;
}

bool IsDashscopeHost(const std::string& host) {
  static const std::regex direct(
      R"((?:dashscope(?:-intl|-us)?|(?:coding(?:-intl)?|cn-hongkong)\.dashscope)\.aliyuncs\.com)");
  static const std::regex regional(
      R"([a-z0-9-]+\.(?:cn-beijing|cn-hongkong|ap-southeast-1|ap-northeast-1|eu-central-1|us-east-1)\.maas\.aliyuncs\.com)");
  return std::regex_match(host, direct) || std::regex_match(host, regional);
}

struct OpenAICompat {
  std::string max_tokens_field = "max_completion_tokens";
  bool supports_usage_in_streaming = true;
  bool supports_reasoning_effort = true;
  bool send_session_affinity_headers = false;
  bool supports_store = true;
  bool supports_developer_role = true;
  bool supports_strict_mode = true;
  bool requires_tool_result_name = false;
  bool requires_assistant_after_tool_result = false;
  bool requires_thinking_as_text = false;
  bool requires_reasoning_content_on_assistant_messages = false;
  bool zai_tool_stream = false;
  bool supports_long_cache_retention = true;
  std::optional<std::string> cache_control_format;
  std::optional<json> openrouter_routing;
  std::optional<json> vercel_gateway_routing;
  std::string thinking_format = "openai";
};

OpenAICompat ResolveOpenAICompat(const ModelConfig& model) {
  const std::string host = UrlHost(model.base_url);
  const auto has_provider = [&](const char* id) { return model.provider_id == id; };
  const auto url_includes = [&](const char* value) {
    return model.base_url.find(value) != std::string::npos;
  };
  const bool mistral = Lower(model.provider_id) == "mistral" || host == "api.mistral.ai";
  const bool moonshot = has_provider("moonshotai") || has_provider("moonshotai-cn") ||
                        url_includes("api.moonshot.");
  const bool together = has_provider("together") || url_includes("api.together.ai") ||
                        url_includes("api.together.xyz");
  const bool cloudflare_gateway = has_provider("cloudflare-ai-gateway") ||
                                  HostMatches(host, "gateway.ai.cloudflare.com");
  const bool nvidia = has_provider("nvidia") || HostMatches(host, "integrate.api.nvidia.com");
  const bool ant_ling = has_provider("ant-ling") || HostMatches(host, "api.ant-ling.com");
  const bool chutes = url_includes("chutes.ai");
  const bool zai = has_provider("zai") || has_provider("zai-coding-cn") ||
                   url_includes("api.z.ai") || url_includes("open.bigmodel.cn");
  const bool grok = has_provider("xai") || url_includes("api.x.ai");
  const bool deepseek_host = HostMatches(host, "deepseek.com");
  const bool deepseek = has_provider("deepseek") || deepseek_host;
  const bool openrouter = has_provider("openrouter") || url_includes("openrouter.ai");
  const bool kimi_coding = IsHttpUrl(model.base_url) &&
                           (host == "api.kimi.com" || host == "api.kimi.ai");
  const bool dashscope = IsHttpUrl(model.base_url) && IsDashscopeHost(host);
  const bool siliconflow = IsHttpUrl(model.base_url) &&
                           (host == "api.siliconflow.cn" || host == "api.siliconflow.com");
  const bool cloudflare_workers = has_provider("cloudflare-workers-ai") ||
                                  HostMatches(host, "api.cloudflare.com");
  const bool cerebras = has_provider("cerebras") || url_includes("cerebras.ai");
  const bool opencode = has_provider("opencode") || url_includes("opencode.ai");
  const bool nonstandard = nvidia || cerebras || grok || together || chutes || deepseek_host || zai ||
                           moonshot || mistral || opencode || cloudflare_workers || cloudflare_gateway ||
                           ant_ling;
  const bool openrouter_developer_role_model =
      openrouter && (model.id.rfind("anthropic/", 0) == 0 || model.id.rfind("openai/", 0) == 0);
  const bool vercel_gateway = model.base_url.find("ai-gateway.vercel.sh") != std::string::npos;

  OpenAICompat compat;
  compat.supports_store = !nonstandard;
  compat.supports_developer_role = !kimi_coding && !dashscope && !siliconflow && !mistral &&
                                   (openrouter_developer_role_model || (!nonstandard && !openrouter));
  compat.supports_strict_mode = !moonshot && !together && !cloudflare_gateway && !nvidia && !mistral;
  compat.requires_reasoning_content_on_assistant_messages = deepseek;
  compat.supports_long_cache_retention = !(together || cloudflare_workers || cloudflare_gateway ||
                                            nvidia || ant_ling || mistral);
  if (has_provider("openrouter") && model.id.rfind("anthropic/", 0) == 0) {
    compat.cache_control_format = "anthropic";
  }
  if (vercel_gateway) compat.vercel_gateway_routing = json::object();
  if (chutes || moonshot || cloudflare_gateway || together || nvidia || ant_ling || mistral) {
    compat.max_tokens_field = "max_tokens";
  }
  if (mistral) compat.supports_usage_in_streaming = false;
  if (grok || zai || moonshot || together || cloudflare_gateway || nvidia || ant_ling || mistral) {
    compat.supports_reasoning_effort = false;
  }
  if (deepseek) {
    compat.thinking_format = "deepseek";
  } else if (zai) {
    compat.thinking_format = "zai";
  } else if (together) {
    compat.thinking_format = "together";
  } else if (ant_ling) {
    compat.thinking_format = "ant-ling";
  } else if (openrouter) {
    compat.thinking_format = "openrouter";
  }

  if (model.max_tokens_field &&
      (*model.max_tokens_field == "max_tokens" ||
       *model.max_tokens_field == "max_completion_tokens")) {
    compat.max_tokens_field = *model.max_tokens_field;
  }
  if (model.supports_usage_in_streaming) {
    compat.supports_usage_in_streaming = *model.supports_usage_in_streaming;
  }
  if (model.supports_reasoning_effort) {
    compat.supports_reasoning_effort = *model.supports_reasoning_effort;
  }
  if (model.send_session_affinity_headers) {
    compat.send_session_affinity_headers = *model.send_session_affinity_headers;
  }
  const auto apply_bool = [](const std::optional<bool>& value, bool& target) {
    if (value) target = *value;
  };
  apply_bool(model.supports_store, compat.supports_store);
  apply_bool(model.supports_developer_role, compat.supports_developer_role);
  apply_bool(model.supports_strict_mode, compat.supports_strict_mode);
  apply_bool(model.requires_tool_result_name, compat.requires_tool_result_name);
  apply_bool(model.requires_assistant_after_tool_result, compat.requires_assistant_after_tool_result);
  apply_bool(model.requires_thinking_as_text, compat.requires_thinking_as_text);
  apply_bool(model.requires_reasoning_content_on_assistant_messages,
             compat.requires_reasoning_content_on_assistant_messages);
  apply_bool(model.zai_tool_stream, compat.zai_tool_stream);
  apply_bool(model.supports_long_cache_retention, compat.supports_long_cache_retention);
  if (model.cache_control_format) compat.cache_control_format = model.cache_control_format;
  if (model.openrouter_routing) compat.openrouter_routing = model.openrouter_routing;
  if (model.vercel_gateway_routing) compat.vercel_gateway_routing = model.vercel_gateway_routing;
  if (model.thinking_format) compat.thinking_format = *model.thinking_format;
  return compat;
}

std::string MapThinkingLevel(const ModelConfig& model, const std::string& level) {
  const auto mapped = model.thinking_level_map.find(level);
  if (mapped != model.thinking_level_map.end() && mapped->second) return *mapped->second;
  return level;
}

std::optional<std::string> ThinkingOffValue(const ModelConfig& model,
                                            const std::string& default_value) {
  const auto mapped = model.thinking_level_map.find("off");
  if (mapped == model.thinking_level_map.end()) return default_value;
  return mapped->second;
}

std::int64_t TokenCount(const json& object, const char* key, std::int64_t fallback = 0) {
  auto value = object.find(key);
  if (value == object.end() || !value->is_number()) return fallback;
  return value->get<std::int64_t>();
}

json ConvertUser(const UserMessage& message) {
  return {{"role", "user"}, {"content", message.text}};
}

json ConvertAssistant(const AssistantMessage& message, const ModelConfig& model,
                      const OpenAICompat& compat) {
  json out = {{"role", "assistant"}};
  const std::string text = TextOf(message);
  std::vector<const ThinkingBlock*> thinking_blocks;
  for (const ContentBlock& block : message.content) {
    if (const auto* thinking = std::get_if<ThinkingBlock>(&block)) {
      if (!thinking->redacted &&
          thinking->thinking.find_first_not_of(" \t\r\n") != std::string::npos) {
        thinking_blocks.push_back(thinking);
      }
    }
  }

  std::vector<json> tool_calls;
  for (const ToolCallBlock* call : ToolCalls(message)) {
    tool_calls.push_back({{"id", call->id},
                          {"type", "function"},
                          {"function", {{"name", call->name}, {"arguments", call->arguments.dump()}}}});
  }
  if (compat.requires_thinking_as_text && !thinking_blocks.empty()) {
    json content = json::array();
    std::string thinking_text;
    for (const ThinkingBlock* block : thinking_blocks) {
      if (!thinking_text.empty()) thinking_text += "\n\n";
      thinking_text += block->thinking;
    }
    content.push_back({{"type", "text"}, {"text", thinking_text}});
    if (!text.empty()) content.push_back({{"type", "text"}, {"text", text}});
    out["content"] = std::move(content);
  } else {
    out["content"] = text.empty()
                          ? (compat.requires_assistant_after_tool_result ? json("") : json(nullptr))
                          : json(text);
    if (!thinking_blocks.empty()) {
      std::optional<std::string> signature = thinking_blocks.front()->thinking_signature;
      if (model.provider_id == "opencode-go" && signature == "reasoning") {
        signature = "reasoning_content";
      }
      if (signature && !signature->empty()) {
        std::string reasoning_text;
        for (const ThinkingBlock* block : thinking_blocks) {
          if (!reasoning_text.empty()) reasoning_text += "\n";
          reasoning_text += block->thinking;
        }
        out[*signature] = std::move(reasoning_text);
      }
    }
  }
  if (!tool_calls.empty()) out["tool_calls"] = std::move(tool_calls);
  if (compat.requires_reasoning_content_on_assistant_messages && model.reasoning &&
      !out.contains("reasoning_content")) {
    out["reasoning_content"] = "";
  }
  return out;
}

json ConvertToolResult(const ToolResultMessage& message, const OpenAICompat& compat) {
  json out = {{"role", "tool"}, {"tool_call_id", message.tool_call_id}, {"content", message.text}};
  if (compat.requires_tool_result_name && !message.tool_name.empty()) {
    out["name"] = message.tool_name;
  }
  return out;
}

bool AddCacheControlToMessage(json& message, const json& cache_control) {
  if (!message.contains("content")) return false;
  json& content = message["content"];
  if (content.is_string()) {
    const std::string text = content.get<std::string>();
    if (text.empty()) return false;
    content = json::array({{{"type", "text"}, {"text", text}, {"cache_control", cache_control}}});
    return true;
  }
  if (!content.is_array()) return false;
  for (auto it = content.rbegin(); it != content.rend(); ++it) {
    if (it->is_object() && it->value("type", std::string()) == "text") {
      (*it)["cache_control"] = cache_control;
      return true;
    }
  }
  return false;
}

void ApplyCacheControl(json& messages, json* tools, const ModelConfig& model,
                       const OpenAICompat& compat) {
  if (compat.cache_control_format != std::optional<std::string>("anthropic") ||
      model.cache_retention == "none") {
    return;
  }
  json cache_control = {{"type", "ephemeral"}};
  if (model.cache_retention == "long" && compat.supports_long_cache_retention) {
    cache_control["ttl"] = "1h";
  }
  for (json& message : messages) {
    const std::string role = message.value("role", std::string());
    if (role == "system" || role == "developer") {
      AddCacheControlToMessage(message, cache_control);
      break;
    }
  }
  for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
    const std::string role = it->value("role", std::string());
    if ((role == "user" || role == "assistant") && AddCacheControlToMessage(*it, cache_control)) {
      break;
    }
  }
  if (tools != nullptr && tools->is_array() && !tools->empty()) {
    tools->back()["cache_control"] = cache_control;
  }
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

    if (!thinking_.empty()) out.content.push_back(ThinkingBlock{thinking_, thinking_signature_, false});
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
    const char* reasoning_field = nullptr;
    for (const char* field : {"reasoning_content", "reasoning", "reasoning_text"}) {
      if (delta.contains(field) && delta[field].is_string() &&
          !delta[field].get_ref<const std::string&>().empty()) {
        reasoning = &delta[field];
        reasoning_field = field;
        break;
      }
    }
    if (reasoning != nullptr) {
      std::string piece = reasoning->get<std::string>();
      if (!thinking_signature_ && reasoning_field != nullptr) {
        std::string signature = reasoning_field;
        if (model_.provider_id == "opencode-go" && signature == "reasoning") {
          signature = "reasoning_content";
        }
        thinking_signature_ = std::move(signature);
      }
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
  std::optional<std::string> thinking_signature_;
  std::map<int, ToolAccumulator> tools_;
  Usage usage_;
  std::optional<std::string> finish_reason_;
  std::string error_;
  bool done_ = false;
};

}  // namespace

nlohmann::json BuildOpenAICompletionsBody(const ModelConfig& model, const Context& context) {
  const OpenAICompat compat = ResolveOpenAICompat(model);
  json messages = json::array();
  if (!context.system_prompt.empty()) {
    const std::string role = model.reasoning && compat.supports_developer_role ? "developer" : "system";
    messages.push_back({{"role", role}, {"content", context.system_prompt}});
  }
  std::string last_role;
  for (const Message& message : context.messages) {
    if (const auto* user = std::get_if<UserMessage>(&message)) {
      if (compat.requires_assistant_after_tool_result && last_role == "toolResult") {
        messages.push_back({{"role", "assistant"}, {"content", "I have processed the tool results."}});
      }
      messages.push_back(ConvertUser(*user));
      last_role = "user";
    } else if (const auto* assistant = std::get_if<AssistantMessage>(&message)) {
      json converted = ConvertAssistant(*assistant, model, compat);
      const bool has_content = converted.contains("content") &&
                               ((converted["content"].is_string() &&
                                 !converted["content"].get_ref<const std::string&>().empty()) ||
                                (converted["content"].is_array() && !converted["content"].empty()));
      const bool has_tool_calls = converted.contains("tool_calls") && !converted["tool_calls"].empty();
      if (!has_content && !has_tool_calls) continue;
      messages.push_back(std::move(converted));
      last_role = "assistant";
    } else if (const auto* result = std::get_if<ToolResultMessage>(&message)) {
      messages.push_back(ConvertToolResult(*result, compat));
      last_role = "toolResult";
    }
  }
  json body = {
      {"model", model.id},
      {"messages", messages},
      {"stream", true},
  };
  if (compat.supports_usage_in_streaming) {
    body["stream_options"] = {{"include_usage", true}};
  }
  if (model.max_tokens > 0) body[compat.max_tokens_field] = model.max_tokens;
  const std::string host = UrlHost(model.base_url);
  const bool is_mistral = Lower(model.provider_id) == "mistral" || host == "api.mistral.ai";
  const bool long_cache = model.cache_retention == "long" && compat.supports_long_cache_retention;
  const bool cache_enabled = model.cache_retention != "none";
  if (!model.session_id.empty() && !is_mistral &&
      ((HostMatches(host, "api.openai.com") && cache_enabled) || long_cache)) {
    body["prompt_cache_key"] = model.session_id.substr(0, 64);
  }
  if (long_cache) body["prompt_cache_retention"] = "24h";
  if (compat.supports_store) body["store"] = false;
  if (compat.openrouter_routing) body["provider"] = *compat.openrouter_routing;
  if (model.base_url.find("ai-gateway.vercel.sh") != std::string::npos &&
      compat.vercel_gateway_routing && compat.vercel_gateway_routing->is_object()) {
    json routing_options = json::object();
    for (const char* key : {"only", "order"}) {
      auto value = compat.vercel_gateway_routing->find(key);
      if (value != compat.vercel_gateway_routing->end() && value->is_array()) {
        routing_options[key] = *value;
      }
    }
    if (!routing_options.empty()) body["providerOptions"] = {{"gateway", routing_options}};
  }
  if (model.reasoning) {
    const bool has_effort = !model.effort.empty() && model.effort != "off";
    if (compat.thinking_format == "zai") {
      body["thinking"] = {{"type", has_effort ? "enabled" : "disabled"}};
    } else if (compat.thinking_format == "qwen") {
      body["enable_thinking"] = has_effort;
    } else if (compat.thinking_format == "qwen-chat-template") {
      body["chat_template_kwargs"] = {
          {"enable_thinking", has_effort}, {"preserve_thinking", true}};
    } else if (compat.thinking_format == "deepseek") {
      body["thinking"] = {{"type", has_effort ? "enabled" : "disabled"}};
      if (has_effort && compat.supports_reasoning_effort) {
        body["reasoning_effort"] = MapThinkingLevel(model, model.effort);
      }
    } else if (compat.thinking_format == "openrouter") {
      if (has_effort) {
        body["reasoning"] = {{"effort", MapThinkingLevel(model, model.effort)}};
      } else if (const auto off = ThinkingOffValue(model, "none")) {
        body["reasoning"] = {{"effort", *off}};
      }
    } else if (compat.thinking_format == "ant-ling") {
      if (has_effort) {
        const auto mapped = model.thinking_level_map.find(model.effort);
        if (mapped != model.thinking_level_map.end() && mapped->second) {
          body["reasoning"] = {{"effort", *mapped->second}};
        }
      }
    } else if (compat.thinking_format == "together") {
      body["reasoning"] = {{"enabled", has_effort}};
      if (has_effort && compat.supports_reasoning_effort) {
        body["reasoning_effort"] = MapThinkingLevel(model, model.effort);
      }
    } else if (compat.thinking_format == "string-thinking") {
      if (has_effort) {
        body["thinking"] = MapThinkingLevel(model, model.effort);
      } else if (const auto off = ThinkingOffValue(model, "none")) {
        body["thinking"] = *off;
      }
    } else if (has_effort && compat.supports_reasoning_effort) {
      body["reasoning_effort"] = MapThinkingLevel(model, model.effort);
    } else if (!has_effort && compat.supports_reasoning_effort) {
      const auto off = model.thinking_level_map.find("off");
      if (off != model.thinking_level_map.end() && off->second) {
        body["reasoning_effort"] = *off->second;
      }
    }
  }
  json tools = json::array();
  if (!context.tools.empty()) {
    for (const ToolSpec& tool : context.tools) {
      json function = {{"name", tool.name},
                       {"description", tool.description},
                       {"parameters", tool.parameters}};
      if (compat.supports_strict_mode) function["strict"] = false;
      tools.push_back({{"type", "function"}, {"function", std::move(function)}});
    }
    if (compat.zai_tool_stream) body["tool_stream"] = true;
  }
  if (!context.tools.empty()) body["tools"] = tools;
  ApplyCacheControl(messages, context.tools.empty() ? nullptr : &tools, model, compat);
  body["messages"] = std::move(messages);
  if (!context.tools.empty()) body["tools"] = std::move(tools);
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
  if (!model.session_id.empty() && ResolveOpenAICompat(model).send_session_affinity_headers) {
    request.headers.emplace_back("session_id", model.session_id);
    request.headers.emplace_back("x-client-request-id", model.session_id);
    request.headers.emplace_back("x-session-affinity", model.session_id);
  }
  request.body = BuildOpenAICompletionsBody(model, context).dump();
  return request;
}

std::unique_ptr<StreamEventSink> MakeOpenAICompletionsSink(const ModelConfig& model,
                                                          const StreamCallbacks& callbacks) {
  return std::make_unique<OpenAICompletionsSink>(model, callbacks);
}

}  // namespace mcode::agent_runtime
