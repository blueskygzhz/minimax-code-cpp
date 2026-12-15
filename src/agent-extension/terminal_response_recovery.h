#pragma once

// `terminalResponseRecoveryExtension`: gives a post-tool empty assistant
// response one bounded recovery request, then fails with `terminal_empty`.
// Mirrors packages/agent-extension/src/terminal-response-recovery.ts.

#include <functional>
#include <string>

#include "agent-extension/api.h"

namespace mcode::agent_extension {

struct TerminalRecoveryObservation {
  std::string session_id;
  std::string turn_id;
  int attempts = 0;
};

struct TerminalResponseRecoveryExtensionOptions {
  std::string retry_prompt;
  std::function<void(const TerminalRecoveryObservation&)> on_recovered;
  std::function<void(const TerminalRecoveryObservation&)> on_failed;
  std::string id = "terminal-response-recovery";
  std::string description =
      "Retry one empty post-tool terminal response, then fail visibly with terminal_empty.";
};

inline constexpr const char* kTerminalEmptyRetryPrompt =
    "The tools completed, but your response was empty. Provide a concise final response "
    "summarizing the result for the user.";

AgentExtension TerminalResponseRecoveryExtension(TerminalResponseRecoveryExtensionOptions options);

}  // namespace mcode::agent_extension
