#include "tui/headless/exit_policy.h"

namespace mcode::tui {

int ExitCodeForStatus(protocol::ExecStatus status, const shared::Error& error) {
  switch (status) {
    case protocol::ExecStatus::kSucceeded:
      return kExitSuccess;
    case protocol::ExecStatus::kTimeout:
      return kExitTimeout;
    case protocol::ExecStatus::kCancelled:
      return kExitCancelled;
    case protocol::ExecStatus::kLimitExceeded:
      return kExitLimit;
    case protocol::ExecStatus::kFailed:
      break;
  }
  if (error.category == shared::ErrorCategory::kConfig) return kExitConfig;
  if (error.category == shared::ErrorCategory::kInternal) return kExitInternal;
  return kExitRuntime;
}

int ExitCodeForError(const shared::Error& error) {
  if (error.category == shared::ErrorCategory::kConfig) return kExitConfig;
  if (error.category == shared::ErrorCategory::kInternal) return kExitInternal;
  return kExitRuntime;
}

}  // namespace mcode::tui
