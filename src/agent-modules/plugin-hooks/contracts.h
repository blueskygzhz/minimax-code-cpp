#pragma once

// Command-hook contracts. Mirrors packages/agent-modules/plugin-hooks/src/
// contracts.ts and the registration shape in docs/hooks.md: a shell command
// receives the event payload as JSON on stdin and may answer with a JSON
// object.

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "config/config.h"
#include "protocol/runtime.h"

namespace mcode::agent_modules::plugin_hooks {

struct Outcome {
  bool blocked = false;
  std::string reason;
  std::string system_message;
  std::string additional_context;
  int exit_code = 0;
  bool ran = false;
};

nlohmann::json Payload(protocol::HookEvent event, const std::string& session_id,
                       const std::string& tool_name, const nlohmann::json& tool_input,
                       const nlohmann::json& tool_response, const std::string& prompt);

}  // namespace mcode::agent_modules::plugin_hooks
