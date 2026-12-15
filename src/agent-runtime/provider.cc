#include "agent-runtime/provider.h"

#include <cstddef>
#include <cstdlib>

#include "agent-runtime/anthropic_messages.h"
#include "agent-runtime/openai_completions.h"
#include "agent-runtime/sse.h"
#include "shared/strings.h"

namespace mcode::agent_runtime {
namespace {

constexpr std::size_t kMaxErrorBodyBytes = 4096;

class ApiProvider : public Provider {
 public:
  ApiProvider(Api api, HttpTransport& transport) : api_(api), transport_(transport) {}

  AssistantMessage Stream(const ModelConfig& model, const Context& context,
                          const StreamCallbacks& callbacks) override {
    if (api_ == Api::kAnthropicMessages) {
      auto sink = MakeAnthropicMessagesSink(model, callbacks);
      return RunStream(transport_, BuildAnthropicMessagesRequest(model, context), api_, model,
                       *sink);
    }
    auto sink = MakeOpenAICompletionsSink(model, callbacks);
    return RunStream(transport_, BuildOpenAICompletionsRequest(model, context), api_, model,
                     *sink);
  }

 private:
  Api api_;
  HttpTransport& transport_;
};

AssistantMessage ErrorMessage(Api api, const ModelConfig& model, const std::string& message) {
  AssistantMessage out;
  out.api = ApiName(api);
  out.model = model.id;
  out.stop_reason = StopReason::kError;
  out.error_message = message;
  out.timestamp_ms = NowMillis();
  return out;
}

// Parses Retry-After in seconds (the form both providers send). An HTTP-date
// is ignored: the retry policy then falls back to its own backoff.
std::int64_t ParseRetryAfter(const std::vector<std::pair<std::string, std::string>>& headers) {
  for (const auto& header : headers) {
    if (shared::ToLower(header.first) != "retry-after") continue;
    const std::string value = shared::Trim(header.second);
    if (value.empty()) return 0;
    char* end = nullptr;
    const long long seconds = std::strtoll(value.c_str(), &end, 10);
    if (end == nullptr || *end != '\0' || seconds <= 0) return 0;
    return static_cast<std::int64_t>(seconds) * 1000;
  }
  return 0;
}

}  // namespace

std::string ApiName(Api api) {
  switch (api) {
    case Api::kOpenAICompletions:
      return "openai-completions";
    case Api::kAnthropicMessages:
      return "anthropic-messages";
  }
  return "openai-completions";
}

std::optional<Api> ApiFromName(const std::string& name) {
  if (name == "openai" || name == "openai-completions") return Api::kOpenAICompletions;
  if (name == "anthropic" || name == "anthropic-messages") return Api::kAnthropicMessages;
  return std::nullopt;
}

std::unique_ptr<Provider> CreateProvider(Api api, HttpTransport& transport) {
  return std::make_unique<ApiProvider>(api, transport);
}

AssistantMessage RunStream(HttpTransport& transport, const HttpRequest& request, Api api,
                           const ModelConfig& model, StreamEventSink& sink) {
  int status = 0;
  std::string error_body;
  SseDecoder decoder([&sink](const SseEvent& event) { sink.OnEvent(event.event, event.data); });

  HttpResult result = transport.PostStream(
      request,
      [&status](int code) { status = code; },
      [&](const char* data, std::size_t size) {
        if (status >= 200 && status < 300) {
          decoder.Feed(data, size);
          return !sink.ShouldAbort();
        }
        if (error_body.size() < kMaxErrorBodyBytes) error_body.append(data, size);
        return true;
      });

  if (!result.transport_ok) {
    AssistantMessage message = ErrorMessage(api, model, result.error);
    message.http_status = 0;
    return message;
  }
  if (status < 200 || status >= 300) {
    std::string detail = error_body;
    if (detail.size() > 500) detail.resize(500);
    AssistantMessage message =
        ErrorMessage(api, model, "HTTP " + std::to_string(status) + ": " + detail);
    message.http_status = status;
    message.retry_after_ms = ParseRetryAfter(result.headers);
    return message;
  }

  decoder.Finish();
  AssistantMessage message = sink.Finish(status);
  message.http_status = status;
  return message;
}

}  // namespace mcode::agent_runtime
