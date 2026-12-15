#include "code-sdk/exec_process.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/wait.h>
#include <thread>
#include <time.h>
#include <unistd.h>

#include "code-sdk/errors.h"

namespace mcode::sdk {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kStderrTailBytes = 64 * 1024;

std::vector<char*> BuildArgv(const std::string& bin, const std::vector<std::string>& args) {
  std::vector<char*> argv;
  argv.reserve(args.size() + 2);
  argv.push_back(const_cast<char*>(bin.c_str()));
  for (const std::string& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
  argv.push_back(nullptr);
  return argv;
}

Clock::time_point After(Clock::time_point from, std::int64_t ms) {
  return from + std::chrono::milliseconds(ms);
}

// Writes the prompt on a dedicated thread so a CLI that never reads stdin cannot hold up the
// read loop. SIGPIPE is blocked on this thread only: a CLI that exits before reading its
// stdin must not kill the host process.
void WritePrompt(int fd, std::string text) {
  sigset_t pipe_only;
  sigemptyset(&pipe_only);
  sigaddset(&pipe_only, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &pipe_only, nullptr);
  std::size_t offset = 0;
  while (offset < text.size()) {
    const ssize_t n = write(fd, text.data() + offset, text.size() - offset);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    offset += static_cast<std::size_t>(n);
  }
  close(fd);
  // A write to a closed pipe leaves a SIGPIPE pending on this thread; consume it.
  timespec no_wait{0, 0};
  sigtimedwait(&pipe_only, nullptr, &no_wait);
}

}  // namespace

ProcessResult ExecStream(const std::string& bin, const std::vector<std::string>& args,
                         const std::string& stdin_text, const std::string& cwd,
                         const Environment& env, std::int64_t backstop_ms,
                         const LineHandler& on_line, const std::atomic<bool>* abort,
                         const EnvironmentMap& env_overrides) {
  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  auto close_pipes = [&]() {
    for (int* pipe_fds : {in_pipe, out_pipe, err_pipe}) {
      for (int i = 0; i < 2; ++i) {
        if (pipe_fds[i] >= 0) close(pipe_fds[i]);
        pipe_fds[i] = -1;
      }
    }
  };
  if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
    const std::string reason = std::strerror(errno);
    close_pipes();
    throw Error(ErrorKind::kInvocation, "cannot create a pipe: " + reason);
  }

  const pid_t pid = fork();
  if (pid < 0) {
    const std::string reason = std::strerror(errno);
    close_pipes();
    throw Error(ErrorKind::kInvocation, "cannot fork: " + reason);
  }
  if (pid == 0) {
    setpgid(0, 0);
    dup2(in_pipe[0], STDIN_FILENO);
    dup2(out_pipe[1], STDOUT_FILENO);
    dup2(err_pipe[1], STDERR_FILENO);
    for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1]}) {
      close(fd);
    }
    // Children do not inherit a SIGPIPE disposition the host may have set.
    signal(SIGPIPE, SIG_DFL);
    if (!cwd.empty() && chdir(cwd.c_str()) != 0) _exit(127);
    if (env.has_value()) {
      if (clearenv() != 0) _exit(127);
      for (const auto& [key, value] : *env) {
        if (setenv(key.c_str(), value.c_str(), 1) != 0) _exit(127);
      }
    }
    for (const auto& [key, value] : env_overrides) {
      if (setenv(key.c_str(), value.c_str(), 1) != 0) _exit(127);
    }
    std::vector<char*> argv = BuildArgv(bin, args);
    execv(bin.c_str(), argv.data());
    _exit(127);
  }

  setpgid(pid, pid);
  close(in_pipe[0]);
  close(out_pipe[1]);
  close(err_pipe[1]);
  in_pipe[0] = -1;
  out_pipe[1] = -1;
  err_pipe[1] = -1;
  std::thread(WritePrompt, in_pipe[1], stdin_text).detach();
  in_pipe[1] = -1;

  ProcessResult result;
  const Clock::time_point started = Clock::now();
  const bool has_backstop = backstop_ms > 0;
  const Clock::time_point backstop_at = After(started, backstop_ms);
  bool cancel_sent = false;
  bool cancel_killed = false;
  Clock::time_point cancel_kill_at{};
  bool completed_kill_armed = false;
  bool completed_killed = false;
  Clock::time_point completed_kill_at{};
  bool exited = false;
  bool status_known = false;
  Clock::time_point exited_at{};
  int status = 0;

  bool stdout_open = true;
  bool stderr_open = true;
  bool stopped = false;
  std::string partial;
  std::string stderr_text;
  std::exception_ptr handler_error;
  char buffer[8192];

  // Stops the child by SIGTERM (its cancel signal) once; SIGKILL follows after the grace period.
  auto send_cancel = [&](Clock::time_point now) {
    if (cancel_sent || exited) return;
    cancel_sent = true;
    kill(pid, SIGTERM);
    cancel_kill_at = After(now, process_timings.cancel_grace_ms);
  };

  auto handle_line = [&](const std::string& line, Clock::time_point now) {
    if (result.completed || stopped) return;
    LineAction action = LineAction::kContinue;
    try {
      action = on_line(line);
    } catch (...) {
      handler_error = std::current_exception();
      action = LineAction::kStop;
    }
    if (action == LineAction::kCompleted) {
      result.completed = true;
      completed_kill_armed = true;
      completed_kill_at = After(now, process_timings.terminate_grace_ms);
    } else if (action == LineAction::kStop) {
      stopped = true;
      result.stopped = true;
      send_cancel(now);
    }
  };

  while (true) {
    const Clock::time_point now = Clock::now();
    if (!exited) {
      const pid_t reaped = waitpid(pid, &status, WNOHANG);
      // ECHILD: the host reaps children itself (SIGCHLD ignored). The status is then unknown.
      if (reaped == pid || (reaped < 0 && errno == ECHILD)) {
        exited = true;
        status_known = reaped == pid;
        exited_at = now;
      }
    }
    if (exited && !stdout_open && !stderr_open) break;
    // Normally the pipes close right after exit; a grandchild holding them must not stall us.
    if (exited && now >= After(exited_at, process_timings.exit_drain_ms)) break;

    if (!exited) {
      if (has_backstop && !result.timed_out && now >= backstop_at) {
        result.timed_out = true;
        kill(-pid, SIGKILL);
      }
      if (abort != nullptr && abort->load() && !cancel_sent) {
        result.aborted = true;
        send_cancel(now);
      }
      if (cancel_sent && !cancel_killed && now >= cancel_kill_at) {
        cancel_killed = true;
        kill(-pid, SIGKILL);
      }
    }
    if (completed_kill_armed && !completed_killed && !exited && now >= completed_kill_at) {
      completed_killed = true;
      kill(-pid, SIGKILL);
    }

    if (!stdout_open && !stderr_open) {
      // Only the exit is pending; poll for it without blocking the escalation timers.
      poll(nullptr, 0, 10);
      continue;
    }

    pollfd entries[2];
    int count = 0;
    int stdout_index = -1;
    int stderr_index = -1;
    if (stdout_open) {
      stdout_index = count;
      entries[count++] = pollfd{out_pipe[0], POLLIN, 0};
    }
    if (stderr_open) {
      stderr_index = count;
      entries[count++] = pollfd{err_pipe[0], POLLIN, 0};
    }
    const int ready = poll(entries, static_cast<nfds_t>(count), 20);
    if (ready < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (ready == 0) continue;

    if (stdout_index >= 0 && entries[stdout_index].revents != 0) {
      const ssize_t n = read(out_pipe[0], buffer, sizeof(buffer));
      if (n < 0 && errno == EINTR) {
        // Retry on the next iteration.
      } else if (n <= 0) {
        stdout_open = false;
      } else {
        partial.append(buffer, static_cast<std::size_t>(n));
        std::size_t newline = partial.find('\n');
        while (newline != std::string::npos) {
          const std::string line = partial.substr(0, newline);
          partial.erase(0, newline + 1);
          handle_line(line, Clock::now());
          newline = partial.find('\n');
        }
      }
    }
    if (stderr_index >= 0 && entries[stderr_index].revents != 0) {
      const ssize_t n = read(err_pipe[0], buffer, sizeof(buffer));
      if (n < 0 && errno == EINTR) {
        // Retry on the next iteration.
      } else if (n <= 0) {
        stderr_open = false;
      } else {
        stderr_text.append(buffer, static_cast<std::size_t>(n));
        if (stderr_text.size() > kStderrTailBytes) {
          stderr_text.erase(0, stderr_text.size() - kStderrTailBytes);
        }
      }
    }
  }

  // A final line without a newline is still a line.
  if (!partial.empty()) handle_line(partial, Clock::now());
  if (stdout_open) close(out_pipe[0]);
  if (stderr_open) close(err_pipe[0]);
  if (!exited) {
    // Only reached when poll() failed; the child must not outlive the Run.
    kill(-pid, SIGKILL);
    pid_t reaped = -1;
    do {
      reaped = waitpid(pid, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    status_known = reaped == pid;
  }
  if (status_known && WIFEXITED(status)) {
    result.exit_code = WEXITSTATUS(status);
  } else if (status_known && WIFSIGNALED(status)) {
    result.signal = WTERMSIG(status);
  }
  result.stderr_tail = std::move(stderr_text);
  if (handler_error) std::rethrow_exception(handler_error);
  return result;
}

}  // namespace mcode::sdk
