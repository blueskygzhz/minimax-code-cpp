#include "agent-modules/subagent/task_tool.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <thread>

#include "config/config.h"
#include "shared/strings.h"

namespace mcode::agent_modules::subagent {
namespace {

constexpr std::int64_t kMaxTaskOutputWaitMs = 30000;

std::string ToLower(std::string value) {
  for (char& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return value;
}

std::string EscapeAttribute(const std::string& value) {
  std::string escaped;
  escaped.reserve(value.size());
  for (const char c : value) {
    switch (c) {
      case '&':
        escaped += "&amp;";
        break;
      case '<':
        escaped += "&lt;";
        break;
      case '>':
        escaped += "&gt;";
        break;
      case '"':
        escaped += "&quot;";
        break;
      case '\'':
        escaped += "&#39;";
        break;
      default:
        escaped.push_back(c);
    }
  }
  return escaped;
}

std::string Attribute(const char* name, const std::string& value) {
  if (value.empty()) return "";
  return std::string(" ") + name + "=\"" + EscapeAttribute(value) + "\"";
}

std::string RequireString(const nlohmann::json& value) {
  return value.is_string() ? value.get<std::string>() : std::string();
}

// The BackgroundTask status vocabulary the task tools report.
std::string BackgroundStatus(AgentStatus status) {
  switch (status) {
    case AgentStatus::kQueued:
      return "queued";
    case AgentStatus::kRunning:
    case AgentStatus::kWaiting:
      return "running";
    case AgentStatus::kCompleted:
      return "succeeded";
    case AgentStatus::kStopped:
      return "canceled";
    case AgentStatus::kFailed:
      return "failed";
    case AgentStatus::kUnknown:
      break;
  }
  return "lost";
}

bool IsActiveBackgroundStatus(const std::string& status) {
  return status == "queued" || status == "running" || status == "stopping";
}

// The `LocalTaskRunResult` status: succeeded | failed | aborted.
std::string RunStatusOf(AgentStatus status) {
  switch (status) {
    case AgentStatus::kCompleted:
      return "succeeded";
    case AgentStatus::kStopped:
      return "aborted";
    case AgentStatus::kQueued:
    case AgentStatus::kRunning:
    case AgentStatus::kWaiting:
    case AgentStatus::kFailed:
    case AgentStatus::kUnknown:
      break;
  }
  return "failed";
}

// `formatLocalTaskParentReport` of packages/agent-tools/src/desktop/
// task-verification.ts. This host observes no verification verdict, so the
// verdict lines keep the reference's "missing" wording.
std::string ParentReport(const std::string& status, const std::string& requested_agent_name,
                         const std::string& final_text, const std::string& error_message) {
  return "run_status: " + status + "\n" + "requested_agent_name: " + requested_agent_name + "\n" +
         "resolved_agent_name: " +
         (requested_agent_name.empty() ? "missing" : requested_agent_name) + "\n" +
         "model_verdict: missing\n" + "file_change: missing\n" +
         "file_change_limitations: " + FileChangeObservationNotice() + "\n" +
         "changed_files: none\n" + "observation_notes: none\n" + "final_text:\n" + final_text +
         "\n" + "error_message: " + error_message;
}

// resolveTaskTarget + requireExactAgentKey of packages/local-runtime-v2: the
// canonical roles are built in, the primary aliases name the calling Agent, and
// this repository ships no Agent registry, so every other stable name has no
// record and resolves as AGENT_NOT_FOUND.
struct AgentTarget {
  std::string name;
  std::string error_code;
  std::string error_message;
};

AgentTarget ResolveAgentTarget(const std::string& requested) {
  std::string name = shared::Trim(requested);
  if (ToLower(name).rfind("agent:", 0) == 0) {
    name = shared::Trim(name.substr(6));
    if (name.empty()) return {"", "AGENT_NAME_REQUIRED", "Agent name is required."};
  }
  if (name.empty()) return {"", "AGENT_NAME_REQUIRED", "Agent name is required."};
  const std::string canonical = ToLower(name);
  if (canonical == "explore" || canonical == "worker" || canonical == "verifier") {
    return {canonical, "", ""};
  }
  // The primary Agent is dispatchable; the child keeps the Session's own name.
  if (canonical == "main" || canonical == "mavis") return {name, "", ""};
  return {"", "AGENT_NOT_FOUND", "Agent not found: " + name};
}

// A `<task_error>` envelope. The start-failure form carries the message inline;
// a settled child carries the parent report on its own lines.
std::string TaskError(const std::string& task_id, const std::string& session_id,
                      const std::string& code, const std::string& message, bool report_form) {
  const std::string open = "<task_error" + Attribute("task_id", task_id) +
                           Attribute("session_id", session_id) + Attribute("code", code) + ">";
  return report_form ? open + "\n" + message + "\n</task_error>" : open + message + "</task_error>";
}

nlohmann::json TaskSchema() {
  return nlohmann::json{
      {"type", "object"},
      {"properties",
       nlohmann::json{
           {"description",
            nlohmann::json{
                {"type", "string"},
                {"minLength", 1},
                {"description",
                 "Short child Session title shown to the user, separate from the execution "
                 "prompt. Write it in the user's language, matching your replies; keep "
                 "identifiers verbatim."}}},
           {"prompt",
            nlohmann::json{
                {"type", "string"},
                {"description",
                 "Self-contained first user message: objective and why, relevant facts and "
                 "ruled-out paths, scope and file ownership, constraints and out-of-scope "
                 "actions, deliverable, acceptance criteria, and desired response format and "
                 "length."}}},
           {"agent_name",
            nlohmann::json{
                {"type", "string"},
                {"description",
                 "Built-in name or stable custom `requestRef`. Use `agent:<stable-name>` for a "
                 "custom Agent whose name collides with a reserved role or primary alias; "
                 "ordinary custom names use their raw stable name. Use the native `mavis` tool "
                 "with command \"agent list\" for discovery only when needed and available."}}},
           {"model",
            nlohmann::json{
                {"type", "string"},
                {"minLength", 1},
                {"description",
                 "Set only when the user explicitly specifies a model; otherwise omit to use "
                 "the target Agent or inherited model. Do not choose or guess a model or send "
                 "an empty string. Use an exact source-qualified model key "
                 "(<provider>/<model>). Naming the parent Session model keeps its effort; "
                 "naming any other model resets inherited effort and also needs effort when "
                 "that model offers effort levels. An unusable model fails the task; ask the "
                 "user instead of trying another model."}}},
           {"effort",
            nlohmann::json{
                {"type", "string"},
                {"minLength", 1},
                {"description",
                 "Set when the user explicitly specifies an effort level. Also required with a "
                 "model other than the parent Session model when that model offers effort "
                 "levels; if the user did not say which one, ask the user instead of guessing. "
                 "Otherwise omit to keep the inherited effort. Do not infer effort from task "
                 "complexity, or send an empty string. The value must be supported by the "
                 "resolved model (MiniMax M3: on/off); do not assume high is supported. May be "
                 "supplied alone to override inherited effort. A missing required or "
                 "unsupported effort fails the task; ask the user for the exact model and "
                 "effort instead of retrying with a guess."}}},
           {"run_in_background",
            nlohmann::json{
                {"type", "boolean"},
                {"description",
                 "Optional; defaults to background execution when native task_output is "
                 "available. Omit it when starting several children in parallel. Set false "
                 "only to wait for a single child's final result. True requires native "
                 "task_output and returns a task_id."}}},
       }},
      {"required", nlohmann::json::array({"description", "prompt", "agent_name"})},
      {"additionalProperties", false},
  };
}

nlohmann::json AppendSchema() {
  return nlohmann::json{
      {"type", "object"},
      {"properties",
       nlohmann::json{
           {"task_id", nlohmann::json{{"type", "string"},
                                      {"description", "The local task id to continue, as returned "
                                                      "by task, task_append or task_query."}}},
           {"content",
            nlohmann::json{
                {"type", "string"},
                {"description",
                 "Self-contained follow-up briefing for the child Agent. It keeps its own "
                 "context from the task so far, but not yours."}}},
       }},
      {"required", nlohmann::json::array({"task_id", "content"})},
      {"additionalProperties", false},
  };
}

nlohmann::json QuerySchema() {
  return nlohmann::json{
      {"type", "object"},
      {"properties",
       nlohmann::json{
           {"task_id",
            nlohmann::json{
                {"type", "string"},
                {"description", "A specific local background task id to fetch."}}},
           {"status",
            nlohmann::json{
                {"description", "Optional status filter when listing local background tasks."},
                {"enum", nlohmann::json::array({"queued", "running", "stopping", "succeeded",
                                                "failed", "canceled", "lost"})}}},
       }},
      {"additionalProperties", false},
  };
}

nlohmann::json OutputSchema() {
  return nlohmann::json{
      {"type", "object"},
      {"properties",
       nlohmann::json{
           {"task_id",
            nlohmann::json{{"type", "string"},
                           {"description", "The local background task id to read output from."}}},
           {"offset",
            nlohmann::json{
                {"type", "integer"},
                {"minimum", 0},
                {"description",
                 "Byte offset in this task's output stream, not a task-list page number. Pass "
                 "the previous next_offset to read only subsequent output. If consistently "
                 "omitted, this session resumes from its last successful read that also omitted "
                 "offset, starting at 0 on the first read. Explicit offset reads do not advance "
                 "that automatic cursor. offset=0 intentionally replays existing output and may "
                 "return immediately even with wait_ms=30000."}}},
           {"wait_ms",
            nlohmann::json{
                {"type", "integer"},
                {"minimum", 0},
                {"description",
                 "Maximum milliseconds to wait for output after the selected offset or for task "
                 "completion. Optional non-negative integer; defaults to 0 (return immediately). "
                 "Values above 30000 are accepted and capped at 30000 ms (30 seconds). Existing "
                 "output or a terminal task status returns immediately."}}},
       }},
      {"additionalProperties", false},
  };
}

nlohmann::json StopSchema() {
  return nlohmann::json{
      {"type", "object"},
      {"properties",
       nlohmann::json{
           {"task_id",
            nlohmann::json{{"type", "string"},
                           {"description", "The local background task id to stop."}}},
           {"reason", nlohmann::json{{"type", "string"},
                                     {"description", "Optional human-readable stop reason."}}},
       }},
      {"required", nlohmann::json::array({"task_id"})},
      {"additionalProperties", false},
  };
}

std::string RenderTask(const TaskHandle& task) {
  const std::string description = task.description.empty() ? "" : " " + task.description;
  return "- " + task.task_id + " [subagent/" + BackgroundStatus(task.status) + "]" + description +
         " (session_id=" + task.session_id + ")";
}

}  // namespace

const char* FileChangeObservationNotice() {
  return "best-effort observation only; not a filesystem sandbox or security boundary; "
         "no_observed_change does not prove that no write occurred";
}

namespace {

class TaskToolImpl : public agent_core::Tool {
 public:
  TaskToolImpl(DelegationRuntime* runtime, std::string parent_session_id,
               const std::atomic<bool>* cancel)
      : runtime_(runtime), parent_session_id_(std::move(parent_session_id)), cancel_(cancel) {}

  const agent_core::ToolDefinition& Definition() const override {
    static const agent_core::ToolDefinition definition = [] {
      agent_core::ToolDefinition value;
      value.name = "task";
      value.description = TaskToolDescription();
      value.schema = TaskSchema();
      value.execution_mode = agent_core::ToolExecutionMode::kSequential;
      return value;
    }();
    return definition;
  }

  agent_core::ToolResult Execute(const nlohmann::json& arguments) override {
    const nlohmann::json& input = arguments.is_object() ? arguments : nlohmann::json::object();
    const std::string description = RequireString(input.value("description", nlohmann::json()));
    const std::string prompt = RequireString(input.value("prompt", nlohmann::json()));
    const std::string requested_agent = RequireString(input.value("agent_name", nlohmann::json()));

    agent_core::ToolResult result;
    result.tool_name = "task";

    // `run_in_background: true` needs background output this host cannot consume.
    if (input.value("run_in_background", false)) {
      result.text =
          "<task_error>Background task execution requires native task_output. This Turn is "
          "missing task_output, so asynchronous task execution cannot be started. Set "
          "run_in_background=false to run the task in the foreground.</task_error>";
      result.is_error = true;
      return result;
    }
    const AgentTarget target = ResolveAgentTarget(requested_agent);
    if (!target.error_code.empty()) {
      result.text = TaskError("", "", target.error_code, target.error_message, false);
      result.is_error = true;
      return result;
    }
    if (description.empty()) {
      result.text = TaskError("", "", "", "description is required.", false);
      result.is_error = true;
      return result;
    }
    if (prompt.empty()) {
      result.text = TaskError("", "", "", "prompt is required.", false);
      result.is_error = true;
      return result;
    }
    // An explicit model must be an exact "<provider>/<model>" key; the child is not created
    // for an unusable one (the reference fails the task instead of guessing).
    const std::string requested_model =
        shared::Trim(RequireString(input.value("model", nlohmann::json())));
    if (!requested_model.empty() && !config::IsSourceQualifiedModel(requested_model)) {
      result.text = TaskError("", "", "INVALID_MODEL",
                              "model must be an exact <provider>/<model> key: " + requested_model,
                              false);
      result.is_error = true;
      return result;
    }

    std::string error;
    std::string error_code;
    const std::string session_id = runtime_->Spawn(parent_session_id_, description, prompt,
                                                   target.name, error, &error_code, requested_model);
    if (session_id.empty()) {
      result.text = TaskError("", "", error_code, error, false);
      result.is_error = true;
      return result;
    }
    const std::string task_id = runtime_->TaskIdOf(session_id);

    // The parent waits for the child's own Turn; its cancellation stops the child
    // with it, so an interrupted parent cannot leave a child running behind it.
    for (;;) {
      if (runtime_->WaitFor(session_id, 50)) break;
      if (cancel_ != nullptr && cancel_->load()) {
        runtime_->Stop(parent_session_id_, session_id);
        break;
      }
    }

    const AgentStatus status = runtime_->Status(session_id);
    const std::optional<Member> member = runtime_->Find(session_id);
    const std::string child_error = member ? member->error_message : std::string();
    const std::string report =
        ParentReport(RunStatusOf(status), target.name, runtime_->FinalText(session_id), child_error);
    if (status == AgentStatus::kCompleted) {
      result.text = "<task_result" + Attribute("task_id", task_id) +
                    Attribute("session_id", session_id) + ">\n" + report + "\n</task_result>";
      return result;
    }
    result.text = TaskError(task_id, session_id, "", report, true);
    result.is_error = true;
    return result;
  }

 private:
  DelegationRuntime* runtime_;
  std::string parent_session_id_;
  const std::atomic<bool>* cancel_;
};

class AppendToolImpl : public agent_core::Tool {
 public:
  AppendToolImpl(DelegationRuntime* runtime, std::string parent_session_id)
      : runtime_(runtime), parent_session_id_(std::move(parent_session_id)) {}

  const agent_core::ToolDefinition& Definition() const override {
    static const agent_core::ToolDefinition definition = [] {
      agent_core::ToolDefinition value;
      value.name = "task_append";
      value.description = TaskAppendToolDescription();
      value.schema = AppendSchema();
      value.execution_mode = agent_core::ToolExecutionMode::kSequential;
      return value;
    }();
    return definition;
  }

  agent_core::ToolResult Execute(const nlohmann::json& arguments) override {
    const nlohmann::json& input = arguments.is_object() ? arguments : nlohmann::json::object();
    const std::string task_id = RequireString(input.value("task_id", nlohmann::json()));
    const std::string content = RequireString(input.value("content", nlohmann::json()));
    agent_core::ToolResult result;
    result.tool_name = "task_append";
    const std::optional<TaskHandle> task = runtime_->TaskById(task_id);
    if (!task) {
      result.text = "<task_error>Local background task not found: " + task_id + "</task_error>";
      result.is_error = true;
      return result;
    }
    std::string mode;
    std::string continued_task_id;
    std::string error;
    if (!runtime_->Append(task->session_id, content, mode, continued_task_id, error)) {
      result.text = "<task_error>" + EscapeAttribute(error) + "</task_error>";
      result.is_error = true;
      return result;
    }
    result.text = "<task_append mode=\"" + mode + "\"" +
                  Attribute("task_id", continued_task_id) + " />";
    return result;
  }

 private:
  DelegationRuntime* runtime_;
  std::string parent_session_id_;
};

class QueryToolImpl : public agent_core::Tool {
 public:
  QueryToolImpl(DelegationRuntime* runtime, std::string parent_session_id)
      : runtime_(runtime), parent_session_id_(std::move(parent_session_id)) {}

  const agent_core::ToolDefinition& Definition() const override {
    static const agent_core::ToolDefinition definition = [] {
      agent_core::ToolDefinition value;
      value.name = "task_query";
      value.description = TaskQueryToolDescription();
      value.schema = QuerySchema();
      value.execution_mode = agent_core::ToolExecutionMode::kParallel;
      return value;
    }();
    return definition;
  }

  agent_core::ToolResult Execute(const nlohmann::json& arguments) override {
    const nlohmann::json& input = arguments.is_object() ? arguments : nlohmann::json::object();
    const std::string task_id = RequireString(input.value("task_id", nlohmann::json()));
    const std::string status_filter = RequireString(input.value("status", nlohmann::json()));
    agent_core::ToolResult result;
    result.tool_name = "task_query";
    if (!task_id.empty()) {
      const std::optional<TaskHandle> task = runtime_->TaskById(task_id);
      if (!task) {
        result.text = "<task_error>Local background task not found: " + task_id + "</task_error>";
        result.is_error = true;
        return result;
      }
      result.text = RenderTask(*task);
      return result;
    }
    std::string text;
    std::size_t listed = 0;
    for (const TaskHandle& task : runtime_->TasksOf(parent_session_id_)) {
      if (!status_filter.empty() && BackgroundStatus(task.status) != status_filter) continue;
      if (listed++ > 0) text += "\n";
      text += RenderTask(task);
    }
    result.text = listed == 0 ? "No local background tasks in this session." : text;
    return result;
  }

 private:
  DelegationRuntime* runtime_;
  std::string parent_session_id_;
};

class OutputToolImpl : public agent_core::Tool {
 public:
  OutputToolImpl(DelegationRuntime* runtime, std::string parent_session_id)
      : runtime_(runtime), parent_session_id_(std::move(parent_session_id)) {}

  const agent_core::ToolDefinition& Definition() const override {
    static const agent_core::ToolDefinition definition = [] {
      agent_core::ToolDefinition value;
      value.name = "task_output";
      value.description = TaskOutputToolDescription();
      value.schema = OutputSchema();
      value.execution_mode = agent_core::ToolExecutionMode::kParallel;
      return value;
    }();
    return definition;
  }

  agent_core::ToolResult Execute(const nlohmann::json& arguments) override {
    const nlohmann::json& input = arguments.is_object() ? arguments : nlohmann::json::object();
    const std::string task_id = RequireString(input.value("task_id", nlohmann::json()));
    const bool explicit_offset = input.contains("offset") && input["offset"].is_number_integer();
    const std::size_t offset =
        explicit_offset ? static_cast<std::size_t>(std::max(0, input["offset"].get<int>()))
                        : cursor_[task_id];
    const std::int64_t requested_wait =
        input.contains("wait_ms") && input["wait_ms"].is_number_integer()
            ? std::max(0, input["wait_ms"].get<int>())
            : 0;
    const std::int64_t wait_ms = std::min(requested_wait, kMaxTaskOutputWaitMs);
    const bool clamped = requested_wait > kMaxTaskOutputWaitMs;

    agent_core::ToolResult result;
    result.tool_name = "task_output";
    const std::optional<TaskHandle> task = runtime_->TaskById(task_id);
    if (!task) {
      result.text = "<task_error>Local background task not found: " + task_id + "</task_error>";
      result.is_error = true;
      return result;
    }

    // wait_ms waits for new output or for the child's Turn to settle.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    std::string content;
    std::size_t next_offset = offset;
    bool done = false;
    bool timed_out = false;
    std::string error;
    for (;;) {
      if (!runtime_->ReadOutput(task_id, offset, 0, content, next_offset, done, error)) break;
      const bool active =
          IsActiveBackgroundStatus(BackgroundStatus(runtime_->Status(task->session_id)));
      if (!content.empty() || done || !active) break;
      if (std::chrono::steady_clock::now() >= deadline) {
        timed_out = true;
        break;
      }
      runtime_->WaitFor(task->session_id, 50);
    }
    const std::string status = BackgroundStatus(runtime_->Status(task->session_id));
    if (!explicit_offset) cursor_[task_id] = next_offset;

    std::string text = "<task_output status=\"" + status + "\">\n";
    text += "<task_output_cursor next_offset=\"" + std::to_string(next_offset) + "\" />\n";
    if (clamped && timed_out) {
      text +=
          "<task_output_hint>Your requested wait_ms exceeded 30000 ms and was capped at 30000 ms "
          "(30 seconds). This output read reached its wait limit; the background task was not "
          "stopped. Use wait_ms=30000 or less for future reads.</task_output_hint>\n";
    }
    text += content.empty() ? "(no output yet)" : content;
    text += "\n</task_output>";
    result.text = text;
    return result;
  }

 private:
  DelegationRuntime* runtime_;
  std::string parent_session_id_;
  // The automatic read cursor of this Turn, keyed by task id.
  std::map<std::string, std::size_t> cursor_;
};

class StopToolImpl : public agent_core::Tool {
 public:
  StopToolImpl(DelegationRuntime* runtime, std::string parent_session_id)
      : runtime_(runtime), parent_session_id_(std::move(parent_session_id)) {}

  const agent_core::ToolDefinition& Definition() const override {
    static const agent_core::ToolDefinition definition = [] {
      agent_core::ToolDefinition value;
      value.name = "task_stop";
      value.description = TaskStopToolDescription();
      value.schema = StopSchema();
      value.execution_mode = agent_core::ToolExecutionMode::kSequential;
      return value;
    }();
    return definition;
  }

  agent_core::ToolResult Execute(const nlohmann::json& arguments) override {
    const nlohmann::json& input = arguments.is_object() ? arguments : nlohmann::json::object();
    const std::string task_id = RequireString(input.value("task_id", nlohmann::json()));
    agent_core::ToolResult result;
    result.tool_name = "task_stop";
    const std::optional<TaskHandle> task = runtime_->TaskById(task_id);
    if (!task) {
      result.text = "<task_error>Local background task not found: " + task_id + "</task_error>";
      result.is_error = true;
      return result;
    }
    runtime_->Stop(parent_session_id_, task->session_id);
    const std::string status = BackgroundStatus(runtime_->Status(task->session_id));
    result.text =
        "<task_stop status=\"" + status + "\">\nTask " + task_id + " is " + status + ".\n</task_stop>";
    return result;
  }

 private:
  DelegationRuntime* runtime_;
  std::string parent_session_id_;
};

}  // namespace

std::unique_ptr<agent_core::Tool> MakeTaskTool(DelegationRuntime* runtime,
                                               const std::string& parent_session_id,
                                               const std::atomic<bool>* cancel) {
  return std::unique_ptr<agent_core::Tool>(new TaskToolImpl(runtime, parent_session_id, cancel));
}

std::vector<std::unique_ptr<agent_core::Tool>> MakeTaskControlTools(
    DelegationRuntime* runtime, const std::string& parent_session_id,
    const std::atomic<bool>* cancel) {
  (void)cancel;
  std::vector<std::unique_ptr<agent_core::Tool>> tools;
  tools.push_back(std::unique_ptr<agent_core::Tool>(new QueryToolImpl(runtime, parent_session_id)));
  tools.push_back(std::unique_ptr<agent_core::Tool>(new OutputToolImpl(runtime, parent_session_id)));
  tools.push_back(std::unique_ptr<agent_core::Tool>(new StopToolImpl(runtime, parent_session_id)));
  tools.push_back(
      std::unique_ptr<agent_core::Tool>(new AppendToolImpl(runtime, parent_session_id)));
  return tools;
}

}  // namespace mcode::agent_modules::subagent
