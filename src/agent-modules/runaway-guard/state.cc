#include "agent-modules/runaway-guard/state.h"

namespace mcode::agent_modules::runaway_guard {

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
