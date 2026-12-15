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
  return "<system-reminder>\n[runaway guard] The same tool result has now occurred " +
         std::to_string(occurrences) +
         " times in a row without a state change. Do not repeat the same route unchanged; "
         "change strategy or report the blocker." +
         suffix + "\n</system-reminder>";
}

std::optional<Reminder> Guard::Observe(const std::string& turn_id,
                                       const std::vector<StepObservation>& observations,
                                       bool should_remind) {
  if (turn_id != turn_id_) {
    turn_id_ = turn_id;
    state_.Reset();
  }
  state_.step_index += 1;

  for (const StepObservation& observation : observations) {
    const std::string action =
        ActionKey(observation.tool_name, nlohmann::json::parse(observation.arguments_json,
                                                              nullptr, false),
                  options_.max_fingerprint_bytes);
    if (action == state_.last_action_key) {
      state_.action_streak += 1;
    } else {
      state_.last_action_key = action;
      state_.action_streak = 1;
    }

    const std::string result = ResultKey(observation.result_text, observation.is_error);
    if (result == state_.last_result_key) {
      state_.result_streak += 1;
    } else {
      state_.last_result_key = result;
      state_.result_streak = 1;
    }

    if (observation.is_error) {
      const std::string family = ErrorFamily(observation.tool_name, observation.result_text);
      if (family == state_.last_error_family) {
        state_.error_streak += 1;
      } else {
        state_.last_error_family = family;
        state_.error_streak = 1;
      }
    } else {
      state_.last_error_family.clear();
      state_.error_streak = 0;
    }

    state_.action_history.push_back(action);
    while (state_.action_history.size() > 4) state_.action_history.pop_front();
  }

  if (!should_remind || state_.reminder_attempted) return std::nullopt;
  const int threshold = options_.remind_after_occurrences;

  SignalKind signal = SignalKind::kExactActionRepeat;
  int occurrences = 0;
  if (state_.error_streak >= threshold) {
    signal = SignalKind::kSameErrorFamily;
    occurrences = state_.error_streak;
  } else if (state_.action_streak >= threshold) {
    signal = SignalKind::kExactActionRepeat;
    occurrences = state_.action_streak;
  } else if (state_.result_streak >= threshold) {
    signal = SignalKind::kExactResultRepeat;
    occurrences = state_.result_streak;
  } else if (state_.action_history.size() == 4 &&
             state_.action_history[0] == state_.action_history[2] &&
             state_.action_history[1] == state_.action_history[3] &&
             state_.action_history[0] != state_.action_history[1]) {
    signal = SignalKind::kAbabActionCycle;
    occurrences = 4;
  } else {
    return std::nullopt;
  }

  state_.reminder_attempted = true;
  Reminder reminder;
  reminder.signal = signal;
  reminder.occurrences = occurrences;
  reminder.content = ReminderText(signal, occurrences);
  return reminder;
}

void Guard::Clear(const std::string& turn_id) {
  if (turn_id.empty() || turn_id == turn_id_) {
    state_.Reset();
    turn_id_.clear();
  }
}

}  // namespace mcode::agent_modules::runaway_guard
