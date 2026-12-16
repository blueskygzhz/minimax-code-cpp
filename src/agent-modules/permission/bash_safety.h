#pragma once

// Deterministic shell safety checks used by the bash permission checker.
// Mirrors the shape of packages/agent-modules/permission/src/tools/
// bash-safety-scan.ts, bash-split.ts, bash-safe-first-words.ts and
// bash-write-target.ts without porting the full shell grammar.

#include <string>
#include <vector>

namespace mcode::agent_modules::permission {

// Splits on command separators outside quotes, preserving redirection operators.
std::vector<std::string> SplitShellCommands(const std::string& command);

// Catastrophic commands a local classifier never approves unattended.
bool IsDangerousCommand(const std::string& command);

// First word of a command, skipping environment assignments and wrappers.
std::string FirstCommandWord(const std::string& command);

// Commands that only read or inspect state.
bool IsSafeFirstWord(const std::string& word);

// Redirection targets of `>`, `>>`, `tee`, `rm`, `mv`, `cp`, `sed -i`.
std::vector<std::string> WriteTargets(const std::string& command);

}  // namespace mcode::agent_modules::permission
