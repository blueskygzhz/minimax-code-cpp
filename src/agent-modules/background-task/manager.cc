#include "agent-modules/background-task/manager.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <thread>
#include <unistd.h>
#include <sys/wait.h>

#include "agent-modules/background-task/status.h"
#include "agent-runtime/types.h"
#include "shared/uuid.h"

namespace mcode::agent_modules::background_task {

namespace {

std::string NewTaskId() { return "bg_" + shared::NewUuid(); }

}  // namespace

Manager::~Manager() = default;

std::shared_ptr<Manager::State> Manager::Find(const std::string& task_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = tasks_.find(task_id);
  return it == tasks_.end() ? nullptr : it->second;
}

bool Manager::Start(const std::string& owner_session_id, Kind kind,
                    const std::string& description, const std::string& command,
                    const std::string& workspace, Task& out, std::string& error) {
  int pipe_fds[2];
  if (pipe(pipe_fds) != 0) {
    error = std::string("pipe() failed: ") + std::strerror(errno);
    return false;
  }

  const pid_t pid = fork();
  if (pid < 0) {
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    error = std::string("fork() failed: ") + std::strerror(errno);
    return false;
  }
  if (pid == 0) {
    setpgid(0, 0);
    dup2(pipe_fds[1], STDOUT_FILENO);
    dup2(pipe_fds[1], STDERR_FILENO);
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    if (!workspace.empty() && chdir(workspace.c_str()) != 0) _exit(127);
    execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
    _exit(127);
  }

  setpgid(pid, pid);
  close(pipe_fds[1]);

  auto state = std::make_shared<State>();
  const std::int64_t now = agent_runtime::NowMillis();
  state->task.task_id = NewTaskId();
  state->task.kind = kind;
  state->task.status = Status::kRunning;
  state->task.owner_session_id = owner_session_id;
  state->task.description = description;
  state->task.command = command;
  state->task.workspace = workspace;
  state->task.pid = pid;
  state->task.created_at = now;
  state->task.updated_at = now;
  state->task.started_at = now;
  out = state->task;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    tasks_[state->task.task_id] = state;
  }

  const int read_fd = pipe_fds[0];
  std::thread([state, read_fd, pid]() {
    char buffer[4096];
    for (;;) {
      const ssize_t n = read(read_fd, buffer, sizeof(buffer));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      std::lock_guard<std::mutex> lock(state->mutex);
      state->output.append(buffer, static_cast<std::size_t>(n));
    }
    close(read_fd);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }

    std::lock_guard<std::mutex> lock(state->mutex);
    state->task.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (state->task.status == Status::kStopping) {
      state->task.status = Status::kCanceled;
    } else if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
      state->task.status = Status::kSucceeded;
    } else {
      state->task.status = Status::kFailed;
      state->task.error = Error{"command exited with status " + std::to_string(state->task.exit_code),
                                "NONZERO_EXIT"};
    }
    state->task.finished_at = agent_runtime::NowMillis();
    state->task.updated_at = state->task.finished_at;
    state->finished = true;
    state->done.notify_all();
  }).detach();
  return true;
}

bool Manager::Get(const std::string& task_id, Task& out) const {
  std::shared_ptr<State> state = Find(task_id);
  if (!state) return false;
  std::lock_guard<std::mutex> lock(state->mutex);
  out = state->task;
  return true;
}

std::vector<Task> Manager::List(const std::string& owner_session_id) const {
  std::vector<std::shared_ptr<State>> states;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [id, state] : tasks_) states.push_back(state);
  }
  std::vector<Task> out;
  for (const std::shared_ptr<State>& state : states) {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (owner_session_id.empty() || state->task.owner_session_id == owner_session_id) {
      out.push_back(state->task);
    }
  }
  return out;
}

bool Manager::Read(const std::string& task_id, std::int64_t offset, std::size_t limit_bytes,
                   OutputRead& out) const {
  std::shared_ptr<State> state = Find(task_id);
  if (!state) return false;
  std::lock_guard<std::mutex> lock(state->mutex);
  const std::string& output = state->output;
  const std::size_t start =
      offset <= 0 ? 0 : std::min(static_cast<std::size_t>(offset), output.size());
  const std::size_t length =
      limit_bytes == 0 ? std::string::npos : std::min(limit_bytes, output.size() - start);
  out.content = output.substr(start, length);
  out.next_offset = static_cast<std::int64_t>(start + out.content.size());
  out.truncated = out.next_offset < static_cast<std::int64_t>(output.size());
  return true;
}

bool Manager::Tail(const std::string& task_id, std::size_t limit_bytes, OutputRead& out) const {
  std::shared_ptr<State> state = Find(task_id);
  if (!state) return false;
  std::lock_guard<std::mutex> lock(state->mutex);
  const std::string& output = state->output;
  const std::size_t start = output.size() > limit_bytes ? output.size() - limit_bytes : 0;
  out.content = output.substr(start);
  out.next_offset = static_cast<std::int64_t>(output.size());
  out.truncated = start > 0;
  return true;
}

bool Manager::Cancel(const std::string& task_id, bool force, std::string& error) {
  std::shared_ptr<State> state = Find(task_id);
  if (!state) {
    error = "unknown task " + task_id;
    return false;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  Task& task = state->task;
  if (IsTerminalStatus(task.status)) {
    error = std::string("task is already ") + StatusName(task.status);
    return false;
  }
  if (!CanTransition(task.status, Status::kStopping)) {
    error = "cannot cancel a task in status " + std::string(StatusName(task.status));
    return false;
  }
  task.status = Status::kStopping;
  task.updated_at = agent_runtime::NowMillis();
  if (task.pid > 0) kill(-static_cast<pid_t>(task.pid), force ? SIGKILL : SIGTERM);
  return true;
}

bool Manager::Wait(const std::string& task_id, std::int64_t timeout_ms, Task& out) const {
  std::shared_ptr<State> state = Find(task_id);
  if (!state) return false;
  std::unique_lock<std::mutex> lock(state->mutex);
  state->done.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                       [&state] { return state->finished; });
  out = state->task;
  return true;
}

}  // namespace mcode::agent_modules::background_task
