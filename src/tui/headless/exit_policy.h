#pragma once

// Stable exit codes of `mcode exec`, from packages/tui/src/headless/exit-policy.ts.

#include "protocol/local.h"
#include "shared/error.h"

namespace mcode::tui {

enum ExitCode : int {
  kExitSuccess = 0,
  kExitInvocation = 2,
  kExitConfig = 3,
  kExitRuntime = 4,
  kExitTimeout = 6,
  kExitLimit = 7,
  kExitInternal = 70,
  kExitCancelled = 130,
  kExitBrokenPipe = 141,
};

int ExitCodeForStatus(protocol::ExecStatus status, const shared::Error& error);
int ExitCodeForError(const shared::Error& error);

}  // namespace mcode::tui
