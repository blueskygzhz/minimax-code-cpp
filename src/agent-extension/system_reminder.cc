#include "agent-extension/system_reminder.h"

namespace mcode::agent_extension {
namespace sr = mcode::agent_modules::system_reminder;

AgentExtension SystemReminderExtension(SystemReminderExtensionOptions options) {
  sr::Service* service = options.service;
  auto resolve = std::move(options.resolve_context);

  return AgentExtension{
      options.id,
      options.description,
      [service, resolve](ExtensionApi& api) {
        api.RegisterReminderProvider("system-reminder", [service, resolve](const TurnCtx& turn)
                                         -> std::optional<std::string> {
          std::optional<sr::ReminderInput> input = resolve(turn);
          if (!input || service == nullptr) return std::nullopt;
          // The service already wraps its blocks in one <system-reminder>.
          return service->Build(*input);
        });
      }};
}

}  // namespace mcode::agent_extension
