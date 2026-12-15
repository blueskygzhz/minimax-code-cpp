#include "agent-modules/runaway-guard/contracts.h"

namespace mcode::agent_modules::runaway_guard {

const char* SignalName(SignalKind kind) {
  switch (kind) {
    case SignalKind::kExactActionRepeat:
      return "exact_action_repeat";
    case SignalKind::kExactResultRepeat:
      return "exact_result_repeat";
    case SignalKind::kSameErrorFamily:
      return "same_error_family";
    case SignalKind::kAbabActionCycle:
      return "abab_action_cycle";
  }
  return "exact_action_repeat";
}

bool ParseSignal(const std::string& text, SignalKind& out) {
  if (text == "exact_action_repeat") {
    out = SignalKind::kExactActionRepeat;
    return true;
  }
  if (text == "exact_result_repeat") {
    out = SignalKind::kExactResultRepeat;
    return true;
  }
  if (text == "same_error_family") {
    out = SignalKind::kSameErrorFamily;
    return true;
  }
  if (text == "abab_action_cycle") {
    out = SignalKind::kAbabActionCycle;
    return true;
  }
  return false;
}

}  // namespace mcode::agent_modules::runaway_guard
