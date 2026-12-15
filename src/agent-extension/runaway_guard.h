#pragma once

// `runawayGuardExtension`: observes bounded convergence signals on every step
// and injects at most one steering reminder per Turn. Mirrors
// packages/agent-extension/src/runaway-guard.ts (the steering variant; the
// observation-only shadow variant is the same adapter without a threshold).

#include <functional>
#include <string>

#include "agent-extension/api.h"
#include "agent-modules/runaway-guard/guard.h"

namespace mcode::agent_extension {

struct RunawayGuardExtensionOptions {
  agent_modules::runaway_guard::Options guard;
  // Default 3 for the steering extension; 0 creates the shadow variant.
  int remind_after_occurrences = 3;
  std::function<bool(const TurnCtx&)> is_enabled;
  std::function<bool(const TurnCtx&)> should_remind;
  std::function<void(const agent_modules::runaway_guard::Reminder&)> on_reminder;
  std::function<void(const std::string& session_id, const std::string& turn_id)> on_turn_summary;
  std::string id = "runaway-guard";
  std::string description =
      "Observe deterministic convergence signals and inject one bounded strategy reminder.";
};

AgentExtension RunawayGuardExtension(RunawayGuardExtensionOptions options);

}  // namespace mcode::agent_extension
