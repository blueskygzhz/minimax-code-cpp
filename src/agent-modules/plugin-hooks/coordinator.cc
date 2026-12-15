#include "agent-modules/plugin-hooks/coordinator.h"

#include "agent-modules/plugin-hooks/runner.h"

namespace mcode::agent_modules::plugin_hooks {

Coordinator::Coordinator(std::vector<config::HookConfig> hooks) : hooks_(std::move(hooks)) {}

Outcome Coordinator::Run(protocol::HookEvent event, const std::string& tool_name,
                         const nlohmann::json& payload, const std::filesystem::path& cwd) const {
  Outcome aggregate;
  for (const config::HookConfig& hook : hooks_) {
    protocol::HookEvent configured;
    if (!protocol::ParseHookEvent(hook.event, configured) || configured != event) continue;
    if (!MatcherMatches(hook.matcher, tool_name)) continue;

    Outcome outcome;
    RunCommand(hook, payload, cwd, outcome);
    if (!outcome.ran) {
      aggregate.reason = outcome.reason;
      continue;
    }
    aggregate.ran = true;
    if (!outcome.system_message.empty()) {
      if (!aggregate.system_message.empty()) aggregate.system_message += "\n";
      aggregate.system_message += outcome.system_message;
    }
    if (!outcome.additional_context.empty()) {
      if (!aggregate.additional_context.empty()) aggregate.additional_context += "\n";
      aggregate.additional_context += outcome.additional_context;
    }
    if (outcome.blocked) {
      aggregate.blocked = true;
      aggregate.reason = outcome.reason;
      aggregate.exit_code = outcome.exit_code;
      return aggregate;
    }
  }
  return aggregate;
}

}  // namespace mcode::agent_modules::plugin_hooks
