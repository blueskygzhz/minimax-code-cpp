#include "agent-runtime/provider.h"

#include <cstddef>

#include "agent-runtime/anthropic_messages.h"
#include "agent-runtime/openai_completions.h"
#include "agent-runtime/sse.h"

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
    message.retry_after_ms = ParseRetryAfterMs(result.headers, NowMillis());
    return message;
  }

  decoder.Finish();
  AssistantMessage message = sink.Finish(status);
  message.http_status = status;
  return message;
}

}  // namespace mcode::agent_runtime
