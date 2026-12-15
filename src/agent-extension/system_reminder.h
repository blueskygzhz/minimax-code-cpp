#pragma once

// `systemReminderExtension`: emits one aggregated `<system-reminder>` block per
// Turn through a reminder provider. Mirrors
// packages/agent-extension/src/system-reminder.ts.

#include <functional>
#include <optional>

#include "agent-extension/api.h"
#include "agent-modules/system-reminder/service.h"

namespace mcode::agent_extension {

// Resolves the module's reminder input from the Turn context. Returning
// nullopt skips reminder generation for this Turn (background work).
using SystemReminderContextResolver =
    std::function<std::optional<agent_modules::system_reminder::ReminderInput>(const TurnCtx&)>;

struct SystemReminderExtensionOptions {
  agent_modules::system_reminder::Service* service = nullptr;
  SystemReminderContextResolver resolve_context;
  std::string id = "system-reminder";
  std::string description =
      "Emit an aggregated <system-reminder> block each turn via SystemReminderService.";
};

AgentExtension SystemReminderExtension(SystemReminderExtensionOptions options);

}  // namespace mcode::agent_extension
