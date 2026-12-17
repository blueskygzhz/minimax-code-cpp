#include "tui/cli/exec_command.h"

#include <atomic>
#include <csignal>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>

#include "config/config.h"
#include "config/data_dir.h"
#include "local-runtime-v2/session_store.h"
#include "agent-modules/segment-compaction/coordinator.h"
#include "local-runtime-v2/turn_service.h"
#include "shared/jsonl.h"
#include "tui/headless/events.h"
#include "tui/headless/exit_policy.h"
#include "tui/headless/invocation.h"
#include "tui/headless/output.h"
#include "version.h"

namespace mcode::tui {
namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_cancel{false};

void HandleSignal(int) { g_cancel.store(true); }

// Ignores SIGPIPE while the exec command runs, so a closed stdout surfaces as a failed write
// (EPIPE) rather than killing the process. The previous disposition is restored on return.
class SigpipeIgnored {
 public:
  SigpipeIgnored() : previous_(std::signal(SIGPIPE, SIG_IGN)) {}
  ~SigpipeIgnored() {
    if (previous_ != SIG_ERR) std::signal(SIGPIPE, previous_);
  }
  SigpipeIgnored(const SigpipeIgnored&) = delete;
  SigpipeIgnored& operator=(const SigpipeIgnored&) = delete;

 private:
  void (*previous_)(int);
};

std::string ReadStdin(std::istream& in) {
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Writes and flushes one line; the stream stays failed once its pipe is closed.
void WriteLine(std::ostream& out, const nlohmann::json& value) {
  out << value.dump() << '\n';
  out.flush();
}

// A closed stdout cancels the Run: nothing is left to read its events.
void CancelIfOutputBroken(std::ostream& out) {
  if (!out) g_cancel.store(true);
}

bool WriteLastMessage(const fs::path& path, const std::string& answer, shared::Error& error) {
  std::error_code ec;
  if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
  std::string write_error;
  if (!shared::WriteFileAtomic(path, answer, write_error)) {
    error = shared::Error{shared::ErrorCategory::kInternal, "OUTPUT_LAST_MESSAGE", write_error,
                          false};
    return false;
  }
  return true;
}

}  // namespace

void PrintExecUsage(std::ostream& out) {
  out << "Usage: minimax-code-cpp exec [options] [prompt]\n"
         "\n"
         "Run one prompt without starting the TUI.\n"
         "\n"
         "Options:\n"
         "  --input -                      read the prompt from stdin\n"
         "  --input-format <text|json>     input format (default: text)\n"
         "  --cwd <path>                   workspace directory\n"
         "  --file <path>                  attach a text file (repeatable)\n"
         "  --model <provider/model>       override the model, e.g. minimax/MiniMax-M3.1-Flash\n"
         "  --effort <level>               reasoning effort: default, low, medium, high, xhigh, max\n"
         "  --mode <standard|lightweight>  context mode\n"
         "  --prompt-mode <tui|coding|work> prompt mode (default: tui)\n"
         "  --session <id>                 run in an existing Session\n"
         "  --continue                     continue the latest Session in --cwd\n"
         "  --ptc / --no-ptc               enable or disable PTC for this Run\n"
         "  --config <path>                explicit config.yaml\n"
         "  --permission <smart|full|off>  permission policy (default: smart)\n"
         "  --timeout <duration>           run timeout, e.g. 30s or 2m\n"
         "  --max-steps <count>            maximum assistant steps (default: 50)\n"
         "  --output-format <format>       text, json, or stream-json\n"
         "  --output-schema <schema>       JSON Schema file or inline object for the final answer\n"
         "  -o, --output-last-message <path>  write the final agent message to a file\n"
         "  --diagnostics-dir <path>       save execution diagnostics\n"
         "  --profile <name>               profile data directory ~/.minimax-<name>\n"
         "  --system-prompt <text>         replace the main Agent identity prompt\n"
         "  --system-prompt-file <path>    read the replacement prompt from a file\n"
         "  --append-system-prompt <text>  append text after the identity prompt\n"
         "  --append-system-prompt-file <path>  read the appended text from a file\n"
         "  --compact                      rebuild the Session's history as one segment now\n"
         "  --reset-context                start a fresh conversation in the Session\n"
         "  --check-idle                   ask the segment profile for its idle trace\n"
         "  --idle-timeout <duration>      how long --check-idle waits, e.g. 30s or 2m\n"
         "  -h, --help                     show this help\n";
}

int RunExecCommand(const std::vector<std::string>& args, std::istream& in, std::ostream& out,
                   std::ostream& err) {
  const SigpipeIgnored sigpipe_guard;
  g_cancel.store(false);
  RawExecOptions raw;
  shared::Error error;
  if (!ParseExecArgs(args, raw, error)) {
    if (error.code == "HELP") {
      PrintExecUsage(out);
      return kExitSuccess;
    }
    err << "mcode exec failed: " << error.message << "\n";
    return kExitInvocation;
  }

  std::string stdin_text;
  if (raw.input) stdin_text = ReadStdin(in);

  std::string data_dir_error;
  const fs::path data_dir = config::ResolveDataDir(raw.profile, data_dir_error);
  if (data_dir.empty()) {
    err << "mcode exec failed: " << data_dir_error << "\n";
    return kExitConfig;
  }

  config::Config runtime_config;
  std::optional<fs::path> explicit_config;
  if (raw.config) explicit_config = fs::path(*raw.config);
  if (!config::LoadConfig(data_dir, explicit_config, runtime_config, error.message)) {
    err << "mcode exec failed: " << error.message << "\n";
    return kExitConfig;
  }

  ResolvedInvocation invocation;
  if (!ResolveInvocation(raw, stdin_text, runtime_config.model, invocation, error)) {
    err << "mcode exec failed: " << error.message << "\n";
    return kExitInvocation;
  }

  const config::RuntimePaths paths = config::ResolveRuntimePaths(data_dir);
  app::SessionStore store(paths);
  app::TurnService service(runtime_config, store);

  app::TurnRequest request;
  request.prompt = invocation.prompt;
  request.session_id = invocation.session_id;
  request.continue_session = invocation.continue_session;
  request.model = invocation.model;
  request.effort = invocation.effort;
  request.permission = invocation.permission;
  request.context_mode = invocation.context_mode;
  request.prompt_mode = invocation.prompt_mode;
  request.ptc_enabled = invocation.ptc_enabled;
  request.timeout_ms = invocation.timeout_ms;
  request.max_steps = invocation.max_steps;
  request.system_prompt = invocation.system_prompt;
  request.append_system_prompt = invocation.append_system_prompt;
  request.workspace = invocation.workspace;
  request.command = invocation.command;
  request.idle_timeout_ms = invocation.idle_timeout_ms;
  // The Session commands are the segment profile's (spec 12, context reset spec 4); its own lines
  // are what a compact or reset acts on.
  if (invocation.command != app::SessionCommand::kPrompt) request.segment_profile = true;

  std::signal(SIGINT, HandleSignal);
  std::signal(SIGTERM, HandleSignal);

  std::optional<fs::path> diagnostics = invocation.diagnostics_dir;
  if (diagnostics) {
    std::error_code ec;
    fs::create_directories(*diagnostics, ec);
  }
  auto record = [&](const nlohmann::json& value) {
    if (!diagnostics) return;
    std::string write_error;
    shared::AppendJsonLine(*diagnostics / "exec.events.jsonl", value, write_error);
  };

  // `stream-json` events are written as they happen: the Run reports its ids
  // once the Session exists, which is before the first model call.
  std::unique_ptr<ExecEventProjector> projector;
  bool started = false;
  std::string streamed_text;
  int tool_index = 0;
  auto emit = [&](const nlohmann::json& value) {
    WriteLine(out, value);
    CancelIfOutputBroken(out);
    record(value);
  };
  auto ensure_started = [&](const protocol::RunIds& ids, bool resumed) {
    if (started || invocation.format != OutputFormat::kStreamJson) return;
    projector = std::make_unique<ExecEventProjector>(ids, resumed);
    for (const nlohmann::json& event : projector->EnsureStarted()) emit(event);
    started = true;
  };

  agent_core::TurnEvents events;
  events.on_text_delta = [&](const std::string& delta) {
    streamed_text += delta;
    if (invocation.format == OutputFormat::kText) {
      out.write(delta.data(), static_cast<std::streamsize>(delta.size()));
      out.flush();
      CancelIfOutputBroken(out);
    } else if (started) {
      emit(projector->ItemDelta("assistant-current:message", "agent_message", delta, false));
    }
  };
  events.on_thinking_delta = [&](const std::string& delta) {
    if (started) {
      emit(projector->ItemDelta("assistant-current:reasoning", "reasoning", delta, true));
    }
  };
  events.on_tool_start = [&](const agent_runtime::ToolCallBlock& call) {
    if (invocation.format == OutputFormat::kText) {
      err << "[tool] " << call.name << " " << call.arguments.dump() << "\n";
      err.flush();
    } else if (started) {
      emit(projector->ToolCallStarted("tool-" + std::to_string(tool_index++), call.name,
                                      call.arguments));
    }
  };
  events.on_tool_end = [&](const agent_runtime::ToolResultMessage& result) {
    if (invocation.format == OutputFormat::kText) {
      std::string first_line = result.text.substr(0, result.text.find('\n'));
      if (first_line.size() > 160) first_line = first_line.substr(0, 160) + "...";
      err << "[tool] " << result.tool_name << (result.is_error ? " error: " : " ok: ")
          << first_line << "\n";
      err.flush();
    } else if (started) {
      const int index = tool_index > 0 ? tool_index - 1 : 0;
      emit(projector->ToolCallCompleted("tool-" + std::to_string(index), result.tool_name,
                                        result.text, result.is_error));
    }
  };
  events.on_retry = [&](int attempt, std::int64_t delay_ms, const std::string& reason) {
    if (invocation.format == OutputFormat::kText) {
      err << "[retry] attempt " << attempt << " in " << delay_ms << "ms: " << reason << "\n";
      err.flush();
    }
  };

  request.on_started = [&](const protocol::RunIds& ids, bool resumed) {
    ensure_started(ids, resumed);
  };
  // The segment profile's own events (bunny.compaction, bunny.emergency, bunny.idle, and the
  // bunny_emergency_rebuild_total metric) go to the diagnostics record, like every exec event.
  request.on_segment_trace = [&](const agent_modules::segment_compaction::SegmentTraceEvent& e) {
    record(nlohmann::json{{"type", "segment_trace"},
                          {"event", e.event},
                          {"session_id", e.session_id},
                          {"turn_id", e.turn_id},
                          {"trigger", e.trigger},
                          {"outcome", e.outcome},
                          {"reason", e.reason},
                          {"background", e.background},
                          {"action", e.action},
                          {"category", e.category},
                          {"level", e.level},
                          {"result", e.result},
                          {"failure_reason", e.failure_reason},
                          {"affinity_rotated", e.affinity_rotated},
                          {"duration_ms", e.duration_ms.value_or(0)}});
  };
  request.on_segment_metric = [&](const agent_modules::segment_compaction::SegmentMetricEvent& e) {
    record(nlohmann::json{{"type", "segment_metric"},
                          {"name", e.name},
                          {"session_id", e.session_id},
                          {"turn_id", e.turn_id},
                          {"category", e.category},
                          {"action", e.action},
                          {"level", e.level},
                          {"result", e.result}});
  };
  request.on_segment_idle = [&](const agent_modules::segment_compaction::SegmentIdleEvent& e) {
    const nlohmann::json event{{"type", "segment_idle"},
                               {"session_id", e.session_id},
                               {"phase", e.phase},
                               {"idle_ms", e.idle_ms},
                               {"continued", e.continued}};
    record(event);
    // The idle trace is the one output a `--check-idle` Run has; text hosts read it on stderr so
    // stdout stays the answer's channel.
    if (invocation.format == OutputFormat::kText) {
      err << "idle: " << e.phase << " after " << e.idle_ms << "ms\n";
      err.flush();
    } else {
      emit(event);
    }
  };

  const bool runs_turn = invocation.command == app::SessionCommand::kPrompt ||
                         (invocation.command == app::SessionCommand::kCheckIdle &&
                          !invocation.prompt.empty());
  app::RunOutcome run =
      runs_turn ? service.Run(request, events, &g_cancel)
                : service.RunSessionCommand(request, events, &g_cancel);
  if (invocation.command == app::SessionCommand::kCheckIdle && runs_turn &&
      run.status == protocol::ExecStatus::kSucceeded) {
    // The Turn ran and ended: the profile's idle trace can now be asked for.
    app::TurnRequest idle = request;
    idle.prompt.clear();
    idle.session_id = run.ids.session_id;
    service.RunSessionCommand(idle, events, &g_cancel);
  }

  ExecResult result = MakeExecResult(run);
  if (invocation.output_schema && result.status == protocol::ExecStatus::kSucceeded) {
    const std::string answer = result.output.is_string() ? result.output.get<std::string>()
                                                         : result.output.dump();
    nlohmann::json value = nlohmann::json::parse(answer, nullptr, false);
    std::string validation_error;
    if (value.is_discarded()) {
      validation_error = "Structured output was not valid JSON.";
    } else if (!ValidateAgainstSchema(value, *invocation.output_schema, "$",
                                      validation_error)) {
      validation_error = "Structured output did not match --output-schema: " + validation_error;
    }
    if (!validation_error.empty()) {
      result.status = protocol::ExecStatus::kFailed;
      result.error = shared::Error{shared::ErrorCategory::kRuntime, "STRUCTURED_OUTPUT_INVALID",
                                   validation_error, true};
      result.output = nullptr;
    } else {
      result.output = value;
    }
  }

  if (result.status == protocol::ExecStatus::kSucceeded && invocation.output_last_message) {
    shared::Error write_error;
    const std::string answer = result.output.is_string() ? result.output.get<std::string>()
                                                         : result.output.dump();
    if (!WriteLastMessage(*invocation.output_last_message, answer, write_error)) {
      result.status = protocol::ExecStatus::kFailed;
      result.error = write_error;
    }
  }

  const nlohmann::json result_json = ExecResultToJson(result);
  record(result_json);

  switch (invocation.format) {
    case OutputFormat::kText:
      if (result.status == protocol::ExecStatus::kSucceeded) {
        if (streamed_text.empty()) out << RenderTextAnswer(result);
        out << '\n';
      } else if (!result.error.message.empty()) {
        err << "error: " << result.error.message << "\n";
      }
      break;
    case OutputFormat::kJson:
      WriteLine(out, result_json);
      break;
    case OutputFormat::kStreamJson: {
      // A Run that failed before its Session existed still owes the client
      // start events before the terminal ones.
      if (!started) ensure_started(run.ids, run.resumed);
      if (!streamed_text.empty()) {
        emit(projector->ItemCompleted("assistant-current:message", "agent_message",
                                      streamed_text));
      }
      for (const nlohmann::json& event : projector->Complete(result_json)) emit(event);
      break;
    }
  }
  out.flush();
  err.flush();
  // stdout was closed while the result was written: the reader is gone, so the exit code is
  // the broken-pipe code whatever the Run's status (packages/tui/src/headless/output.ts EPIPE).
  if (!out) return kExitBrokenPipe;

  return ExitCodeForStatus(result.status, result.error);
}

}  // namespace mcode::tui
