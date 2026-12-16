#include "agent-modules/runaway-guard/state.h"

#include "agent-modules/runaway-guard/fingerprint.h"

namespace mcode::agent_modules::runaway_guard {

State::State() : secret(NewSecret()) {}

void State::Reset() {
  step_index = 0;
  last_action_key.clear();
  action_streak = 0;
  last_result_key.clear();
  result_streak = 0;
  last_error_family.clear();
  error_streak = 0;
  action_history.clear();
  reminder_attempted = false;
}

}  // namespace mcode::agent_modules::runaway_guard
