#pragma once

// `outputLimitRecoveryExtension`: continues or retries a response the output
// limit cut off before any visible text. Mirrors
// packages/agent-extension/src/output-limit-recovery.ts and
// packages/agent-modules/context-manager/src/output-limit.ts.

#include <functional>
#include <string>

#include "agent-extension/api.h"

namespace mcode::agent_extension {

inline constexpr const char* kOutputLimitRetryReason = "output_limit_without_reply";
inline constexpr const char* kOutputLimitExhaustedReason = "output_limit_exhausted";
inline constexpr int kDefaultOutputLimitMaxRetries = 3;

struct OutputLimitRecoveryObservation {
  std::string session_id;
  std::string turn_id;
  int attempts = 0;
  bool truncated_tool_call = false;
  std::string model;
};

enum class OutputLimitDecisionKind { kNone, kRecovered, kContinue, kRetry, kExhausted };

struct OutputLimitDecision {
  OutputLimitDecisionKind kind = OutputLimitDecisionKind::kNone;
  int attempts = 0;
  bool truncated_tool_call = false;
  std::string prompt;
};

// `decideOutputLimitRecovery` from the context-manager module.
OutputLimitDecision DecideOutputLimitRecovery(const agent_runtime::AssistantMessage& message,
                                              int attempts, int max_retries);

// True when the output limit cut the response off before any visible text.
bool IsOutputLimitCutOff(const agent_runtime::AssistantMessage& message);

struct OutputLimitRecoveryExtensionOptions {
  int max_retries = kDefaultOutputLimitMaxRetries;
  std::function<void(const OutputLimitRecoveryObservation&)> on_continue;
  std::function<void(const OutputLimitRecoveryObservation&)> on_retry;
  std::function<void(const OutputLimitRecoveryObservation&)> on_recovered;
  std::function<void(const OutputLimitRecoveryObservation&)> on_exhausted;
  std::string id = "output-limit-recovery";
  std::string description =
      "Continue or retry a response cut off by the output limit, then fail visibly.";
};

// The `<system-reminder>` request hint sent after a compaction folded the
// kept reasoning into its summary (OUTPUT_LIMIT_COMPACTED_PROMPT).
std::string OutputLimitCompactedPrompt();

// Registers the decision on `after_llm_call`, the turn-end reset and the
// after-compaction request hint (output-limit-recovery.ts createOutputLimitRecovery).
AgentExtension OutputLimitRecoveryExtension(OutputLimitRecoveryExtensionOptions options);

}  // namespace mcode::agent_extension
