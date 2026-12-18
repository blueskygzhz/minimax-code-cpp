#include "agent-tools/builtin_tools.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include "agent-tools/fs_util.h"
#include "agent-modules/background-task/manager.h"

namespace mcode::agent_tools {

namespace background_task = mcode::agent_modules::background_task;
namespace fs = std::filesystem;
namespace {

using json = nlohmann::json;

constexpr std::size_t kMaxCaptureBytes = 4 * 1024 * 1024;
constexpr std::int64_t kDefaultTimeoutMs = 120000;
constexpr std::int64_t kMaxTimeoutMs = 300000;

class BashTool : public agent_core::Tool {
 public:
  BashTool(fs::path workspace, background_task::Manager* background,
           std::string session_id, const std::atomic<bool>* cancel)
      : workspace_(std::move(workspace)),
        background_(background),
        session_id_(std::move(session_id)),
        cancel_(cancel) {
    definition_.name = "bash";
    definition_.execution_mode = agent_core::ToolExecutionMode::kSequential;
    definition_.description =
        "Executes a shell command and returns its output.\n\n"
        "- Each call starts in the session workspace. Changes to the working directory and "
        "shell state do not persist between calls.\n"
        "- Use dedicated `read`, `write`, `edit`, `grep`, and `glob` tools for file operations.\n"
        "- The shell is non-interactive: no TTY or stdin prompts.";
    definition_.schema = {
        {"type", "object"},
        {"properties",
         {{"command", {{"type", "string"}, {"description", "The command to execute"}}},
          {"description", {{"type", "string"}, {"description", "A short description of what this command does, shown to the user."}}},
          {"timeout_ms", {{"type", "number"}, {"description", "Total command timeout in milliseconds. Default 120000ms, max 300000ms."}}},
          {"run_in_background", {{"type", "boolean"}, {"description", "Start in the background and return a task id immediately."}}}}},
        {"required", json::array({"command"})},
        {"additionalProperties", false}};
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const json& args) override {
    std::string command;
    if (std::string error = ReadRequiredString(args, "command", command); !error.empty()) {
      return {definition_.name, error, true};
    }
    if (ReadOptionalBool(args, "run_in_background", false)) {
      if (background_ == nullptr) {
        return {definition_.name, "Background execution is not available in this build.", true};
      }
      std::string description;
      ReadOptionalString(args, "description", description);
      if (description.empty()) description = "bash";
      background_task::Task task;
      std::string error;
      if (!background_->Start(session_id_, background_task::Kind::kBash, description, command,
                              workspace_.string(), task, error)) {
        return {definition_.name, "Failed to start the background task: " + error, true};
      }
      return {definition_.name,
              "Started background task " + task.task_id + " (pid " + std::to_string(task.pid) +
                  "). Use the task id to read its output or stop it.",
              false};
    }
    std::int64_t timeout_ms = ReadOptionalInt(args, "timeout_ms").value_or(kDefaultTimeoutMs);
    if (timeout_ms <= 0) timeout_ms = kDefaultTimeoutMs;
    if (timeout_ms > kMaxTimeoutMs) timeout_ms = kMaxTimeoutMs;

    int pipe_fds[2];
    if (pipe(pipe_fds) != 0) {
      return {definition_.name, "pipe() failed: " + std::string(std::strerror(errno)), true};
    }

    const pid_t pid = fork();
    if (pid < 0) {
      close(pipe_fds[0]);
      close(pipe_fds[1]);
      return {definition_.name, "fork() failed: " + std::string(std::strerror(errno)), true};
    }
    if (pid == 0) {
      setpgid(0, 0);  // own group so a timeout kills the whole pipeline
      dup2(pipe_fds[1], STDOUT_FILENO);
      dup2(pipe_fds[1], STDERR_FILENO);
      close(pipe_fds[0]);
      close(pipe_fds[1]);
      if (chdir(workspace_.c_str()) != 0) _exit(127);
      execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
      _exit(127);
    }

    setpgid(pid, pid);
    close(pipe_fds[1]);

    std::string output;
    bool timed_out = false;
    bool cancelled = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buffer[4096];
    while (true) {
      // A cancelled Turn (or run_code) stops the command at the next slice, not at its timeout.
      if (cancel_ != nullptr && cancel_->load()) {
        cancelled = true;
        break;
      }
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      if (remaining.count() <= 0) {
        timed_out = true;
        break;
      }
      pollfd entry{pipe_fds[0], POLLIN, 0};
      const int slice = static_cast<int>(std::min<std::int64_t>(remaining.count(), 100));
      const int ready = poll(&entry, 1, slice);
      if (ready < 0 && errno == EINTR) continue;
      if (ready == 0) continue;
      const ssize_t n = read(pipe_fds[0], buffer, sizeof(buffer));
      if (n <= 0) break;
      if (output.size() < kMaxCaptureBytes) {
        output.append(buffer, static_cast<std::size_t>(n));
      }
    }

    if (timed_out || cancelled) kill(-pid, SIGKILL);
    close(pipe_fds[0]);

    int status = 0;
    waitpid(pid, &status, 0);

    Truncated shown = TruncateTail(output);
    std::string text = shown.text;
    if (shown.truncated) text = "[Output truncated: showing the last lines]\n" + text;

    if (cancelled) {
      return {definition_.name, "Command was cancelled.", true, false, "CANCELLED"};
    }
    if (timed_out) {
      text += (text.empty() ? "" : "\n") + std::string("Command timed out after ") +
              std::to_string(timeout_ms) + "ms";
      return {definition_.name, text, true, false, "BASH_TIMEOUT", shown.truncated};
    }
    const int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (exit_code != 0) {
      text += (text.empty() ? "" : "\n") + std::string("Command exited with code ") +
              std::to_string(exit_code);
      return {definition_.name, text, true, false, "EXIT_" + std::to_string(exit_code),
              shown.truncated};
    }
    return {definition_.name, text.empty() ? "(no output)" : text, false, false,
            "EXIT_0", shown.truncated};
  }

 private:
  fs::path workspace_;
  background_task::Manager* background_ = nullptr;
  std::string session_id_;
  const std::atomic<bool>* cancel_ = nullptr;
  agent_core::ToolDefinition definition_;
};

}  // namespace

std::unique_ptr<agent_core::Tool> MakeBashTool(fs::path workspace,
                                                background_task::Manager* background,
                                                std::string session_id,
                                                const std::atomic<bool>* cancel) {
  return std::make_unique<BashTool>(std::move(workspace), background, std::move(session_id),
                                    cancel);
}

}  // namespace mcode::agent_tools
