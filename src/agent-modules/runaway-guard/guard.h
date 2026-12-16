#pragma once

// Turn-local guard. `Observe` is called once per completed step with that
// step's tool calls and returns at most one steering reminder per Turn.

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "agent-modules/runaway-guard/contracts.h"
#include "agent-modules/runaway-guard/state.h"

namespace mcode::agent_modules::runaway_guard {

class Guard {
 public:
  explicit Guard(Options options = {});

  // State is keyed by both session and Turn so one Guard can serve interleaved runs.
  // `observations` are the tool results of one step, in call order.
  std::optional<Reminder> Observe(const std::string& session_id, const std::string& turn_id,
                                  const std::vector<StepObservation>& observations,
                                  bool should_remind);

  void Clear(const std::string& session_id, const std::string& turn_id);

  static std::string ReminderText(SignalKind signal, int occurrences);

 private:
  using RunKey = std::pair<std::string, std::string>;

  Options options_;
  std::mutex mutex_;
  std::map<RunKey, State> states_;
};

}  // namespace mcode::agent_modules::runaway_guard
