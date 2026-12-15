#pragma once

// Background task identity, state and output. Mirrors
// packages/agent-modules/background-task/src/types.ts for the headless
// subset: local bash jobs owned by one session.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mcode::agent_modules::background_task {

enum class Kind { kBash, kSubagent, kWorkflow, kCustom };

enum class Status { kQueued, kRunning, kStopping, kSucceeded, kFailed, kCanceled, kLost };

const char* KindName(Kind kind);
const char* StatusName(Status status);
bool ParseStatus(const std::string& text, Status& out);

struct Error {
  std::string message;
  std::string code;
};

struct Task {
  std::string task_id;
  Kind kind = Kind::kBash;
  Status status = Status::kQueued;
  std::string owner_session_id;
  std::string description;
  std::string command;
  std::string workspace;
  std::int64_t pid = 0;
  int exit_code = -1;
  std::int64_t created_at = 0;
  std::int64_t updated_at = 0;
  std::int64_t started_at = 0;
  std::int64_t finished_at = 0;
  std::optional<Error> error;
};

struct OutputChunk {
  std::string stream;  // "stdout" | "stderr" | "final_result"
  std::string content;
  std::int64_t offset = 0;
  std::int64_t timestamp = 0;
};

struct OutputRead {
  std::string content;
  std::int64_t next_offset = 0;
  bool truncated = false;
  std::string summary;
};

}  // namespace mcode::agent_modules::background_task
