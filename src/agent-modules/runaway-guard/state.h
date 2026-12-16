#pragma once

// Per-Turn detection streaks. Mirrors packages/agent-modules/runaway-guard/
// src/state.ts with the four signals the headless core observes.

#include <deque>
#include <string>

#include "agent-modules/runaway-guard/contracts.h"
#include "agent-modules/runaway-guard/fingerprint.h"

namespace mcode::agent_modules::runaway_guard {

struct State {
  State();

  Secret secret;
  int step_index = 0;
  std::string last_action_key;
  int action_streak = 0;
  std::string last_result_key;
  int result_streak = 0;
  std::string last_error_family;
  int error_streak = 0;
  std::deque<std::string> action_history;  // last 4 action keys, for ABAB
  bool reminder_attempted = false;

  void Reset();
};

}  // namespace mcode::agent_modules::runaway_guard
