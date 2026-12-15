#pragma once

// Turn-local guard. `Observe` is called once per completed step with that
// step's tool calls and returns at most one steering reminder per Turn.

#include <optional>
#include <string>
#include <vector>

#include "agent-modules/runaway-guard/contracts.h"
#include "agent-modules/runaway-guard/state.h"

namespace mcode::agent_modules::runaway_guard {

class Guard {
 public:
  explicit Guard(Options options = {});

  // `observations` are the tool results of one step, in call order.
  std::optional<Reminder> Observe(const std::string& turn_id,
                                  const std::vector<StepObservation>& observations,
                                  bool should_remind);

  void Clear(const std::string& turn_id);

  const State& state() const { return state_; }

  static std::string ReminderText(SignalKind signal, int occurrences);

 private:
  Options options_;
  State state_;
  std::string turn_id_;
};

}  // namespace mcode::agent_modules::runaway_guard
