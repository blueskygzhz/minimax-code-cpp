#pragma once

// Runs the provider chain and assembles one `<system-reminder>` block. Mirrors
// packages/agent-modules/system-reminder/src/service.ts.

#include <optional>
#include <string>

#include "agent-modules/system-reminder/registry.h"
#include "agent-modules/system-reminder/types.h"

namespace mcode::agent_modules::system_reminder {

class Service {
 public:
  explicit Service(Registry registry) : registry_(std::move(registry)) {}

  // `critical_only` runs the providers that survive a model-disabled reminder.
  std::optional<std::string> Build(const ReminderInput& input,
                                   bool critical_only = false) const;

 private:
  Registry registry_;
};

}  // namespace mcode::agent_modules::system_reminder
