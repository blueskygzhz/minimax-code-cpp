#pragma once

// `planModeExtension`: Plan Mode guidance, the EnterPlanMode/ExitPlanMode
// lifecycle tools and the per-turn reminder. Mirrors
// packages/agent-extension/src/plan-mode.ts.
//
// The lifecycle tools end the Turn: the host answers the user's decision and
// the next Turn sees the new mode. `on_review_fallback` receives a Plan turn
// that edited the Plan file but ended in plain text.

#include <functional>
#include <memory>
#include <string>

#include "agent-extension/api.h"

namespace mcode::agent_extension {

// Rendered verbatim from the reference guidance.
extern const char* const kPlanModeGuidance;

std::string RenderPlanModeReminder(const std::string& canonical_path);

struct PlanModeActionInput {
  std::string session_id;
  std::string turn_id;
  std::string tool_call_id;
};

struct PlanModeExitResult {
  std::string request_id;
  std::string plan_path;
};

struct PlanModeExtensionOptions {
  // Host actions. `enter` returns a request id; `exit` also returns the Plan path.
  std::function<std::string(const PlanModeActionInput&)> enter;
  std::function<PlanModeExitResult(const PlanModeActionInput&)> exit;
  // Agent-initiated entry switch; when false EnterPlanMode is not offered.
  std::function<bool()> agent_entry_enabled;
  // Path of the canonical Plan file for this Turn.
  std::function<std::string(const TurnCtx&)> plan_path;
  // A Plan turn that updated the Plan but closed with plain text.
  std::function<void(const TurnCtx&, const std::string& plan_path)> on_review_fallback;
  std::string id = "plan-mode";
  std::string description =
      "Provides Plan Mode guidance, lifecycle tools, and per-turn reminder.";
};

AgentExtension PlanModeExtension(PlanModeExtensionOptions options);

}  // namespace mcode::agent_extension
