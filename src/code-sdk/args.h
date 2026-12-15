#pragma once

// `mcode exec` argv construction and option validation. Mirrors
// packages/code-sdk/src/args.ts: the prompt travels over stdin and system
// prompts through temporary files, so argv carries only flags, identifiers and
// paths. Values use `--flag=value` so a value starting with `-` is never read
// as a flag.

#include <optional>
#include <string>
#include <vector>

#include "code-sdk/exec_process.h"
#include "code-sdk/types.h"

namespace mcode::sdk {

struct ExecArgsInput {
  std::string config_path;
  ThreadOptions thread;
  // Existing Session to continue; empty creates a new one.
  std::string session_id;
  RunOptions run;
  std::string system_prompt_file;
  std::string append_system_prompt_file;
};

std::vector<std::string> BuildExecArgs(const ExecArgsInput& input);

// Throws Error(kInvocation) when an option is not one the CLI accepts.
void ValidateThreadOptions(const ThreadOptions& options, bool resuming);
void ValidateRunOptions(const RunOptions& options);

// Largest accepted timeout: `timeoutMs + backstopExtraMs` must fit a signed
// 32-bit timer (packages/code-sdk/src/args.ts MAX_TIMEOUT_MS).
inline constexpr std::int64_t kMaxTimeoutMs = 2147483647 - kBackstopExtraMs;

}  // namespace mcode::sdk
