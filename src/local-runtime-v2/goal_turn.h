#pragma once

// Thread Goal inside a Run (upstream packages/agent-modules/goal: tool-defs.ts and tool-impls.ts
// for the model tools, continuation.ts for the next Turn, budget-limit.ts for the token budget,
// final-reply.ts for the wrap-up after completion). The Session's goal is offered to the model as
// create_goal / get_goal / update_goal, every Turn of a Run settles its tokens to the goal, and an
// active goal starts another Turn of the same Run until it stops (complete, blocked, paused,
// budget_limited, usage_limited) or the Run reaches its Turn limit. A goal that completes, or that
// reaches its token budget, ends the Run with one hidden closing Turn: the final reply, or the
// budget summary. Its tool calls are refused and no Turn follows it.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include "agent-core/tools.h"
#include "agent-core/turn_runner.h"

namespace mcode::agent_modules::goal {
class Store;
}

namespace mcode::app::goal_turn {

// Turns one Run may start for its goal, the first Turn included: the first Turn plus at most nine
// continuations. TurnRequest::goal_turn_limit overrides it.
constexpr int kDefaultTurnLimit = 10;

// The hidden Turn a Run ends with (upstream: the final reply after an accepted completion, the
// budget summary after budget_limited).
struct ClosingTurn {
  // The hidden user message that opens the Turn (wrapped as upstream wraps steering messages).
  std::string message;
  // The result of every tool call the Turn makes: the Turn writes text only.
  std::string refusal;
};

// What a Run reports about its Thread Goal (RunOutcome::goal).
struct GoalRun {
  std::string goal_id;
  std::string objective;
  // The goal's status once the Run stopped continuing.
  std::string status;
  // Turns the Run started for the goal, the first one and a closing Turn included.
  int turns = 0;
  // Why the Run started no further Turn: the goal's status (complete, blocked, paused,
  // budget_limited, usage_limited), or turn_limit, turn_not_succeeded.
  std::string stop;
  // The closing Turn the Run still owes, set by Settle and cleared by SettleClosing.
  std::optional<ClosingTurn> closing;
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
  // Session's goal, and reports whether the Run starts another Turn. When it returns false, `run`
  // holds the goal and the reason the Run stops, and `run.closing` the closing Turn still due: the
  // final reply when this Turn's completion proposal was accepted, the budget summary when this
  // Turn flipped the goal to budget_limited.
  bool Settle(const agent_core::TurnResult& turn, int turns, GoalRun& run) const;

  // Settles the tokens of the closing Turn (`turns` counts it) and clears `run.closing`. A closing
  // Turn never starts another one.
  void SettleClosing(const agent_core::TurnResult& turn, int turns, GoalRun& run) const;

  int turn_limit() const { return turn_limit_; }

 private:
  // Adds the tokens of `turn` to the goal (upstream accounting, whatever the goal's status).
  void Account(agent_modules::goal::Store& store, const agent_core::TurnResult& turn) const;

  std::filesystem::path data_dir_;
  std::string session_id_;
  bool enabled_ = false;
  int turn_limit_ = kDefaultTurnLimit;
  // Set by update_goal when its completion proposal is accepted; Settle reads and clears it.
  std::shared_ptr<bool> completed_ = std::make_shared<bool>(false);
};

// Registers the three goal tools for `session_id`, reading and writing `data_dir`/goals.json.
// `completed` is set when update_goal accepts a completion (see SessionGoal).
void AddGoalTools(agent_core::ToolRegistry& tools, const std::filesystem::path& data_dir,
                  const std::string& session_id, std::shared_ptr<bool> completed = nullptr);

// The hidden user message that starts a continuation Turn for `objective` (upstream
// renderContinuationPrompt, wrapped as upstream wraps steering messages).
std::string ContinuationMessage(const std::string& objective);

// The user-visible notice for a Run that stopped on its budget or its Turn limit; empty otherwise.
std::string StopNotice(const GoalRun& run, int turn_limit);

// One Run's usage and output over several Turns, as the outcome reports them.
agent_core::TurnResult Combine(const agent_core::TurnResult& total,
                               const agent_core::TurnResult& next);

}  // namespace mcode::app::goal_turn
