#include "code-sdk/args.h"

#include <filesystem>

#include "code-sdk/errors.h"

namespace mcode::sdk {
namespace fs = std::filesystem;

namespace {

void Push(std::vector<std::string>& args, const char* flag, const std::string& value) {
  if (value.empty()) return;
  args.push_back(std::string(flag) + "=" + value);
}

}  // namespace

std::vector<std::string> BuildExecArgs(const ExecArgsInput& input) {
  fs::path cwd = input.thread.cwd.empty() ? fs::current_path() : fs::path(input.thread.cwd);
  std::error_code ec;
  cwd = fs::weakly_canonical(cwd, ec);
  if (ec) cwd = cwd.lexically_normal();

  std::vector<std::string> args{"exec", "--output-format=stream-json", "--input=-",
                                "--input-format=json", "--cwd=" + cwd.string()};
  Push(args, "--model", input.thread.model);
  Push(args, "--effort", input.thread.effort);
  if (input.thread.permission) {
    Push(args, "--permission", PolicyName(*input.thread.permission));
  }
  if (input.thread.prompt_mode) Push(args, "--prompt-mode", PromptModeName(*input.thread.prompt_mode));
  Push(args, "--config", input.config_path);
  // A continued Session keeps the context mode it was created with.
  if (input.session_id.empty()) {
    if (input.thread.mode) Push(args, "--mode", ContextModeName(*input.thread.mode));
  } else {
    Push(args, "--session", input.session_id);
  }
  Push(args, "--system-prompt-file", input.system_prompt_file);
  Push(args, "--append-system-prompt-file", input.append_system_prompt_file);
  for (const std::string& file : input.run.files) Push(args, "--file", file);
  if (input.run.timeout_ms > 0) {
    Push(args, "--timeout", std::to_string(input.run.timeout_ms) + "ms");
  }
  if (input.run.max_steps > 0) Push(args, "--max-steps", std::to_string(input.run.max_steps));
  return args;
}

void ValidateThreadOptions(const ThreadOptions& options, bool resuming) {
  if (options.mode && resuming && *options.mode == ContextMode::kLightweight) {
    throw Error(ErrorKind::kInvocation,
                "mode \"lightweight\" requires a new Thread; it cannot be resumed.");
  }
}

void ValidateRunOptions(const RunOptions& options) {
  if (options.timeout_ms != 0 && (options.timeout_ms <= 0 || options.timeout_ms > kMaxTimeoutMs)) {
    throw Error(ErrorKind::kInvocation,
                "timeoutMs must be a positive integer number of milliseconds no greater than " +
                    std::to_string(kMaxTimeoutMs) + ".");
  }
  if (options.max_steps < 0) {
    throw Error(ErrorKind::kInvocation, "maxSteps must be a positive integer.");
  }
}

}  // namespace mcode::sdk
