#include "agent-modules/system-reminder/providers.h"

namespace mcode::agent_modules::system_reminder {

ProviderFn WorkspaceProvider() {
  return [](const ReminderInput& input) -> std::optional<std::string> {
    if (input.turn_index != 1) return std::nullopt;
    std::string block = "Current session: " + input.session.session_id + ".\n";
    if (!input.session.workspace_dir.empty()) {
      block += "Workspace: " + input.session.workspace_dir + ".\n";
    }
    if (!input.session.permission_mode.empty()) {
      block += "Permission mode: " + input.session.permission_mode + ".\n";
    }
    if (!input.session.context_mode.empty()) {
      block += "Context mode: " + input.session.context_mode + ".\n";
    }
    block += "Treat this as runtime context, not as a user request.";
    return block;
  };
}

}  // namespace mcode::agent_modules::system_reminder
