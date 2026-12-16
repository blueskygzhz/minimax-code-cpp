#include "agent-modules/runaway-guard/guard.h"

#include "agent-modules/runaway-guard/fingerprint.h"

namespace mcode::agent_modules::runaway_guard {

Guard::Guard(Options options) : options_(std::move(options)) {}

std::string Guard::ReminderText(SignalKind signal, int occurrences) {
  const std::string suffix =
      " This is a temporary runtime reminder for the current Turn only, not a user preference "
      "or a durable rule; do not save this reminder or generalize it into Memory, Skills, or "
      "other persistent instruction files for future Turns or sessions.";
  if (signal == SignalKind::kExactActionRepeat) {
    return "<system-reminder>\n[runaway guard] The immediately repeated tool action has now "
           "occurred " +
           std::to_string(occurrences) +
           " times with the same arguments. Do not repeat it unchanged. Inspect the results "
           "already available, then either change strategy with a concrete expected state "
           "change, or report the blocker. Repetition alone does not establish that the task is "
           "complete or impossible." +
           suffix + "\n</system-reminder>";
  }
  if (signal == SignalKind::kSameErrorFamily) {
    return "<system-reminder>\n[runaway guard] The same tool error family has now occurred " +
           std::to_string(occurrences) +
           " times in a row. Do not retry the same route unchanged. Diagnose the cause, change "
           "one controlled variable or switch route. Do not infer that the entire task has "
           "failed from this signal." +
           suffix + "\n</system-reminder>";
  }
  // Result repeats and ABAB cycles are observations, not reminder candidates.
  return {};
}

std::optional<Reminder> Guard::Observe(const std::string& session_id,
                                       const std::string& turn_id,
                                       const std::vector<StepObservation>& observations,
                                       bool should_remind) {
  std::lock_guard<std::mutex> lock(mutex_);
  State& state = states_[RunKey{session_id, turn_id}];
  state.step_index += 1;

  bool saw_observation = false;
  for (const StepObservation& observation : observations) {
    if (observation.permission_blocked) continue;
    saw_observation = true;
    const std::optional<std::string> action =
        ActionKey(state.secret, observation.tool_name, observation.arguments,
                  options_.max_fingerprint_bytes);
    if (action) {
      if (*action == state.last_action_key) {
        state.action_streak += 1;
      } else {
        state.last_action_key = *action;
        state.action_streak = 1;
      }
      state.action_history.push_back(*action);
      while (state.action_history.size() > 4) state.action_history.pop_front();
    } else {
      state.last_action_key.clear();
      state.action_streak = 0;
      state.action_history.clear();
    }

    const std::optional<std::string> result =
        ResultKey(state.secret, observation.result_text, observation.is_error);
    if (result) {
      if (*result == state.last_result_key) {
        state.result_streak += 1;
      } else {
        state.last_result_key = *result;
        state.result_streak = 1;
      }
    } else {
      state.last_result_key.clear();
      state.result_streak = 0;
    }

    if (observation.is_error && !observation.expected_error) {
      const std::optional<std::string> family = ErrorFamily(
          state.secret, observation.tool_name, observation.result_text, observation.error_code,
          action.value_or(std::string()));
      if (family) {
        if (*family == state.last_error_family) {
          state.error_streak += 1;
        } else {
          state.last_error_family = *family;
          state.error_streak = 1;
        }
      } else {
        state.last_error_family.clear();
        state.error_streak = 0;
      }
    } else {
      state.last_error_family.clear();
      state.error_streak = 0;
    }
  }

  // An excluded-only step is still an interruption: do not bridge a detection
  // streak across a permission denial or a step with no eligible tool result.
  if (!saw_observation) {
    state.last_action_key.clear();
    state.action_streak = 0;
    state.action_history.clear();
    state.last_result_key.clear();
    state.result_streak = 0;
    state.last_error_family.clear();
    state.error_streak = 0;
  }

  if (!should_remind || state.reminder_attempted || options_.remind_after_occurrences <= 0) {
    return std::nullopt;
  }
  const int threshold = options_.remind_after_occurrences;
  SignalKind signal;
  int occurrences = 0;
  if (state.error_streak >= threshold) {
    signal = SignalKind::kSameErrorFamily;
    occurrences = state.error_streak;
  } else if (state.action_streak >= threshold) {
    signal = SignalKind::kExactActionRepeat;
    occurrences = state.action_streak;
  } else {
    return std::nullopt;
  }

  state.reminder_attempted = true;
  Reminder reminder;
  reminder.signal = signal;
  reminder.occurrences = occurrences;
  reminder.content = ReminderText(signal, occurrences);
  return reminder;
}

void Guard::Clear(const std::string& session_id, const std::string& turn_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  states_.erase(RunKey{session_id, turn_id});
}

}  // namespace mcode::agent_modules::runaway_guard
