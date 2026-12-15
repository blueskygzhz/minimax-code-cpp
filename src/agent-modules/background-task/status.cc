#include "agent-modules/background-task/status.h"

namespace mcode::agent_modules::background_task {

bool IsActiveStatus(Status status) {
  return status == Status::kQueued || status == Status::kRunning || status == Status::kStopping;
}

bool IsTerminalStatus(Status status) {
  return status == Status::kSucceeded || status == Status::kFailed ||
         status == Status::kCanceled || status == Status::kLost;
}

bool CanTransition(Status from, Status to) {
  if (from == to) return true;
  if (IsTerminalStatus(from)) return false;
  switch (from) {
    case Status::kQueued:
      return to == Status::kRunning || to == Status::kStopping || IsTerminalStatus(to);
    case Status::kRunning:
      return to == Status::kStopping || IsTerminalStatus(to);
    case Status::kStopping:
      return IsTerminalStatus(to);
    default:
      return false;
  }
}

}  // namespace mcode::agent_modules::background_task
