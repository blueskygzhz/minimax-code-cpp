#include "agent-modules/plugin-hooks/parser.h"

namespace mcode::agent_modules::plugin_hooks {

void ParseOutput(const std::string& stdout_text, Outcome& outcome) {
  if (stdout_text.empty()) return;
  nlohmann::json answer = nlohmann::json::parse(stdout_text, nullptr, false);
  if (!answer.is_object()) return;

  if (answer.contains("decision") && answer["decision"] == "block") {
    outcome.blocked = true;
    outcome.reason = answer.value("reason", std::string("Blocked by hook."));
  }
  outcome.system_message = answer.value("systemMessage", outcome.system_message);
  outcome.additional_context = answer.value("additionalContext", outcome.additional_context);

  if (answer.contains("hookSpecificOutput") && answer["hookSpecificOutput"].is_object()) {
    const nlohmann::json& specific = answer["hookSpecificOutput"];
    if (specific.value("permissionDecision", std::string()) == "deny") {
      outcome.blocked = true;
      outcome.reason =
          specific.value("permissionDecisionReason", std::string("Denied by hook."));
    }
    if (specific.contains("additionalContext") && specific["additionalContext"].is_string()) {
      if (!outcome.additional_context.empty()) outcome.additional_context += "\n";
      outcome.additional_context += specific["additionalContext"].get<std::string>();
    }
  }
}

}  // namespace mcode::agent_modules::plugin_hooks
