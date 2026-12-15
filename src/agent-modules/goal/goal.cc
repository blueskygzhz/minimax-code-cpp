#include "agent-modules/goal/goal.h"

#include "agent-runtime/types.h"

namespace mcode::agent_modules::goal {

const char* StatusName(Status status) {
  switch (status) {
    case Status::kActive:
      return "active";
    case Status::kPaused:
      return "paused";
    case Status::kBlocked:
      return "blocked";
    case Status::kComplete:
      return "complete";
    case Status::kBudgetLimited:
      return "budget_limited";
    case Status::kUsageLimited:
      return "usage_limited";
  }
  return "active";
}

bool ParseStatus(const std::string& text, Status& out) {
  if (text == "active") return out = Status::kActive, true;
  if (text == "paused") return out = Status::kPaused, true;
  if (text == "blocked") return out = Status::kBlocked, true;
  if (text == "complete") return out = Status::kComplete, true;
  if (text == "budget_limited") return out = Status::kBudgetLimited, true;
  if (text == "usage_limited") return out = Status::kUsageLimited, true;
  return false;
}

bool IsTerminal(Status status) {
  return status == Status::kComplete || status == Status::kBudgetLimited;
}

bool Apply(Goal& goal, Action action, std::int64_t token_delta, std::string& error_code,
           std::string& error) {
  const std::int64_t now = agent_runtime::NowMillis();
  auto settle = [&goal, now]() {
    goal.updated_at = now;
    goal.decision_epoch = now;
  };

  switch (action) {
    case Action::kAccount:
      goal.tokens_used += token_delta;
      if (goal.status == Status::kActive && goal.token_budget > 0 &&
          goal.tokens_used >= goal.token_budget) {
        goal.status = Status::kBudgetLimited;
        goal.status_reason = "token budget exhausted";
      }
      settle();
      return true;

    case Action::kUsageLimit:
      if (goal.status != Status::kActive) {
        error_code = "GOAL_NOT_ACTIVE";
        error = std::string("the goal is ") + StatusName(goal.status);
        return false;
      }
      goal.status = Status::kUsageLimited;
      goal.status_reason = "usage limit reached";
      settle();
      return true;

    case Action::kPause:
      if (goal.status != Status::kActive) {
        error_code = "GOAL_NOT_ACTIVE";
        error = std::string("only an active goal can be paused; this goal is ") +
                StatusName(goal.status);
        return false;
      }
      goal.status = Status::kPaused;
      settle();
      return true;

    case Action::kStop:
      if (IsTerminal(goal.status)) {
        error_code = "GOAL_STATUS_CONFLICT";
        error = std::string("a ") + StatusName(goal.status) + " goal cannot be stopped";
        return false;
      }
      goal.status = Status::kPaused;
      goal.status_reason = "stopped by the user";
      settle();
      return true;

    case Action::kResume:
      if (goal.status == Status::kComplete) {
        error_code = "GOAL_STATUS_CONFLICT";
        error = "a complete goal cannot be resumed";
        return false;
      }
      if (goal.status == Status::kBudgetLimited) {
        error_code = "GOAL_BUDGET_LIMITED";
        error = "the token budget is exhausted; raise the budget first";
        return false;
      }
      if (goal.status != Status::kPaused && goal.status != Status::kBlocked &&
          goal.status != Status::kUsageLimited) {
        error_code = "GOAL_STATUS_CONFLICT";
        error = std::string("a ") + StatusName(goal.status) + " goal cannot be resumed";
        return false;
      }
      goal.status = Status::kActive;
      goal.status_reason.clear();
      settle();
      return true;

    case Action::kComplete:
      if (goal.status != Status::kActive) {
        error_code = "GOAL_NOT_ACTIVE";
        error = std::string("the goal is ") + StatusName(goal.status);
        return false;
      }
      goal.status = Status::kComplete;
      settle();
      return true;

    case Action::kBlock:
      if (goal.status != Status::kActive) {
        error_code = "GOAL_NOT_ACTIVE";
        error = std::string("the goal is ") + StatusName(goal.status);
        return false;
      }
      goal.status = Status::kBlocked;
      settle();
      return true;
  }
  error_code = "GOAL_STATUS_CONFLICT";
  error = "unknown goal action";
  return false;
}

}  // namespace mcode::agent_modules::goal
