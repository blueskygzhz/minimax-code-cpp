#include "local-runtime-v2/turn_service.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <set>
#include <thread>

#include "agent-core/system_prompt.h"
#include "agent-extension/output_limit_recovery.h"
#include "agent-extension/context_manager.h"
#include "agent-extension/permission.h"
#include "agent-extension/request_media.h"
#include "agent-extension/runaway_guard.h"
#include "agent-extension/session_report.h"
#include "agent-extension/skills.h"
#include "agent-extension/miniapp.h"
#include "agent-extension/plan_mode.h"
#include "agent-extension/source_reference.h"
#include "agent-extension/system_reminder.h"
#include "agent-extension/terminal_response_recovery.h"
#include "agent-extension/tool_output_budget.h"
#include "agent-modules/skills/registry.h"
#include "shared/jsonl.h"
#include "agent-tools/builtin_tools.h"
#include "agent-tools/ptc_script.h"
#include "agent-tools/ptc_tool.h"
#include "agent-tools/tool_search.h"
#include "agent-modules/context-manager/compaction.h"
#include "agent-modules/segment-compaction/coordinator.h"
#include "agent-modules/context-manager/manager.h"
#include "local-runtime-v2/history_search.h"
#include "agent-modules/context-manager/provider_budget.h"
#include "agent-modules/context-manager/summarizer.h"
#include "agent-modules/acp-tool/acp_tool.h"
#include "agent-modules/bunny/assignment_queue.h"
#include "agent-modules/bunny/assignment_tool.h"
#include "agent-modules/mcp/client.h"
#include "agent-modules/mcp/tool.h"
#include "agent-modules/mcp/tool_name.h"
#include "agent-modules/plugin-hooks/coordinator.h"
#include "agent-modules/subagent/task_tool.h"
#include "agent-modules/system-reminder/providers.h"
#include "agent-modules/system-reminder/registry.h"
#include "agent-modules/session-report/llm_call_report_store.h"
#include "agent-modules/system-reminder/service.h"
#include "agent-tools/permission.h"
#include "shared/uuid.h"

namespace mcode::app {
namespace ar = mcode::agent_runtime;
namespace ac = mcode::agent_core;
namespace plugin_hooks = mcode::agent_modules::plugin_hooks;
namespace context_manager = mcode::agent_modules::context_manager;
namespace mcp = mcode::agent_modules::mcp;
namespace session_report = mcode::agent_modules::session_report;
namespace agent_extension = mcode::agent_extension;
namespace system_reminder = mcode::agent_modules::system_reminder;

namespace {

constexpr char kLightweightSystemPrompt[] =
    "You are MiniMax Code in lightweight mode, optimized for conversation and general knowledge "
    "questions.\n"
    "Answer directly and concisely. Follow explicit user language and formatting requests.\n\n"
    "This mode exposes no tools and omits the full coding prompt, workspace and project instructions, "
    "Skills catalog, memory blocks, MCP schemas, and full environment block from provider context.\n"
    "Do not claim to inspect or change local files. If a request needs coding or tools, explain that "
    "the user must start a new standard session with `mcode --mode standard` or `mcode exec --mode "
    "standard`; standard is also the default when `--mode` is omitted.";

bool IsLightweightRootSession(const protocol::SessionMetadata& session) {
  return session.context_mode == protocol::ContextMode::kLightweight && session.has_session_kind &&
         session.kind == protocol::SessionKind::kConversation && session.parent_session_id.empty();
}

// Whether a Session's Turns are offered `assignment_create`: an ordinary conversation, not a
// lightweight one. A task Session (kTask: a dispatched or delegated child) never is, because a task
// that dispatched tasks could recurse without bound. The kind is what tells them apart: a child is
// created with kTask (server.cc CreateDelegatedSession), and only kConversation is an ordinary
// Session. Peek, channel and cron Sessions are not kConversation and are left out as well.
bool CanDispatchAssignments(const protocol::SessionMetadata& session) {
  return session.kind == protocol::SessionKind::kConversation &&
         session.context_mode != protocol::ContextMode::kLightweight;
}

std::string ModelReferenceOf(const agent_runtime::ModelReference& reference) {
  std::string text = reference.provider_id + "/" + reference.model_id;
  if (!reference.variant.empty()) text += "#" + reference.variant;
  return text;
}

RunOutcome Failed(protocol::ExecStatus status, shared::Error error) {
  RunOutcome outcome;
  outcome.status = status;
  outcome.error = std::move(error);
  return outcome;
}

void FreezeCompactionReport(session_report::LlmCallReportStore& reports,
                            const std::string& session_id, const std::string& compaction_id,
                            const std::function<void(const std::string&)>& on_warning) {
  std::string error;
  std::string diagnostic;
  try {
    if (reports.FreezeCompletedCompaction(compaction_id, error)) return;
    diagnostic = error.empty() ? "freeze_completed_compaction_failed" : error;
  } catch (const std::exception& exception) {
    diagnostic = exception.what();
  } catch (...) {
    diagnostic = "unknown_error";
  }
  if (!on_warning) return;
  try {
    on_warning("session " + session_id + ": session_llm_call_evidence_failed:" + diagnostic);
  } catch (...) {
  }
}

protocol::ExecStatus StatusFor(const ac::TurnResult& turn) {
  switch (turn.status) {
    case ac::TurnStatus::kSucceeded:
      return protocol::ExecStatus::kSucceeded;
    case ac::TurnStatus::kTimeout:
      return protocol::ExecStatus::kTimeout;
    case ac::TurnStatus::kCancelled:
      return protocol::ExecStatus::kCancelled;
    case ac::TurnStatus::kLimitExceeded:
      return protocol::ExecStatus::kLimitExceeded;
    case ac::TurnStatus::kFailed:
      break;
  }
  return protocol::ExecStatus::kFailed;
}

// The prefix window's fingerprint (upstream toolSearchWindowFingerprint): the options that shape
// the frozen declarations and system prompt. A change of any of them starts a new window.
std::string PrefixWindowFingerprint(const TurnRequest& request, const std::string& model_reference,
                                    bool ptc_enabled, bool plan,
                                    const agent_tools::ToolSearchSettings& search) {
  nlohmann::json threshold = nullptr;
  if (search.threshold_pct) threshold = *search.threshold_pct;
  nlohmann::json system_prompt = nullptr;
  if (request.system_prompt) system_prompt = *request.system_prompt;
  const nlohmann::json fingerprint = {
      {"model", model_reference},
      {"prompt_mode", protocol::PromptModeName(request.prompt_mode)},
      {"ptc", ptc_enabled},
      {"plan", plan},
      {"system_prompt", system_prompt},
      {"append_system_prompt", request.append_system_prompt},
      {"mcp_tool_search",
       {{"enabled", search.enabled},
        {"threshold_pct", threshold},
        {"min_defer_count", search.min_defer_count},
        {"top_k_default", search.top_k_default},
        {"top_k_max", search.top_k_max}}}};
  return fingerprint.dump();
}

}  // namespace

TurnService::TurnService(config::Config config, SessionStore& store)
    : config_(std::move(config)),
      store_(store),
      background_(std::make_shared<agent_modules::background_task::Manager>()) {
  provider_factory_ = [this](agent_runtime::Api api) -> std::unique_ptr<ar::Provider> {
    if (!transport_) transport_ = ar::CreateHttplibTransport();
    return ar::CreateProvider(api, *transport_);
  };
}

TurnService::~TurnService() = default;

void TurnService::UpdateSegmentSinks(const TurnRequest& request) {
  if (!request.on_segment_trace && !request.on_segment_metric && !request.on_segment_idle) return;
  auto sinks = std::make_shared<SegmentSinks>(*std::atomic_load(&segment_sinks_));
  if (request.on_segment_trace) sinks->trace = request.on_segment_trace;
  if (request.on_segment_metric) sinks->metric = request.on_segment_metric;
  if (request.on_segment_idle) sinks->idle = request.on_segment_idle;
  std::atomic_store(&segment_sinks_, std::shared_ptr<const SegmentSinks>(std::move(sinks)));
}

std::shared_ptr<agent_modules::segment_compaction::SegmentCompactionCoordinator> TurnService::Segment(
    const TurnRequest& request) {
  UpdateSegmentSinks(request);
  if (segment_) return segment_;
  agent_modules::segment_compaction::CoordinatorOptions options =
      request.segment_options.value_or(agent_modules::segment_compaction::CoordinatorOptions{});
  // The sinks stay the service's: a later Run of this process may replace them.
  options.trace = [this](const agent_modules::segment_compaction::SegmentTraceEvent& event) {
    const std::shared_ptr<const SegmentSinks> sinks = std::atomic_load(&segment_sinks_);
    if (sinks && sinks->trace) sinks->trace(event);
  };
  options.metric = [this](const agent_modules::segment_compaction::SegmentMetricEvent& event) {
    const std::shared_ptr<const SegmentSinks> sinks = std::atomic_load(&segment_sinks_);
    if (sinks && sinks->metric) sinks->metric(event);
  };
  options.idle_trace = [this](const agent_modules::segment_compaction::SegmentIdleEvent& event) {
    const std::shared_ptr<const SegmentSinks> sinks = std::atomic_load(&segment_sinks_);
    if (sinks && sinks->idle) sinks->idle(event);
  };
  segment_ = std::make_shared<agent_modules::segment_compaction::SegmentCompactionCoordinator>(
      std::move(options));
  return segment_;
}

RunOutcome TurnService::RunSessionCommand(const TurnRequest& request, const ac::TurnEvents& events,
                                          const std::atomic<bool>* cancel) {
  // A Session command streams no Turn events; the profile's own sinks carry its trace.
  (void)events;
  const auto started = std::chrono::steady_clock::now();
  RunOutcome outcome;
  outcome.ids.run_id = shared::NewUuid();
  outcome.ids.turn_id = shared::NewUuid();
  outcome.model_reference = ModelReferenceOf(request.model);
  auto finish = [&](RunOutcome result) {
    if (result.ids.run_id.empty()) result.ids.run_id = outcome.ids.run_id;
    if (result.ids.turn_id.empty()) result.ids.turn_id = outcome.ids.turn_id;
    if (result.ids.session_id.empty()) result.ids.session_id = outcome.ids.session_id;
    if (result.session.session_id.empty()) result.session.session_id = result.ids.session_id;
    result.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    return result;
  };

  // --- Session ---------------------------------------------------------------
  // A Session command changes an existing Session: there is nothing to reset or compact without one.
  protocol::SessionMetadata session;
  std::string error;
  if (request.session_id) {
    if (!store_.Load(*request.session_id, session, error)) {
      return finish(Failed(protocol::ExecStatus::kFailed,
                           shared::Error{shared::ErrorCategory::kConfig, "NOT_FOUND", error,
                                         false}));
    }
  } else {
    std::optional<protocol::SessionMetadata> latest = store_.FindLatest(request.workspace, error);
    if (!latest) {
      return finish(Failed(protocol::ExecStatus::kFailed,
                           shared::Error{shared::ErrorCategory::kConfig, "NOT_FOUND",
                                         error.empty() ? "no Session to act on" : error, false}));
    }
    session = *latest;
  }
  outcome.ids.session_id = session.session_id;
  outcome.session = session;
  outcome.resumed = true;
  if (request.on_started) request.on_started(outcome.ids, true);

  if (!request.segment_profile && request.command != SessionCommand::kCheckIdle) {
    // The reset and the manual compaction belong to the segment profile (spec 12, context reset
    // spec 4); without it the reference's requestCompaction reports the default compactor's own
    // behaviour, which this port does not run outside a Turn.
    return finish(Failed(protocol::ExecStatus::kFailed,
                         shared::Error{shared::ErrorCategory::kConfig, "NOTHING_TO_COMPACT",
                                       "the segment context profile is off for this Session.",
                                       false}));
  }
  if (request.command == SessionCommand::kCheckIdle) {
    // The host polls: the reference's own timer is not ported (idle-trace.ts scheduleIdleTrace).
    if (!segment_) {
      // Nothing ran in this process, so nothing can be idle.
      outcome.status = protocol::ExecStatus::kSucceeded;
      return finish(outcome);
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max<std::int64_t>(0, request.idle_timeout_ms));
    for (;;) {
      if (cancel != nullptr && cancel->load()) break;
      segment_->CheckIdle(session.session_id);
      if (std::chrono::steady_clock::now() >= deadline) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    outcome.status = protocol::ExecStatus::kSucceeded;
    return finish(outcome);
  }

  // --- Model and tools (the profile's lines read both) -----------------------
  ar::ModelResolution resolution;
  if (!ar::ResolveModelConfig(config_, request.model, request.max_tokens, resolution, error)) {
    return finish(Failed(protocol::ExecStatus::kFailed,
                         shared::Error{shared::ErrorCategory::kConfig, "INVALID_MODEL", error,
                                       false}));
  }
  ar::ModelConfig model = resolution.model;
  model.effort = request.effort;
  model.session_id = session.session_id;
  std::unique_ptr<ar::Provider> provider = provider_factory_(model.api);
  if (!provider) {
    return finish(Failed(protocol::ExecStatus::kFailed,
                         shared::Error{shared::ErrorCategory::kInternal, "PROVIDER_UNAVAILABLE",
                                       "cannot create the model provider.", false}));
  }
  ac::ToolRegistry tools;
  agent_tools::AddBuiltinTools(tools, request.workspace, background_.get(), session.session_id,
                                cancel);

  ar::Context context;
  error.clear();
  context.messages = store_.LoadLedger(session, error);
  if (!error.empty()) {
    return finish(Failed(protocol::ExecStatus::kFailed,
                         shared::Error{shared::ErrorCategory::kInternal, "SESSION_READ", error,
                                       false}));
  }
  ac::SystemPromptOptions prompt_options;
  prompt_options.mode = request.prompt_mode;
  prompt_options.workspace = request.workspace;
  prompt_options.project_root = request.project_root;
  prompt_options.data_dir = store_.paths().root.parent_path();
  prompt_options.model_reference = outcome.model_reference;
  prompt_options.replace = request.system_prompt;
  prompt_options.append = request.append_system_prompt;
  context.system_prompt = ac::BuildSystemPrompt(prompt_options);
  context.tools = tools.Specs();

  auto segment = Segment(request);
  agent_modules::segment_compaction::SegmentCall call;
  call.session_id = session.session_id;
  call.turn_id = outcome.ids.turn_id;
  call.context = &context;
  call.route = agent_modules::segment_compaction::SegmentRoute{model, std::move(provider)};
  call.route.shared_prefix_allowed = config_.compaction_request_shape == "shared_prefix";
  call.cancel = cancel;

  if (request.command == SessionCommand::kResetContext) {
    // A user's context reset (context reset spec 4 to 7): the history becomes one handoff header.
    const std::vector<ar::Message> before = context.messages;
    const agent_modules::segment_compaction::ContextReset reset =
        segment->ResetContext(call, std::nullopt);
    std::vector<app::CompactionReplacement> replacements;
    app::CompactionReplacement record;
    record.replacement_id = shared::NewUuid();
    record.strategy_version = context_manager::Defaults().strategy_version;
    if (!reset.messages.empty()) {
      if (const auto* header = std::get_if<ar::UserMessage>(&reset.messages.front())) {
        record.summary = header->text;
      }
    }
    record.compacted_messages = static_cast<std::int64_t>(before.size());
    record.kept_messages = 0;
    record.first_kept_index = static_cast<std::int64_t>(before.size());
    record.tokens_before = reset.tokens_before;
    record.tokens_after = reset.tokens_after;
    record.pre_image = before;
    replacements.push_back(std::move(record));
    if (!store_.ReplaceLedger(session, reset.messages, replacements, error)) {
      return finish(Failed(protocol::ExecStatus::kFailed,
                           shared::Error{shared::ErrorCategory::kInternal, "SESSION_WRITE", error,
                                         false}));
    }
    prefix_windows_.Reset(session.session_id);
    outcome.status = protocol::ExecStatus::kSucceeded;
    return finish(outcome);
  }

  // kCompact: the whole active history rebuilt at once (spec 12).
  const std::size_t expected = context.messages.size();
  const std::vector<ar::Message> before = context.messages;
  const std::optional<agent_modules::segment_compaction::ManualCompaction> manual =
      segment->CompactManual(call, expected);
  if (!manual) {
    return finish(Failed(protocol::ExecStatus::kFailed,
                         shared::Error{shared::ErrorCategory::kRuntime, "NOTHING_TO_COMPACT",
                                       "no compaction is needed for this conversation yet.",
                                       false}));
  }
  std::vector<app::CompactionReplacement> replacements;
  app::CompactionReplacement record;
  record.replacement_id = shared::NewUuid();
  record.strategy_version = context_manager::Defaults().strategy_version;
  if (!manual->messages.empty()) {
    if (const auto* summary = std::get_if<ar::UserMessage>(&manual->messages.front())) {
      record.summary = summary->text;
    }
  }
  record.compacted_messages = static_cast<std::int64_t>(before.size());
  record.kept_messages = 0;
  record.first_kept_index = static_cast<std::int64_t>(before.size());
  record.tokens_before = manual->tokens_before;
  record.tokens_after = manual->tokens_after;
  record.pre_image = before;
  replacements.push_back(std::move(record));
  if (!store_.ReplaceLedger(session, manual->messages, replacements, error)) {
    return finish(Failed(protocol::ExecStatus::kFailed,
                         shared::Error{shared::ErrorCategory::kInternal, "SESSION_WRITE", error,
                                       false}));
  }
  prefix_windows_.Reset(session.session_id);
  const SessionPaths paths = store_.PathsFor(session);
  session_report::LlmCallReportStore reports(paths.dir, paths.dir / "snapshots",
                                             paths.dir / "compactions");
  FreezeCompactionReport(reports, session.session_id, replacements.back().replacement_id,
                         events.on_warning);
  outcome.status = protocol::ExecStatus::kSucceeded;
  return finish(outcome);
}

RunOutcome TurnService::Run(const TurnRequest& request, const ac::TurnEvents& events,
                            const std::atomic<bool>* cancel) {
  const auto started = std::chrono::steady_clock::now();

  RunOutcome outcome;
  outcome.ids.run_id = shared::NewUuid();
  outcome.ids.turn_id = shared::NewUuid();
  outcome.model_reference = ModelReferenceOf(request.model);

  // Early failures still report the Run's ids so the event stream and the ACP
  // `_meta` turn facts stay identifiable.
  auto finish = [&](RunOutcome result) {
    if (result.ids.run_id.empty()) result.ids.run_id = outcome.ids.run_id;
    if (result.ids.turn_id.empty()) result.ids.turn_id = outcome.ids.turn_id;
    if (result.ids.session_id.empty()) result.ids.session_id = outcome.ids.session_id;
    if (result.session.session_id.empty()) result.session.session_id = result.ids.session_id;
    result.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    return result;
  };

  // --- Session ---------------------------------------------------------------
  protocol::SessionMetadata session;
  std::string error;
  if (request.session_id) {
    if (!store_.Load(*request.session_id, session, error)) {
      return finish(Failed(protocol::ExecStatus::kFailed,
                           shared::Error{shared::ErrorCategory::kConfig, "NOT_FOUND", error,
                                         false}));
    }
    outcome.resumed = true;
  } else if (request.continue_session) {
    std::optional<protocol::SessionMetadata> latest = store_.FindLatest(request.workspace, error);
    if (latest) {
      session = *latest;
      outcome.resumed = true;
    }
  }
  if (session.session_id.empty()) {
    session.session_id = shared::NewUuid();
    session.workspace_dir = request.workspace.string();
    session.kind = protocol::SessionKind::kConversation;
    session.type = protocol::SessionTypeView::kRoot;
    session.context_mode = request.context_mode;
    session.prompt_mode = request.prompt_mode;
    session.created_at_ms = ar::NowMillis();
    session.updated_at_ms = session.created_at_ms;
    session.title = request.prompt.size() > 60 ? request.prompt.substr(0, 60) : request.prompt;
    session.model.provider_id = request.model.provider_id;
    session.model.model_id = request.model.model_id;
    session.model.variant = request.model.variant;
    if (!store_.Create(session, error)) {
      return finish(Failed(protocol::ExecStatus::kFailed,
                           shared::Error{shared::ErrorCategory::kInternal, "SESSION_CREATE",
                                         error, false}));
    }
  }
  outcome.ids.session_id = session.session_id;
  outcome.session = session;
  if (request.on_started) request.on_started(outcome.ids, outcome.resumed);

  // --- Model -----------------------------------------------------------------
  ar::ModelResolution resolution;
  if (!ar::ResolveModelConfig(config_, request.model, request.max_tokens, resolution, error)) {
    return finish(Failed(protocol::ExecStatus::kFailed,
                         shared::Error{shared::ErrorCategory::kConfig, "INVALID_MODEL", error,
                                       false}));
  }
  ar::ModelConfig model = resolution.model;
  model.effort = request.effort;
  model.session_id = session.session_id;
  if (!request.effort.empty() && !ar::ValidateEffort(resolution.spec, outcome.model_reference,
                                                     request.effort, error)) {
    return finish(Failed(protocol::ExecStatus::kFailed,
                         shared::Error{shared::ErrorCategory::kConfig, "INVALID_EFFORT", error,
                                       false}));
  }
  if (model.api_key.empty()) {
    return finish(Failed(protocol::ExecStatus::kFailed,
                         shared::Error{shared::ErrorCategory::kConfig, "NO_API_KEY",
                                       "no API key. Set MINIMAX_API_KEY or configure the "
                                       "provider in config.yaml.",
                                       false}));
  }

  // --- Context ---------------------------------------------------------------
  ar::Context context;
  error.clear();
  context.messages = store_.LoadLedger(session, error);
  if (!error.empty()) {
    return finish(Failed(protocol::ExecStatus::kFailed,
                         shared::Error{shared::ErrorCategory::kInternal, "SESSION_READ", error,
                                       false}));
  }

  plugin_hooks::Coordinator hooks(config_.hooks);
  if (!hooks.empty()) {
    hooks.Run(protocol::HookEvent::kSessionStart, "",
              plugin_hooks::Payload(protocol::HookEvent::kSessionStart, session.session_id, "",
                                    nlohmann::json(), nlohmann::json(), ""),
              request.workspace);
    plugin_hooks::Outcome submitted = hooks.Run(
        protocol::HookEvent::kUserPromptSubmit, "",
        plugin_hooks::Payload(protocol::HookEvent::kUserPromptSubmit, session.session_id, "",
                              nlohmann::json(), nlohmann::json(), request.prompt),
        request.workspace);
    if (submitted.blocked) {
      return finish(Failed(protocol::ExecStatus::kFailed,
                           shared::Error{shared::ErrorCategory::kRuntime, "HOOK_BLOCKED",
                                         submitted.reason, false}));
    }
    if (!submitted.additional_context.empty()) {
      context.messages.push_back(ar::UserMessage{submitted.additional_context, ar::NowMillis()});
    }
  }

  ac::SystemPromptOptions prompt_options;
  prompt_options.mode = request.prompt_mode;
  prompt_options.workspace = request.workspace;
  prompt_options.project_root = request.project_root;
  prompt_options.data_dir = store_.paths().root.parent_path();
  prompt_options.model_reference = outcome.model_reference;
  prompt_options.replace = request.system_prompt;
  prompt_options.append = request.append_system_prompt;

  context.messages.push_back(ar::UserMessage{request.prompt, ar::NowMillis()});
  const std::size_t initial_messages = context.messages.size() - 1;
  if (!store_.AppendDisplay(session, "user", request.prompt, error)) {
    return finish(Failed(protocol::ExecStatus::kFailed,
                         shared::Error{shared::ErrorCategory::kInternal, "SESSION_WRITE", error,
                                       false}));
  }

  // --- Tools, permission, turn ----------------------------------------------
  // ACP tool (agent-modules/acp-tool): when config.yaml lists `acpAgents`, the model can prompt
  // each configured external ACP agent over stdio with the `acp` tool.
  std::unique_ptr<agent_modules::acp_tool::AcpRuntime> acp_runtime;
  if (!config_.acp_agents.empty()) {
    std::vector<agent_modules::acp_tool::AcpAgent> agents;
    for (const config::AcpAgentConfig& configured : config_.acp_agents) {
      agent_modules::acp_tool::AcpAgent agent;
      agent.name = configured.name;
      agent.argv.push_back(configured.command);
      agent.argv.insert(agent.argv.end(), configured.args.begin(), configured.args.end());
      agent.cwd = configured.cwd;
      agents.push_back(std::move(agent));
    }
    acp_runtime =
        std::make_unique<agent_modules::acp_tool::AcpRuntime>(std::move(agents));
  }
  ac::ToolRegistry tools;
  agent_tools::AddBuiltinTools(tools, request.workspace, background_.get(), session.session_id,
                                cancel);
  // Thread Goal (goal_turn.h): the goal tools are offered while the threadGoal switch is on or the
  // Session has a goal. They are direct tools, so no PTC child catalog lists them.
  goal_turn::SessionGoal goal(store_.paths().root.parent_path(), session.session_id,
                              request.thread_goal, request.goal_turn_limit);
  goal.AddTools(tools);
  // history_search (history_search.h): declared only while the Session has an archived pre-image.
  // A compaction commits its archive with the ledger, so the Turn after it sees the tool.
  const bool has_archive = store_.HasArchive(session);
  if (has_archive) tools.Add(MakeHistorySearchTool(store_, session));
  if (acp_runtime != nullptr) {
    tools.Add(agent_modules::acp_tool::MakeAcpTool(acp_runtime.get(), request.workspace.string(),
                                                   cancel));
  }
  // Delegation (packages/agent-tools/src/desktop/local-task.ts): the child Agent
  // belongs to this Session and reports back into this Turn. task_query,
  // task_output, task_stop and task_append address the handle it leaves behind.
  if (request.subagent != nullptr) {
    tools.Add(agent_modules::subagent::MakeTaskTool(request.subagent, session.session_id, cancel));
    for (std::unique_ptr<ac::Tool>& tool : agent_modules::subagent::MakeTaskControlTools(
             request.subagent, session.session_id, cancel)) {
      tools.Add(std::move(tool));
    }
  }
  // Assignments (assignment_tool.h): the model dispatches a task from an ordinary conversation.
  // Registered before the PTC block below, so run_code sees it as a direct-only tool.
  if (request.assignments != nullptr && CanDispatchAssignments(session)) {
    tools.Add(agent_modules::bunny::MakeAssignmentCreateTool(*request.assignments,
                                                             session.session_id));
  }
  // --- MCP servers -----------------------------------------------------------
  std::vector<std::shared_ptr<mcp::StdioClient>> mcp_clients;
  // Run servers overlay the configured ones; a same-name Run server replaces the configured one.
  std::vector<config::McpServerConfig> mcp_servers;
  for (const config::McpServerConfig& server : config_.mcp_servers) {
    const bool replaced = std::any_of(
        request.session_mcp_servers.begin(), request.session_mcp_servers.end(),
        [&server](const config::McpServerConfig& run) { return run.name == server.name; });
    if (!replaced) mcp_servers.push_back(server);
  }
  mcp_servers.insert(mcp_servers.end(), request.session_mcp_servers.begin(),
                     request.session_mcp_servers.end());
  for (const config::McpServerConfig& server : mcp_servers) {
    auto client = std::make_shared<mcp::StdioClient>();
    mcp::ServerConfig settings;
    settings.name = server.name;
    settings.command = server.command;
    settings.args = server.args;
    settings.env = server.env;
    settings.cwd = server.cwd;
    settings.timeout_ms = server.timeout_seconds * 1000;
    std::string mcp_error;
    if (server.command.empty()) {
      // Only stdio servers can be started; an HTTP or SSE server has no command.
      if (events.on_warning) {
        events.on_warning("MCP server \"" + server.name +
                          "\" failed: only stdio servers can be started by this build.");
      }
      continue;
    }
    if (!client->Start(settings, mcp_error) || !client->Initialize(mcp_error)) {
      if (events.on_warning) {
        events.on_warning("MCP server \"" + server.name + "\" failed: " + mcp_error);
      }
      continue;
    }
    std::vector<mcp::ToolDefinition> definitions;
    if (!client->ListTools(definitions, mcp_error)) {
      if (events.on_warning) {
        events.on_warning("MCP server \"" + server.name + "\" failed: " + mcp_error);
      }
      continue;
    }
    for (const mcp::ToolDefinition& definition : definitions) {
      std::string runtime_name;
      try {
        runtime_name = mcp::BuildToolName(server.name, definition.name);
      } catch (const std::exception&) {
        continue;
      }
      tools.Add(std::make_unique<mcp::ServerTool>(client, runtime_name, definition, cancel));
    }
    mcp_clients.push_back(std::move(client));
  }

  const std::filesystem::path data_dir = store_.paths().root.parent_path();
  agent_tools::PermissionGate gate(request.permission, request.workspace, data_dir,
                                   session.session_id);

  std::unique_ptr<ar::Provider> provider = provider_factory_(model.api);
  if (!provider) {
    return finish(Failed(protocol::ExecStatus::kFailed,
                         shared::Error{shared::ErrorCategory::kInternal, "PROVIDER_UNAVAILABLE",
                                       "cannot create the model provider.", false}));
  }

  // --- Extensions (packages/agent-extension) --------------------------------
  const app::SessionPaths paths = store_.PathsFor(session);
  session_report::LlmCallReportStore reports(paths.dir, paths.dir / "snapshots",
                                             paths.dir / "compactions");

  // The configured output budget drives the compaction trigger; the dynamic
  // budget is resolved per model call below and never replaces it here.
  const std::int64_t configured_max_tokens = model.max_tokens;

  agent_extension::ExtensionSet extensions;
  // Host extensions first; the harness defaults follow them (see the end of this block).
  std::vector<agent_extension::AgentExtension> host_extensions;
  std::vector<agent_extension::AgentExtension> default_extensions;
  agent_extension::TurnCtx turn_ctx;
  turn_ctx.session_id = session.session_id;
  turn_ctx.turn_id = outcome.ids.turn_id;
  turn_ctx.workspace_dir = request.workspace.string();
  turn_ctx.user_input = request.prompt;
  turn_ctx.plan = session.interaction_mode == protocol::SessionInteractionModeView::kPlan;

  // Session report: the prepared-call evidence store.
  agent_extension::SessionReportExtensionOptions report_options;
  report_options.reports = &reports;
  report_options.report_failure = [&events](const std::string& session_id,
                                           const std::string& message) {
    if (events.on_warning) events.on_warning("session " + session_id + ": " + message);
  };
  host_extensions.push_back(agent_extension::SessionReportExtension(report_options));

  // System reminder: one aggregated block per Turn, assembled from the service.
  system_reminder::SessionInfo reminder_session;
  reminder_session.session_id = session.session_id;
  reminder_session.workspace_dir = request.workspace.string();
  reminder_session.permission_mode = protocol::PermissionModeName(request.permission);
  reminder_session.context_mode = protocol::ContextModeName(request.context_mode);
  system_reminder::Registry reminder_registry;
  reminder_registry.Append("workspace", system_reminder::WorkspaceProvider());
  auto reminder_service = std::make_shared<system_reminder::Service>(std::move(reminder_registry));
  host_extensions.push_back(agent_extension::SystemReminderExtension(
      agent_extension::SystemReminderExtensionOptions{
          reminder_service.get(),
          [reminder_session, prompt = request.prompt](const agent_extension::TurnCtx&)
              -> std::optional<system_reminder::ReminderInput> {
            return system_reminder::ReminderInput{reminder_session, 1, prompt};
          }}));

  // Skills: catalog in the system prompt.
  agent_modules::skills::Registry skills_registry(
      {{"project", agent_modules::skills::SourceKind::kProject, request.workspace / ".minimax", 0},
       {"workspace", agent_modules::skills::SourceKind::kWorkspace, request.workspace / ".claude", 0},
       {"global", agent_modules::skills::SourceKind::kGlobal, data_dir, 0}});
  skills_registry.Refresh();
  agent_extension::SkillsExtensionOptions skills_options;
  skills_options.registry = &skills_registry;
  skills_options.header = std::string("<available_skills>");
  // The description budget follows the model's window (reference: contextWindowTokens).
  skills_options.render.context_window_tokens = model.context_window;
  host_extensions.push_back(agent_extension::SkillsExtension(skills_options));

  const bool ptc_enabled = request.ptc_enabled.value_or(config_.ptc_enabled);
  // Permission: rules and checkers, unless the host supplies its own gate (ACP).
  // A headless Run cannot prompt, so an ASK decision fails closed with the
  // refusal text the exec host has always shown. run_code itself admits the
  // isolated guest; every child still passes through this same gate.
  if (!request.authorize) {
    agent_extension::PermissionExtensionOptions permission_options;
    permission_options.decide = [&gate, ptc_enabled](
                                   const agent_extension::PermissionToolCallSummary& summary) {
      if (ptc_enabled && summary.tool_name == "run_code") {
        agent_modules::permission::Decision decision;
        decision.behavior = agent_modules::permission::Behavior::kAllow;
        decision.reason_type = "ptcAdmission";
        decision.reason = "PTC child calls are checked individually.";
        return decision;
      }
      agent_core::ToolDefinition definition;
      definition.name = summary.tool_name;
      return gate.Check(definition, summary.input);
    };
    permission_options.format_reason =
        [](const agent_modules::permission::Decision& decision,
           const agent_extension::PermissionToolCallSummary&) {
          if (decision.behavior == agent_modules::permission::Behavior::kAsk) {
            return agent_modules::permission::AskRefusal(decision);
          }
          return "Permission denied: " + decision.reason;
        };
    host_extensions.push_back(agent_extension::PermissionExtension(permission_options));
  }

  // Context manager: compact the history before a call that would exceed the
  // window, and force compaction once a provider rejected the request for size.
  auto compacting = std::make_shared<bool>(false);
  // One record per compaction of this Turn, in order (archive-plan.ts replacements).
  std::vector<app::CompactionReplacement> replacements;
  agent_extension::ContextManagerExtensionOptions context_options;
  context_options.context_window = model.context_window;
  context_options.per_turn_max_tokens = configured_max_tokens;
  context_options.settings = context_manager::Defaults();
  context_options.on_compacted =
      [&replacements](const agent_extension::TurnCtx&,
                      const context_manager::CheckpointDecision& decision,
                      const std::vector<ar::Message>& before) {
        app::CompactionReplacement record;
        record.replacement_id = shared::NewUuid();
        record.strategy_version = context_manager::Defaults().strategy_version;
        if (!decision.messages.empty()) {
          if (const auto* summary = std::get_if<ar::UserMessage>(&decision.messages.front())) {
            record.summary = summary->text;
          }
        }
        record.compacted_messages = static_cast<std::int64_t>(before.size());
        record.kept_messages = 0;
        record.first_kept_index = static_cast<std::int64_t>(before.size());
        record.tokens_before = decision.tokens_before;
        record.tokens_after = decision.tokens_after;
        record.pre_image = before;
        replacements.push_back(std::move(record));
      };
  context_options.model_id = model.id;
  context_options.summarize =
      agent_modules::context_manager::MakeModelSummaryGenerator(*provider, model);
  // The forced compaction of a media-rejection recovery is one-shot: reading it
  // clears it, so later calls of the Turn compact only past the trigger.
  context_options.recovery = [compacting](const agent_extension::TurnCtx&) {
    const bool forced = *compacting;
    *compacting = false;
    return forced;
  };
  std::optional<agent_modules::segment_compaction::SegmentRoute> segment_route;
  // Segment profile (spec 10, 11): asked before the built-in checkpoint, which then runs only
  // where the profile hands over. Its provider is a second instance: a background rebuild may
  // outlive this Run's own provider.
  if (request.segment_profile) {
    std::shared_ptr<ar::Provider> segment_provider = provider_factory_(model.api);
    if (segment_provider) {
      const std::shared_ptr<agent_modules::segment_compaction::SegmentCompactionCoordinator>
          coordinator = Segment(request);
      segment_route = agent_modules::segment_compaction::SegmentRoute{model, segment_provider};
      segment_route->shared_prefix_allowed = config_.compaction_request_shape == "shared_prefix";
      context_options.segment =
          [coordinator, route = *segment_route, cancel](
              const agent_extension::BeforeLlmCallInput& input, bool recovery) {
            agent_modules::segment_compaction::SegmentCall call;
            call.session_id = input.turn.session_id;
            call.turn_id = input.turn.turn_id;
            call.context = input.context;
            call.route = route;
            call.recovery = recovery;
            call.cancel = cancel;
            return coordinator->BeforeLlm(call);
          };
      // onTurnFailing (spec 3.4): a resend repeats the failed request as it was; a rebuild sets the
      // recovery flag the Turn's next call reads, so that call makes the emergency rebuild.
      context_options.turn_failure =
          [coordinator, compacting, cancel](
              const agent_extension::TurnFailureEvent& event) {
            agent_modules::segment_compaction::SegmentFailure failure;
            failure.session_id = event.turn.session_id;
            failure.turn_id = event.turn.turn_id;
            failure.message = event.message;
            failure.cancel = cancel;
            failure.recoverable = event.recoverable;
            failure.reason = event.reason;
            // A response the host's own hook rejected carries no provider status; only a provider
            // error can be a transport failure (HTTP status 0 = no status line), and a reply the
            // loop guard stopped is the stream layer's, not the transport's.
            failure.transport_failure =
                event.kind == agent_extension::TurnFailureReasonKind::kProviderError &&
                !event.stream_layer_failure && event.message != nullptr &&
                event.message->http_status == 0;
            switch (event.kind) {
              case agent_extension::TurnFailureReasonKind::kProviderError:
                failure.kind =
                    agent_modules::segment_compaction::SegmentFailureKind::kProviderError;
                break;
              case agent_extension::TurnFailureReasonKind::kResponseRejected:
                failure.kind =
                    agent_modules::segment_compaction::SegmentFailureKind::kResponseRejected;
                break;
              case agent_extension::TurnFailureReasonKind::kHookError:
                failure.kind = agent_modules::segment_compaction::SegmentFailureKind::kHookError;
                break;
            }
            switch (coordinator->OnTurnFailure(failure)) {
              case agent_modules::segment_compaction::SegmentCompactionCoordinator::FailureAction::
                  kResend:
                return agent_extension::TurnFailureDecision::Recover("bunny_resend", true);
              case agent_modules::segment_compaction::SegmentCompactionCoordinator::FailureAction::
                  kRebuild:
                *compacting = true;
                return agent_extension::TurnFailureDecision::Recover("bunny_emergency_rebuild",
                                                                     false);
              case agent_modules::segment_compaction::SegmentCompactionCoordinator::FailureAction::
                  kRestore:
                return agent_extension::TurnFailureDecision::Restore();
              case agent_modules::segment_compaction::SegmentCompactionCoordinator::FailureAction::
                  kContinue:
                break;
            }
            return agent_extension::TurnFailureDecision::Continue();
          };
    }
  }
  host_extensions.push_back(agent_extension::ContextManagerExtension(std::move(context_options)));

  // Plan Mode: guidance, lifecycle tools and the per-turn reminder. The headless
  // host has no review surface that would answer EnterPlanMode/ExitPlanMode, so
  // entry is off and no lifecycle action is supplied (the tools stay hidden).
  agent_extension::PlanModeExtensionOptions plan;
  plan.agent_entry_enabled = [] { return false; };
  host_extensions.push_back(agent_extension::PlanModeExtension(std::move(plan)));

  // wrap_up is not mounted: the reference's wrapUpExtension is a Host product
  // module, and local-runtime-v2 does not install it (services.ts normalExtensions).

  // Source references are not mounted: the reference's createRuntimeSourceReferenceExtension
  // sits behind isLocalSourceProvenanceEnabled, which is false in every environment.

  // Runaway guard is a host extension. The harness defaults, in the reference's
  // order (default-extensions.ts): output-limit recovery, request media, tool output budget.
  host_extensions.push_back(
      agent_extension::RunawayGuardExtension(agent_extension::RunawayGuardExtensionOptions{}));
  default_extensions.push_back(agent_extension::OutputLimitRecoveryExtension(
      agent_extension::OutputLimitRecoveryExtensionOptions{}));
  agent_extension::RequestMediaExtensionOptions media;
  media.recovery = compacting;
  default_extensions.push_back(agent_extension::RequestMediaExtension(media));

  // Tool output budget: artifacts land in the session's reports directory.
  const std::filesystem::path artifact_dir = paths.dir / "reports" / "tool-output";
  const auto write_artifact = [artifact_dir](const agent_extension::ToolOutputArtifactInput& input)
      -> std::optional<agent_extension::ToolOutputArtifact> {
    std::error_code ec;
    std::filesystem::create_directories(artifact_dir, ec);
    if (ec) return std::nullopt;
    std::string name = input.tool_call_id.empty() ? "tool" : input.tool_call_id;
    if (!input.part.empty()) name += "-" + input.part;
    for (char& c : name) {
      if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') c = '_';
    }
    const std::filesystem::path file = artifact_dir / (name + ".txt");
    std::string write_error;
    if (!shared::WriteFileAtomic(file, input.text, write_error)) return std::nullopt;
    agent_extension::ToolOutputArtifact artifact;
    artifact.reference = "file:" + file.string();
    return artifact;
  };
  // web_search pages are bounded before the generic budget measures the result.
  agent_extension::WebSearchContentBudgetExtensionOptions web_search;
  web_search.write_artifact = write_artifact;
  host_extensions.push_back(agent_extension::WebSearchContentBudgetExtension(web_search));
  agent_extension::ToolOutputBudgetExtensionOptions budget;
  budget.max_inline_bytes = 64 * 1024;  // TOOL_RESULT_COMPACTION_DEFAULTS.maxInlineKiB
  budget.fallback_preview_bytes = 2048;
  budget.write_artifact = write_artifact;
  default_extensions.push_back(agent_extension::ToolOutputBudgetExtension(budget));
  for (agent_extension::AgentExtension& extension :
       agent_extension::WithDefaultExtensions(std::move(host_extensions),
                                              std::move(default_extensions))) {
    extensions.Add(std::move(extension));
  }

  // Extensions may project per-turn tools (EnterPlanMode / ExitPlanMode, wrap_up).
  for (std::unique_ptr<agent_core::Tool>& tool : extensions.Tools(turn_ctx)) {
    tools.Add(std::move(tool));
  }
  // Tool Search (P14) and the prefix window (P15): MCP tools whose definitions would crowd the
  // request are deferred. The first Turn of a Session's window freezes which are declared inline
  // and which the catalog lists; the later Turns of the window declare the same (see
  // prefix_window.h). A PTC Turn keeps the full list (run_code children) and no window, so it
  // ends the Session's window.
  std::vector<agent_core::Tool*> deferred_tools;
  std::optional<PrefixWindow> frozen;
  bool window_started = false;
  std::string window_notice;
  if (ptc_enabled) {
    if (!IsLightweightRootSession(session)) prefix_windows_.Reset(session.session_id);
  } else if (!IsLightweightRootSession(session)) {
    std::vector<agent_core::Tool*> mcp_candidates;
    for (agent_core::Tool* tool : tools.All()) {
      if (dynamic_cast<mcp::ServerTool*>(tool) != nullptr) mcp_candidates.push_back(tool);
    }
    std::vector<const agent_core::Tool*> candidates(mcp_candidates.begin(), mcp_candidates.end());
    agent_tools::ToolSearchSettings search;
    search.enabled = config_.mcp_tool_search.enabled;
    search.threshold_pct = config_.mcp_tool_search.threshold_pct;
    search.min_defer_count = config_.mcp_tool_search.min_defer_count;
    search.top_k_default = config_.mcp_tool_search.top_k_default;
    search.top_k_max = config_.mcp_tool_search.top_k_max;
    const std::string fingerprint = PrefixWindowFingerprint(
        request, outcome.model_reference, ptc_enabled, turn_ctx.plan, search);
    frozen = prefix_windows_.Find(session.session_id);
    if (!frozen || frozen->fingerprint != fingerprint ||
        !CanContinuePrefixWindow(*frozen, mcp_candidates)) {
      const bool defer = agent_tools::ShouldDeferMcpTools(candidates, model.context_window, search);
      frozen = StartPrefixWindow(fingerprint, mcp_candidates, defer,
                                 defer ? agent_tools::RenderDeferredToolCatalog(candidates)
                                       : std::string());
      window_started = true;
    }
    const WindowDeclaration declaration = DeclarePrefixWindowTools(*frozen, mcp_candidates, tools);
    deferred_tools = declaration.gateway_targets;
    window_notice = declaration.notice;
    if (frozen->gateways) {
      tools.Add(agent_tools::MakeToolSearchTool(declaration.searchable, search));
      tools.Add(agent_tools::MakeMcpInvokeTool(declaration.gateway_targets));
    }
    // Listed by name, so a placeholder for a removed tool keeps the place the frozen list gave it.
    tools.SortByName();
    prompt_options.additional_context = frozen->catalog;
  }

  std::optional<std::int64_t> ptc_turn_deadline_ms;
  // run_code children the model cannot see; a direct call of one still runs (upstream
  // directPtcChildCallWiring) and gets the reminder. Direct tools (skill, task, ...) stay listed.
  std::set<std::string> ptc_hidden_children;
  std::string ptc_prompt_section;
  if (ptc_enabled && !IsLightweightRootSession(session)) {
    // The Session's saved run_code scripts (upstream save_run_code_script). The tool is a direct-only
    // name, so it is never a run_code child, and it is added before the child names are read.
    const std::filesystem::path ptc_scripts_dir = paths.dir / "ptc-scripts";
    tools.Add(agent_tools::MakeSaveRunCodeScriptTool(ptc_scripts_dir));
    std::vector<std::string> child_names;
    for (agent_core::Tool* tool : tools.All()) {
      if (tool->Definition().name == "run_code") continue;
      if (std::find(child_names.begin(), child_names.end(), tool->Definition().name) ==
          child_names.end()) {
        child_names.push_back(tool->Definition().name);
      }
    }
    for (const std::string& name : child_names) {
      if (!agent_tools::IsPtcDirectOnlyToolName(name)) ptc_hidden_children.insert(name);
    }
    agent_tools::HideChildToolsForPtc(tools);
    ptc_prompt_section = ac::RenderPtcSection(child_names);
    // A return value cut for the outer result is saved whole in the same reports directory as
    // other tool outputs (upstream writeReturnArtifact), so the model can read the rest.
    const agent_tools::ReturnArtifactWriter run_code_artifact =
        [write_artifact](const std::string& text) -> std::optional<std::string> {
      agent_extension::ToolOutputArtifactInput input;
      input.tool_call_id = shared::NewUuid();
      input.tool_name = "run_code";
      input.text = text;
      input.original_bytes = static_cast<std::int64_t>(text.size());
      const std::optional<agent_extension::ToolOutputArtifact> artifact = write_artifact(input);
      if (!artifact) return std::nullopt;
      return artifact->reference;
    };
    // The Session's stored values (upstream withStore): only a PTC Turn binds `store` and `load`.
    const agent_tools::PtcStoreHandle ptc_store =
        std::make_shared<agent_tools::PtcSessionStore>(paths.dir / "ptc-store");
    // What `import()` may read: the configured directories, then the Session's saved scripts.
    std::vector<std::filesystem::path> script_roots(config_.ptc_scripts.begin(),
                                                    config_.ptc_scripts.end());
    script_roots.push_back(ptc_scripts_dir);
    // The listed children's definitions, for the SDK block of run_code's description. Taken before
    // the children are hidden from the model: hiding changes visibility, not the definition.
    std::vector<agent_core::ToolDefinition> child_definitions;
    for (agent_core::Tool* tool : tools.All()) {
      const agent_core::ToolDefinition& definition = tool->Definition();
      if (definition.name == "run_code") continue;
      if (agent_tools::IsPtcDirectOnlyToolName(definition.name)) continue;
      child_definitions.push_back(definition);
    }
    tools.Add(agent_tools::MakeRunCodeTool(request.workspace, std::move(child_names), cancel,
                                           &ptc_turn_deadline_ms, run_code_artifact, nullptr,
                                           ptc_store, std::move(script_roots)));
    if (agent_core::Tool* run_code = tools.Find("run_code")) {
      agent_tools::SetRunCodeChildSchemas(*run_code, child_definitions);
    }
  }
  // Built once the Turn's tools are known: the PTC section names this Turn's built-in children.
  prompt_options.ptc_section = ptc_prompt_section;
  prompt_options.history_search = has_archive;
  context.system_prompt = ac::BuildSystemPrompt(prompt_options);

  // Assembly: system-prompt contributions append to the identity prompt, and
  // each reminder provider adds one `<system-reminder>` block ahead of the prompt.
  const bool lightweight_root = IsLightweightRootSession(session);
  const std::string extension_prompt = extensions.SystemPrompt(turn_ctx);
  if (!extension_prompt.empty()) {
    context.system_prompt += (context.system_prompt.empty() ? "" : "\n\n") + extension_prompt;
  }
  if (frozen) {
    // The system prompt is frozen with the window: its first Turn sets it, later Turns send it.
    if (window_started) {
      frozen->system_prompt = context.system_prompt;
    } else {
      context.system_prompt = frozen->system_prompt;
    }
    prefix_windows_.Store(session.session_id, *frozen);
  }
  if (!lightweight_root) {
    std::size_t prompt_index = context.messages.size() - 1;
    for (const agent_extension::Reminder& reminder : extensions.Reminders(turn_ctx)) {
      context.messages.insert(context.messages.begin() + static_cast<std::ptrdiff_t>(prompt_index),
                              ar::UserMessage{reminder.content, ar::NowMillis()});
      ++prompt_index;
    }
  }
  if (!window_notice.empty()) {
    // Appended after this Turn's prompt and kept out of the persisted history like the reminders.
    // It states the complete deviation of this Turn, so no earlier notice is needed.
    context.messages.push_back(ar::UserMessage{window_notice, ar::NowMillis()});
  }

  ac::TurnOptions turn_options;
  turn_options.max_steps = request.max_steps;
  turn_options.cancel = cancel;
  turn_options.session_id = session.session_id;
  turn_options.cwd = request.workspace;
  turn_options.hooks = &hooks;
  turn_options.extensions = &extensions;
  const std::int64_t window = model.context_window;
  turn_options.resolve_output_budget = [model, window, configured_max_tokens](
                                           const ar::Context& call_context) {
    const context_manager::CallBudget budget = context_manager::ResolveCallBudget(
        call_context, model, window, configured_max_tokens, context_manager::Defaults());
    return ac::CallOutputBudget{budget.max_tokens, budget.disable_reasoning};
  };
  turn_options.turn_id = outcome.ids.turn_id;
  turn_options.take_steering = request.take_steering;
  turn_options.ptc_hidden_tools = ptc_hidden_children;
  for (agent_core::Tool* tool : deferred_tools) {
    turn_options.deferred_tools.insert(tool->Definition().name);
  }
  if (!deferred_tools.empty()) {
    turn_options.resolve_gateway = [deferred_tools](const agent_runtime::ToolCallBlock& call)
        -> std::optional<agent_runtime::ToolCallBlock> {
      if (call.name != "mcp_invoke") return std::nullopt;
      std::string error;
      const std::optional<agent_tools::McpInvokeTarget> target =
          agent_tools::ResolveMcpInvoke(call.arguments, deferred_tools, error);
      if (!target) return std::nullopt;
      return agent_runtime::ToolCallBlock{call.id, target->name, target->arguments};
    };
  }
  // run_code admission is covered by PTC's policy; the host gate still authorizes
  // each child tool through the ordinary lifecycle callback.
  if (request.authorize) {
    const auto authorize = request.authorize;
    turn_options.authorize = [authorize, ptc_enabled](
                                 const agent_core::ToolDefinition& definition,
                                 const nlohmann::json& arguments, std::string& deny_reason) {
      if (ptc_enabled && definition.name == "run_code") return true;
      return authorize(definition, arguments, deny_reason);
    };
  }
  if (request.timeout_ms) {
    ptc_turn_deadline_ms = ar::NowMillis() + *request.timeout_ms;
    turn_options.deadline_ms = ptc_turn_deadline_ms;
  }

  if (lightweight_root) context.system_prompt = kLightweightSystemPrompt;
  ac::ToolRegistry no_tools;
  const ac::ToolRegistry& turn_tools = lightweight_root ? no_tools : tools;
  ac::TurnResult turn =
      ac::RunTurn(*provider, model, context, turn_tools, events, turn_options);
  // Thread Goal continuation (upstream continuation.ts): every Turn settles its tokens to the
  // Session's goal, and an active goal starts another Turn of this Run with the same Session and
  // history, until the goal stops or the Run reaches its Turn limit. The hidden continuation
  // message stays in the history like upstream's internal-context steering. A goal that completes
  // or reaches its budget ends the Run with one hidden closing Turn (upstream final reply / budget
  // summary): its tool calls are refused, its tokens are settled, and nothing follows it.
  std::optional<goal_turn::GoalRun> goal_run;
  if (goal.enabled() && !lightweight_root) {
    goal_turn::GoalRun run;
    ac::TurnResult last = turn;
    int turns = 1;
    while (goal.Settle(last, turns, run)) {
      if (!last.final_text.empty()) {
        store_.AppendDisplay(session, "assistant", last.final_text, error);
      }
      context.messages.push_back(
          ar::UserMessage{goal_turn::ContinuationMessage(run.objective), ar::NowMillis()});
      last = ac::RunTurn(*provider, model, context, turn_tools, events, turn_options);
      ++turns;
      turn = goal_turn::Combine(turn, last);
    }
    if (run.closing) {
      if (!last.final_text.empty()) {
        store_.AppendDisplay(session, "assistant", last.final_text, error);
      }
      context.messages.push_back(ar::UserMessage{run.closing->message, ar::NowMillis()});
      ac::TurnOptions closing_options = turn_options;
      const std::string refusal = run.closing->refusal;
      closing_options.authorize = [refusal](const ac::ToolDefinition&, const nlohmann::json&,
                                            std::string& deny_reason) {
        deny_reason = refusal;
        return false;
      };
      last = ac::RunTurn(*provider, model, context, turn_tools, events, closing_options);
      ++turns;
      turn = goal_turn::Combine(turn, last);
      goal.SettleClosing(last, turns, run);
    }
    if (!run.goal_id.empty()) {
      goal_run = run;
      const std::string notice = goal_turn::StopNotice(run, goal.turn_limit());
      if (!notice.empty() && events.on_warning) events.on_warning(notice);
    }
  }
  // The Turn ended: the segment profile looks at the history it left (spec 11.1).
  if (segment_ && segment_route) {
    agent_modules::segment_compaction::SegmentCall ended;
    ended.session_id = session.session_id;
    ended.turn_id = outcome.ids.turn_id;
    ended.context = &context;
    ended.route = *segment_route;
    ended.turn_completed = turn.status == ac::TurnStatus::kSucceeded;
    segment_->EndTurn(ended);
  }

  // --- Persist ---------------------------------------------------------------
  // Turn-local reminders are runtime input, not conversation history.
  std::vector<ar::Message> produced;
  if (!replacements.empty()) {
    // The replaced history is the ledger now: keep everything but the turn-local reminders.
    for (const ar::Message& message : context.messages) {
      if (const auto* user = std::get_if<ar::UserMessage>(&message)) {
        if (user->text.rfind("<system-reminder>", 0) == 0) continue;
      }
      produced.push_back(message);
    }
    if (!store_.ReplaceLedger(session, produced, replacements, error)) {
      return finish(Failed(protocol::ExecStatus::kFailed,
                           shared::Error{shared::ErrorCategory::kInternal, "SESSION_WRITE",
                                         error, false}));
    }
    // A committed compaction ends the window: the next Turn freezes a new one.
    prefix_windows_.Reset(session.session_id);
    FreezeCompactionReport(reports, session.session_id, replacements.back().replacement_id,
                           events.on_warning);
  } else {
    for (std::size_t i = initial_messages; i < context.messages.size(); ++i) {
      const ar::Message& message = context.messages[i];
      if (const auto* user = std::get_if<ar::UserMessage>(&message)) {
        if (user->text.rfind("<system-reminder>", 0) == 0) continue;
      }
      produced.push_back(message);
    }
    if (!store_.AppendLedger(session, produced, error)) {
      return finish(Failed(protocol::ExecStatus::kFailed,
                           shared::Error{shared::ErrorCategory::kInternal, "SESSION_WRITE",
                                         error, false}));
    }
  }
  if (!turn.final_text.empty()) {
    store_.AppendDisplay(session, "assistant", turn.final_text, error);
  }

  // The Turn's usage, by the role of its Session: a delegated child is the worker, any other
  // Session the coordinator (upstream token accounting per Session). Best-effort, like the
  // other observation writes: a failed append must not fail a Turn that already ran.
  {
    TurnUsageRecord usage_record;
    usage_record.turn_id = outcome.ids.turn_id;
    usage_record.role =
        session.kind == protocol::SessionKind::kTask ? "worker" : "coordinator";
    usage_record.model = outcome.model_reference;
    usage_record.usage = turn.usage;
    std::string usage_error;
    store_.AppendUsage(session, usage_record, usage_error);
  }

  session.updated_at_ms = ar::NowMillis();
  session.model.provider_id = request.model.provider_id;
  session.model.model_id = request.model.model_id;
  session.model.variant = request.model.variant;
  if (turn.status == ac::TurnStatus::kSucceeded) {
    session.status = protocol::SessionStatusView::kIdle;
  } else if (turn.status == ac::TurnStatus::kCancelled) {
    session.status = protocol::SessionStatusView::kAbort;
  } else {
    session.status = protocol::SessionStatusView::kError;
  }
  session.activity = protocol::SessionActivityState::kIdle;
  store_.SaveMetadata(session, error);
  outcome.session = session;

  if (!hooks.empty()) {
    hooks.Run(protocol::HookEvent::kMessageComplete, "",
              plugin_hooks::Payload(protocol::HookEvent::kMessageComplete, session.session_id, "",
                                    nlohmann::json(), nlohmann::json(), turn.final_text),
              request.workspace);
    hooks.Run(protocol::HookEvent::kSessionEnd, "",
              plugin_hooks::Payload(protocol::HookEvent::kSessionEnd, session.session_id, "",
                                    nlohmann::json(), nlohmann::json(), ""),
              request.workspace);
  }

  outcome.status = StatusFor(turn);
  outcome.answer = turn.final_text;
  outcome.usage = turn.usage;
  outcome.steps = turn.steps;
  outcome.retries = turn.retries;
  outcome.error = turn.error;
  outcome.goal = goal_run;
  return finish(outcome);
}

}  // namespace mcode::app
