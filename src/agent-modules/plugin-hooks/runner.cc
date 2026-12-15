#include "agent-modules/plugin-hooks/runner.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fnmatch.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include "agent-modules/plugin-hooks/parser.h"

namespace mcode::agent_modules::plugin_hooks {
namespace fs = std::filesystem;
namespace {

constexpr std::size_t kMaxHookOutput = 64 * 1024;

std::string ReadAll(int fd, int timeout_ms) {
  std::string output;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  char buffer[4096];
  while (true) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (remaining.count() <= 0) break;
    pollfd entry{fd, POLLIN, 0};
    const int ready = poll(&entry, 1, static_cast<int>(remaining.count()));
    if (ready < 0 && errno == EINTR) continue;
    if (ready <= 0) break;
    const ssize_t n = read(fd, buffer, sizeof(buffer));
    if (n <= 0) break;
    if (output.size() < kMaxHookOutput) output.append(buffer, static_cast<std::size_t>(n));
  }
  return output;
}

}  // namespace

bool MatcherMatches(const std::string& matcher, const std::string& tool_name) {
  if (matcher.empty() || matcher == "*") return true;
  return fnmatch(matcher.c_str(), tool_name.c_str(), 0) == 0;
}

void RunCommand(const config::HookConfig& hook, const nlohmann::json& payload,
                const fs::path& cwd, Outcome& outcome) {
  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  if (pipe(in_pipe) != 0) {
    outcome.reason = "cannot create hook pipes";
    return;
  }
  if (pipe(out_pipe) != 0) {
    close(in_pipe[0]);
    close(in_pipe[1]);
    outcome.reason = "cannot create hook pipes";
    return;
  }

  const pid_t pid = fork();
  if (pid < 0) {
    close(in_pipe[0]);
    close(in_pipe[1]);
    close(out_pipe[0]);
    close(out_pipe[1]);
    outcome.reason = "cannot fork hook process";
    return;
  }
  if (pid == 0) {
    setpgid(0, 0);
    dup2(in_pipe[0], STDIN_FILENO);
    dup2(out_pipe[1], STDOUT_FILENO);
    close(in_pipe[0]);
    close(in_pipe[1]);
    close(out_pipe[0]);
    close(out_pipe[1]);
    if (chdir(cwd.c_str()) != 0) _exit(127);
    execl("/bin/sh", "sh", "-c", hook.command.c_str(), static_cast<char*>(nullptr));
    _exit(127);
  }

  setpgid(pid, pid);
  close(in_pipe[0]);
  close(out_pipe[1]);

  const std::string input = payload.dump();
  std::size_t written = 0;
  while (written < input.size()) {
    const ssize_t n = write(in_pipe[1], input.data() + written, input.size() - written);
    if (n <= 0) break;
    written += static_cast<std::size_t>(n);
  }
  close(in_pipe[1]);

  const int timeout_ms = hook.timeout_seconds > 0 ? hook.timeout_seconds * 1000 : 5000;
  const std::string output = ReadAll(out_pipe[0], timeout_ms);
  close(out_pipe[0]);

  int status = 0;
  bool finished = false;
  for (int i = 0; i < timeout_ms / 20 + 5; ++i) {
    const pid_t waited = waitpid(pid, &status, WNOHANG);
    if (waited == pid) {
      finished = true;
      break;
    }
    usleep(20 * 1000);
  }
  if (!finished) {
    kill(-pid, SIGKILL);
    waitpid(pid, &status, 0);
  }

  outcome.ran = true;
  outcome.exit_code = finished && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  ParseOutput(output, outcome);
  if (outcome.exit_code == 2 && !outcome.blocked) {
    outcome.blocked = true;
    if (outcome.reason.empty()) {
      outcome.reason = output.empty() ? "Blocked by hook (exit code 2)." : output;
    }
  }
}

}  // namespace mcode::agent_modules::plugin_hooks
