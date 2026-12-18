#pragma once

// Thread Goal inside a Run (upstream packages/agent-modules/goal: tool-defs.ts and tool-impls.ts
// for the model tools, continuation.ts for the next Turn, budget-limit.ts for the token budget).
// The Session's goal is offered to the model as create_goal / get_goal / update_goal, every Turn
// of a Run settles its tokens to the goal, and an active goal starts another Turn of the same Run
// until it stops (complete, blocked, paused, budget_limited, usage_limited) or the Run reaches its
// Turn limit.

#include <cstdint>
#include <filesystem>
#include <string>

#include "agent-core/tools.h"
#include "agent-core/turn_runner.h"

namespace mcode::app::goal_turn {

// Turns one Run may start for its goal, the first Turn included: the first Turn plus at most nine
// continuations. TurnRequest::goal_turn_limit overrides it.
constexpr int kDefaultTurnLimit = 10;

// What a Run reports about its Thread Goal (RunOutcome::goal).
struct GoalRun {
  std::string goal_id;
  std::string objective;
  // The goal's status once the Run stopped continuing.
  std::string status;
  // Turns the Run started for the goal, the first one included.
  int turns = 0;
  // Why the Run started no further Turn: the goal's status (complete, blocked, paused,
  // budget_limited, usage_limited), or turn_limit, turn_not_succeeded.
  std::string stop;
};

// The Thread Goal of one Session as one Run sees it.
class SessionGoal {
 public:
  // `thread_goal` is the threadGoal switch of config.yaml. The goal machinery is in effect when
  // the switch is on or the Session already has a goal; otherwise the Run is unchanged.
  SessionGoal(std::filesystem::path data_dir, std::string session_id, bool thread_goal,
              int turn_limit);

  bool enabled() const { return enabled_; }

  // Registers create_goal, get_goal and update_goal when the machinery is in effect. They are
  // direct tools: a PTC child catalog never lists them.
  void AddTools(agent_core::ToolRegistry& tools) const;

  // Settles the tokens of `turn` (the Turn that just ended, `turns` Turns started so far) to the
  // Session's goal, and reports whether the Run starts another Turn. `run` is filled with the
  // goal and the reason the Run stops when it returns false.
  bool Settle(const agent_core::TurnResult& turn, int turns, GoalRun& run) const;

  int turn_limit() const { return turn_limit_; }

 private:
  std::filesystem::path data_dir_;
  std::string session_id_;
  bool enabled_ = false;
  int turn_limit_ = kDefaultTurnLimit;
};

// Registers the three goal tools for `session_id`, reading and writing `data_dir`/goals.json.
void AddGoalTools(agent_core::ToolRegistry& tools, const std::filesystem::path& data_dir,
                  const std::string& session_id);

// The hidden user message that starts a continuation Turn for `objective` (upstream
// renderContinuationPrompt, wrapped as upstream wraps steering messages).
std::string ContinuationMessage(const std::string& objective);

// The user-visible notice for a Run that stopped on its budget or its Turn limit; empty otherwise.
std::string StopNotice(const GoalRun& run, int turn_limit);

// One Run's usage and output over several Turns, as the outcome reports them.
agent_core::TurnResult Combine(const agent_core::TurnResult& total,
                               const agent_core::TurnResult& next);

}  // namespace mcode::app::goal_turn
