#pragma once

// Thread Goal: one per Session, surviving across turns. Mirrors the status
// machine of packages/agent-modules/goal/src/types.ts for the headless
// subset: the user owns pause/stop/resume, the model may propose completion or
// blockage, and the system flips an active goal to budget_limited when the
// token budget is spent.

#include <cstdint>
#include <string>

namespace mcode::agent_modules::goal {

enum class Status { kActive, kPaused, kBlocked, kComplete, kBudgetLimited, kUsageLimited };

enum class Action {
  kPause,       // user: active -> paused
  kStop,        // user: any non-terminal -> paused
  kResume,      // user: paused|blocked|usage_limited -> active
  kComplete,    // model: active -> complete
  kBlock,       // model: active -> blocked
  kAccount,     // system: token accounting, may flip active -> budget_limited
  kUsageLimit,  // system: active -> usage_limited
};

const char* StatusName(Status status);
bool ParseStatus(const std::string& text, Status& out);
bool IsTerminal(Status status);

struct Goal {
  std::string goal_id;
  std::string session_id;
  std::string objective;
  Status status = Status::kActive;
  std::string status_reason;
  std::int64_t token_budget = 0;  // 0 = no cap
  std::int64_t tokens_used = 0;
  std::string verification = "none";  // none | evaluator | subagent
  std::int64_t created_at = 0;
  std::int64_t updated_at = 0;
  std::int64_t decision_epoch = 0;
};

// Applies `action`. Token accounting is performed with `token_delta` on
// kAccount. On refusal `error_code` is GOAL_STATUS_CONFLICT,
// GOAL_BUDGET_LIMITED or GOAL_NOT_ACTIVE and `error` explains it.
bool Apply(Goal& goal, Action action, std::int64_t token_delta, std::string& error_code,
           std::string& error);

}  // namespace mcode::agent_modules::goal
