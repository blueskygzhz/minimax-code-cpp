#pragma once

// Turn-local runaway detection. Mirrors packages/agent-modules/runaway-guard:
// repeated identical actions, repeated error families and repeated results
// produce one steering reminder per Turn.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace mcode::agent_modules::runaway_guard {

enum class SignalKind {
  kExactActionRepeat,
  kExactResultRepeat,
  kSameErrorFamily,
  kAbabActionCycle,
};

const char* SignalName(SignalKind kind);
bool ParseSignal(const std::string& text, SignalKind& out);

struct StepObservation {
  std::string tool_call_id;
  std::string tool_name;
  nlohmann::json arguments = nlohmann::json::object();
  std::string result_text;
  bool is_error = false;
  // Only source-owned structured codes are accepted; prose is never parsed as a code.
  std::string error_code;
  bool permission_blocked = false;
  bool expected_error = false;
};

struct Reminder {
  SignalKind signal = SignalKind::kExactActionRepeat;
  int occurrences = 0;
  std::string content;
};

struct Options {
  int remind_after_occurrences = 3;
  std::size_t max_fingerprint_bytes = 16 * 1024;
};

}  // namespace mcode::agent_modules::runaway_guard
