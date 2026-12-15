#include "agent-modules/plugin-hooks/contracts.h"

namespace mcode::agent_modules::plugin_hooks {

nlohmann::json Payload(protocol::HookEvent event, const std::string& session_id,
                       const std::string& tool_name, const nlohmann::json& tool_input,
                       const nlohmann::json& tool_response, const std::string& prompt) {
  nlohmann::json payload = {{"hook_event_name", protocol::HookEventName(event)},
                            {"session_id", session_id}};
  if (!tool_name.empty()) {
    payload["tool_name"] = tool_name;
    payload["tool_input"] = tool_input;
  }
  if (!tool_response.is_null()) payload["tool_response"] = tool_response;
  if (!prompt.empty()) payload["prompt"] = prompt;
  return payload;
}

}  // namespace mcode::agent_modules::plugin_hooks
