#pragma once

// Local background-task manager: spawns a shell job, captures its output and
// reports a terminal status when it exits. Mirrors the local manager of
// packages/agent-modules/background-task/src/manager.ts + local.ts.

#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "agent-modules/background-task/types.h"

namespace mcode::agent_modules::background_task {

class Manager {
 public:
  Manager() = default;
  ~Manager();

  Manager(const Manager&) = delete;
  Manager& operator=(const Manager&) = delete;

  // Starts `command` with /bin/sh in `workspace`. `owner_session_id` scopes
  // List. The task starts as running once the child is forked.
  bool Start(const std::string& owner_session_id, Kind kind, const std::string& description,
             const std::string& command, const std::string& workspace, Task& out,
             std::string& error);

  bool Get(const std::string& task_id, Task& out) const;
  std::vector<Task> List(const std::string& owner_session_id) const;

  // Reads captured output after `offset` bytes.
  bool Read(const std::string& task_id, std::int64_t offset, std::size_t limit_bytes,
            OutputRead& out) const;
  bool Tail(const std::string& task_id, std::size_t limit_bytes, OutputRead& out) const;

  // Sends SIGTERM, or SIGKILL when `force` is set, to the process group.
  bool Cancel(const std::string& task_id, bool force, std::string& error);

  // Blocks until the task reaches a terminal status or `timeout_ms` elapses.
  bool Wait(const std::string& task_id, std::int64_t timeout_ms, Task& out) const;

 private:
  struct State {
    mutable std::mutex mutex;
    mutable std::condition_variable done;
    Task task;
    std::string output;
    bool finished = false;
  };

  std::shared_ptr<State> Find(const std::string& task_id) const;

  mutable std::mutex mutex_;
  std::map<std::string, std::shared_ptr<State>> tasks_;
};

}  // namespace mcode::agent_modules::background_task
