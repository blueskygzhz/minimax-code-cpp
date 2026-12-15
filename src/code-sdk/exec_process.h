#pragma once

// Child-process driver for one `mcode exec` Run: argv in, prompt on stdin,
// JSONL on stdout, stderr tail captured for diagnostics. Mirrors the process
// handling of packages/code-sdk/src/exec-process.ts (timings, cancellation,
// the timeout backstop and the exit drain).

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "code-sdk/types.h"

namespace mcode::sdk {

// Shutdown budget of the CLI (60 s) plus startup slack (30 s): the SDK timer starts at spawn,
// while the CLI's own `--timeout` timer starts only after access, session and model resolution.
inline constexpr std::int64_t kBackstopExtraMs = 60000 + 30000;

// packages/code-sdk/src/exec-process.ts `processTimings`. Mutable so tests can shorten them.
struct ProcessTimings {
  // SIGTERM -> SIGKILL after an abort.
  std::int64_t cancel_grace_ms = 60000;
  // After exec.completed, how long a lingering CLI may take to exit before SIGKILL.
  std::int64_t terminate_grace_ms = 5000;
  // Extra time after `timeoutMs` before the SDK force-kills a CLI that did not stop itself.
  std::int64_t backstop_extra_ms = kBackstopExtraMs;
  // After the CLI exits, how long to keep reading stdout / stderr. A grandchild that inherited
  // the pipes can keep them open; the run does not wait for it indefinitely.
  std::int64_t exit_drain_ms = 2000;
};

inline ProcessTimings process_timings;

struct ProcessResult {
  int exit_code = -1;       // -1 when the child died from a signal
  int signal = 0;           // terminating signal, 0 when it exited normally
  bool completed = false;   // the terminal event (exec.completed) was seen
  bool timed_out = false;   // the SDK backstop force-stopped the CLI
  bool aborted = false;     // the cancellation flag was set while the CLI was running
  bool stopped = false;     // the line handler asked to stop (protocol failure)
  std::string stderr_tail;  // at most 64 KiB
};

// What the line handler asks the driver to do next.
enum class LineAction {
  kContinue,   // keep reading
  kCompleted,  // terminal event: later lines are ignored and a lingering CLI is SIGKILLed
  kStop,       // failure: SIGTERM the CLI and ignore the rest of stdout
};

using LineHandler = std::function<LineAction(const std::string& line)>;

// Runs `bin args` with `stdin_text` on stdin and passes each stdout line to `on_line`.
// `backstop_ms` > 0 SIGKILLs a child that has not exited by then; 0 disables it.
// `abort` (optional) cancels the child: SIGTERM, then SIGKILL after the cancel grace period.
// Throws Error(kInvocation) when the pipes or the child cannot be created.
ProcessResult ExecStream(const std::string& bin, const std::vector<std::string>& args,
                         const std::string& stdin_text, const std::string& cwd,
                         const Environment& env, std::int64_t backstop_ms,
                         const LineHandler& on_line, const std::atomic<bool>* abort,
                         const EnvironmentMap& env_overrides = {});

}  // namespace mcode::sdk
