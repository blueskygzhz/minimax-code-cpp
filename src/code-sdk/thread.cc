#include "code-sdk/thread.h"

#include <filesystem>
#include <fstream>

#include "code-sdk/args.h"
#include "code-sdk/errors.h"
#include "code-sdk/exec_process.h"
#include "code-sdk/protocol.h"
#include "shared/strings.h"
#include "shared/uuid.h"

namespace mcode::sdk {

namespace {

// System prompts travel through a temp file so argv stays free of text.
class TempFile {
 public:
  explicit TempFile(const std::string& content) {
    std::error_code ec;
    const std::filesystem::path path =
        std::filesystem::temp_directory_path(ec) /
        ("mcode-sdk-" + shared::NewUuid() + ".txt");
    if (ec) return;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << content;
    if (!out) return;
    path_ = path;
    path_text_ = path.string();
  }

  ~TempFile() {
    if (path_.empty()) return;
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }

  const std::string& path() const { return path_text_; }
  bool valid() const { return !path_.empty(); }

 private:
  std::filesystem::path path_;
  std::string path_text_;
};

std::string PromptPayload(const std::string& prompt) {
  return nlohmann::json{{"prompt", prompt}}.dump();
}

// packages/code-sdk/src/errors.ts `errorForExit`: the status of a run that exited without
// exec.completed. Codes outside the documented contract are reported as an internal failure.
std::string StatusForExit(int exit_code) {
  switch (exit_code) {
    case kExitTimeout:
      return "timeout";
    case kExitLimit:
      return "limit_exceeded";
    default:
      return "failed";
  }
}

// The last non-empty stderr line, the reason the SDK reports for an exit (errors.ts lastLine).
std::string LastLine(const std::string& text) {
  std::string last;
  std::size_t start = 0;
  while (start < text.size()) {
    std::size_t end = text.find('\n', start);
    if (end == std::string::npos) end = text.size();
    const std::string line = shared::Trim(text.substr(start, end - start));
    if (!line.empty()) last = line;
    start = end + 1;
  }
  return last;
}

// Reason text for an exit without a result: the last stderr line, else the exit status.
std::string ExitReason(const ProcessResult& process) {
  const std::string line = LastLine(process.stderr_tail);
  if (!line.empty()) return line;
  if (process.exit_code >= 0) return "exit code " + std::to_string(process.exit_code);
  return "signal " + std::to_string(process.signal);
}

// Turn.final_response is the Run's output (packages/code-sdk/src/thread.ts finalResponseOf).
std::string FinalResponse(const nlohmann::json& output) {
  if (output.is_string()) return output.get<std::string>();
  if (output.is_null()) return "";
  return output.dump();
}

class ThreadRunGuard {
 public:
  explicit ThreadRunGuard(std::shared_ptr<std::atomic<bool>> busy) : busy_(std::move(busy)) {
    if (busy_->exchange(true, std::memory_order_acq_rel)) {
      throw Error(ErrorKind::kInvocation, "Thread already has a Turn in progress.");
    }
  }

  ~ThreadRunGuard() { busy_->store(false, std::memory_order_release); }

 private:
  std::shared_ptr<std::atomic<bool>> busy_;
};

void ThrowIfCancelled(const std::atomic<bool>* abort, const std::string& session_id) {
  if (abort != nullptr && abort->load()) {
    throw Error(ErrorKind::kAbort, "The MCode run was cancelled before it started.", -1, "",
                session_id);
  }
}

}  // namespace

Thread::Thread(ThreadConfig config)
    : config_(std::move(config)), session_id_(config_.session_id) {}

Turn Thread::Run(const std::string& prompt, const RunOptions& run,
                 const EventHandler& on_event) {
  return RunWithAbort(prompt, run, on_event, nullptr);
}

Turn Thread::RunWithAbort(const std::string& prompt, const RunOptions& run,
                          const EventHandler& on_event, const std::atomic<bool>* abort) {
  ThreadRunGuard busy_guard(busy_);
  ValidateThreadOptions(config_.options, !session_id_.empty());
  ValidateRunOptions(run);
  ThrowIfCancelled(abort, session_id_);
  // The CLI is resolved and version-checked here, on the first Run (see MCode).
  const std::string bin = config_.resolve_bin();
  ThrowIfCancelled(abort, session_id_);

  TempFile system_prompt(config_.options.system_prompt);
  TempFile append_prompt(config_.options.append_system_prompt);
  if (!config_.options.system_prompt.empty() && !system_prompt.valid()) {
    throw Error(ErrorKind::kInvocation, "cannot write the system prompt to a temporary file.");
  }
  if (!config_.options.append_system_prompt.empty() && !append_prompt.valid()) {
    throw Error(ErrorKind::kInvocation,
                "cannot write the appended system prompt to a temporary file.");
  }

  ExecArgsInput input;
  input.config_path = config_.config_path;
  input.thread = config_.options;
  input.session_id = session_id_;
  input.run = run;
  input.system_prompt_file = system_prompt.path();
  input.append_system_prompt_file = append_prompt.path();

  EnvironmentMap env_overrides;
  if (!config_.data_dir.empty()) env_overrides["MINIMAX_DATA_DIR"] = config_.data_dir;

  std::vector<ThreadItem> items;
  std::string last_message_id;
  std::map<std::string, ItemSnapshotState> snapshots;
  std::optional<ExecResult> result;
  std::string protocol_error;
  std::size_t stdout_line = 0;

  // The CLI enforces `timeoutMs` itself and reports it as exec.completed (status timeout). The
  // SDK only force-stops a CLI that outlives that by the backstop margin.
  const std::int64_t backstop_ms =
      run.timeout_ms > 0 ? run.timeout_ms + process_timings.backstop_extra_ms : 0;

  const ProcessResult process = ExecStream(
      bin, BuildExecArgs(input), PromptPayload(prompt), config_.options.cwd, config_.env,
      backstop_ms, [&](const std::string& line) {
        ++stdout_line;
        nlohmann::json event;
        bool blank = false;
        try {
          if (!ParseEventLine(line, event, blank)) return LineAction::kContinue;
          if (event.value("type", std::string()) == "exec.completed") {
            result = ParseExecResult(event.value("result", nlohmann::json()));
          }
        } catch (const Error& error) {
          protocol_error = std::string(error.what()) + " (stdout line " +
                           std::to_string(stdout_line) + ")";
          return LineAction::kStop;
        } catch (const std::exception& error) {
          protocol_error = std::string("mcode exec.completed is malformed: ") + error.what() +
                           " (stdout line " + std::to_string(stdout_line) + ")";
          return LineAction::kStop;
        }
        if (session_id_.empty()) session_id_ = event.value("sessionId", std::string());
        const std::string type = event.value("type", std::string());
        const bool emit_event =
            type.rfind("item.", 0) != 0 || MergeItemEvent(event, items, last_message_id, snapshots);
        if (emit_event && on_event) on_event(event);
        return result.has_value() ? LineAction::kCompleted : LineAction::kContinue;
      },
      abort, env_overrides);

  items_ = items;

  // Errors carry the Session of the Run's result, else the one the CLI reported.
  auto raise = [&](ErrorKind kind, const std::string& message, const std::string& status = "") {
    const std::string session =
        result && !result->session_id.empty() ? result->session_id : session_id_;
    Error error(kind, message, process.exit_code, process.stderr_tail, session);
    error.set_items(items);
    if (result) error.set_result(*result);
    if (!status.empty()) error.set_status(status);
    return error;
  };

  if (!protocol_error.empty()) {
    throw raise(ErrorKind::kProtocol, protocol_error);
  }

  // Order follows packages/code-sdk/src/exec-process.ts settle(): a terminal result wins over
  // the exit code, then the backstop, then cancellation, then the exit code itself.
  if (result) {
    if (result->status == "cancelled") {
      throw raise(ErrorKind::kAbort, "The MCode run was cancelled.");
    }
    if (result->status != "succeeded") {
      const std::string reason =
          result->has_error ? result->error_message : "status " + result->status;
      throw raise(ErrorKind::kRun, "The MCode run ended with " + result->status + ": " + reason,
                  result->status);
    }
    Turn turn;
    turn.status = "succeeded";
    turn.final_response = FinalResponse(result->output);
    turn.items = items;
    turn.usage = result->usage;
    turn.model = result->model;
    turn.session_id = result->session_id;
    turn.turn_id = result->turn_id;
    turn.duration_ms = result->duration_ms;
    turn.result = *result;
    return turn;
  }

  if (process.timed_out) {
    throw raise(ErrorKind::kRun,
                "The MCode run exceeded timeoutMs and was force-stopped by the SDK.", "timeout");
  }
  if (process.aborted && process.exit_code != kExitInvocation) {
    throw raise(ErrorKind::kAbort, "The MCode run was cancelled.");
  }
  switch (process.exit_code) {
    case kExitInvocation:
      throw raise(ErrorKind::kInvocation, "mcode rejected the invocation: " + ExitReason(process));
    case kExitCancelled:
      throw raise(ErrorKind::kAbort, "The MCode run was cancelled.");
    case kExitBrokenPipe:
      throw raise(ErrorKind::kProtocol,
                  "mcode reported a broken output pipe: " + ExitReason(process));
    case kExitSuccess:
      throw raise(ErrorKind::kProtocol, "mcode exited without emitting exec.completed.");
    default:
      throw raise(ErrorKind::kRun,
                  "The MCode run ended without a result: " + ExitReason(process),
                  StatusForExit(process.exit_code));
  }
}

}  // namespace mcode::sdk
