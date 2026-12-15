#include "agent-extension/request_media.h"

#include "shared/strings.h"

namespace mcode::agent_extension {

bool IsRequestMediaRejection(const agent_runtime::AssistantMessage& message) {
  if (message.stop_reason != agent_runtime::StopReason::kError) return false;
  if (!message.error_message) return false;
  const std::string text = shared::ToLower(*message.error_message);
  for (const char* needle : {"request too large", "image too large", "too many images",
                             "context length", "context_length", "payload too large"}) {
    if (text.find(needle) != std::string::npos) return true;
  }
  return false;
}

AgentExtension RequestMediaExtension(RequestMediaExtensionOptions options) {
  auto recovery = options.recovery;
  return AgentExtension{
      options.id,
      options.description,
      [recovery](ExtensionApi& api) {
        // Text-only tool results need no re-encoding.
        api.AfterToolCallHandler([](const ToolCallCtx&, const std::string&, bool)
                                     -> std::optional<std::string> { return std::nullopt; });
        api.AfterLlmCallHandler([recovery](const AfterLlmCallEvent& event) -> LlmDecision {
          if (event.message != nullptr && IsRequestMediaRejection(*event.message)) {
            if (!recovery) return LlmDecision::Fail("request_media");
            // One repeat with compaction forced; a second rejection fails.
            if (*recovery) return LlmDecision::Fail("request_media");
            *recovery = true;
            return LlmDecision::Retry("request_media", "");
          }
          return LlmDecision::Continue();
        });
      }};
}

}  // namespace mcode::agent_extension
