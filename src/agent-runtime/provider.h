#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "agent-runtime/http.h"
#include "agent-runtime/types.h"

namespace mcode::agent_runtime {

enum class Api { kOpenAICompletions, kAnthropicMessages };

std::string ApiName(Api api);
std::optional<Api> ApiFromName(const std::string& name);

struct ModelConfig {
  std::string id;        // e.g. "MiniMax-M3.1-Flash"
  std::string provider_id;  // e.g. "minimax"
  std::string variant;   // optional "#variant" suffix
  std::string effort;    // optional --effort level
  Api api = Api::kOpenAICompletions;
  std::string base_url;  // e.g. "https://api.minimax.io/v1"
  std::string api_key;
  // Per-session identity for provider cache affinity; empty for isolated calls.
  std::string session_id;
  std::int64_t max_tokens = 8192;
  std::int64_t context_window = 0;
  // Defaults preserve the historical request behavior for direct ModelConfig callers.
  bool reasoning = true;
  // OpenAI-compatible provider overrides. Empty values use provider/base URL detection.
  std::optional<std::string> max_tokens_field;
  std::optional<bool> supports_usage_in_streaming;
  std::optional<bool> supports_reasoning_effort;
  std::optional<std::string> thinking_format;
  std::optional<bool> send_session_affinity_headers;
  std::optional<bool> supports_cache_control_on_tools;
  std::optional<bool> supports_store;
  std::optional<bool> supports_developer_role;
  std::optional<bool> supports_strict_mode;
  std::optional<bool> requires_tool_result_name;
  std::optional<bool> requires_assistant_after_tool_result;
  std::optional<bool> requires_thinking_as_text;
  std::optional<bool> requires_reasoning_content_on_assistant_messages;
  std::optional<bool> zai_tool_stream;
  std::optional<bool> supports_long_cache_retention;
  std::optional<std::string> cache_control_format;
  std::optional<nlohmann::json> openrouter_routing;
  std::optional<nlohmann::json> vercel_gateway_routing;
  // `short` matches the provider library default; direct callers can request
  // `none` or `long` when supported by the resolved compatibility profile.
  std::string cache_retention = "short";
  // Null map values mean that a level has no explicit wire equivalent.
  std::map<std::string, std::optional<std::string>> thinking_level_map;
};

struct StreamCallbacks {
  std::function<void(const std::string&)> on_text_delta;
  std::function<void(const std::string&)> on_thinking_delta;
  // Set by the caller (e.g. the reply loop guard) to end the stream early. The
  // resulting message carries stop_reason kError.
  const std::atomic<bool>* abort = nullptr;
};

class Provider {
 public:
  virtual ~Provider() = default;

  // Streams one assistant response. Failures are reported in the returned
  // message (stop_reason kError with error_message), never thrown.
  virtual AssistantMessage Stream(const ModelConfig& model, const Context& context,
                                  const StreamCallbacks& callbacks) = 0;
};

// The transport is borrowed and must outlive the provider.
std::unique_ptr<Provider> CreateProvider(Api api, HttpTransport& transport);

// Shared request pipeline used by the concrete providers: POST, decode SSE,
// translate HTTP failures into an error AssistantMessage.
class StreamEventSink {
 public:
  virtual ~StreamEventSink() = default;
  virtual void OnEvent(const std::string& event, const std::string& data) = 0;
  virtual AssistantMessage Finish(int http_status) = 0;
  // True once the caller asked the stream to stop (see StreamCallbacks::abort).
  virtual bool ShouldAbort() const { return false; }
};

AssistantMessage RunStream(HttpTransport& transport, const HttpRequest& request, Api api,
                           const ModelConfig& model, StreamEventSink& sink);

}  // namespace mcode::agent_runtime
