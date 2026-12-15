#include "agent-modules/background-task/types.h"

namespace mcode::agent_modules::background_task {

const char* KindName(Kind kind) {
  switch (kind) {
    case Kind::kBash:
      return "bash";
    case Kind::kSubagent:
      return "subagent";
    case Kind::kWorkflow:
      return "workflow";
    case Kind::kCustom:
      return "custom";
  }
  return "bash";
}

const char* StatusName(Status status) {
  switch (status) {
    case Status::kQueued:
      return "queued";
    case Status::kRunning:
      return "running";
    case Status::kStopping:
      return "stopping";
    case Status::kSucceeded:
      return "succeeded";
    case Status::kFailed:
      return "failed";
    case Status::kCanceled:
      return "canceled";
    case Status::kLost:
      return "lost";
  }
  return "lost";
}

bool ParseStatus(const std::string& text, Status& out) {
  if (text == "queued") return out = Status::kQueued, true;
  if (text == "running") return out = Status::kRunning, true;
  if (text == "stopping") return out = Status::kStopping, true;
  if (text == "succeeded") return out = Status::kSucceeded, true;
  if (text == "failed") return out = Status::kFailed, true;
  if (text == "canceled") return out = Status::kCanceled, true;
  if (text == "lost") return out = Status::kLost, true;
  return false;
}

}  // namespace mcode::agent_modules::background_task
