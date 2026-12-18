#pragma once

// Application service behind one `mcode exec` Run: resolve the Session, build
// the model, tools, permission gate and hooks, run the turn, persist the
// result and map failures onto the ExecResult status. Mirrors the session and
// turn services of packages/local-runtime-v2/src/application.

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "agent-modules/background-task/manager.h"
#include "agent-modules/plugin-hooks/coordinator.h"
#include "agent-modules/segment-compaction/coordinator.h"
#include "agent-modules/subagent/runtime.h"
#include "agent-core/turn_runner.h"
#include "agent-runtime/model_resolver.h"
#include "agent-runtime/provider.h"
#include "config/config.h"
#include "local-runtime-v2/goal_turn.h"
#include "local-runtime-v2/prefix_window.h"
#include "local-runtime-v2/session_store.h"
#include "protocol/local.h"
#include "shared/error.h"

namespace mcode::agent_modules::bunny {
class AssignmentQueue;
}

namespace mcode::app {

// A Session command that runs no Turn: a user's context reset, a manual /compact, and the idle
// trace the host polls. The reference exposes the first two as TUI slash commands that call
// `runtime.requestCompaction(sessionId, agentName, instructions?, reason?)` — `/compact`
// (packages/tui/src/tui/commands/catalog.ts) and Bunny's `/new-bunny`
// (packages/tui/src/tui/features/bunny/context-reset.ts, reason `bunny_user_reset`). Its idle trace
// is a timer inside the runtime (segment/idle-trace.ts scheduleIdleTrace); this port keeps no
// timer, so the host asks the profile instead.
enum class SessionCommand { kPrompt, kCompact, kResetContext, kCheckIdle };

struct TurnRequest {
  std::string prompt;
  std::optional<std::string> session_id;
  bool continue_session = false;
  agent_runtime::ModelReference model;
  std::string effort;
  protocol::PermissionMode permission = protocol::PermissionMode::kSmart;
  protocol::ContextMode context_mode = protocol::ContextMode::kStandard;
  protocol::PromptMode prompt_mode = protocol::PromptMode::kTui;
  std::optional<bool> ptc_enabled;
  std::optional<std::int64_t> timeout_ms;
  int max_steps = 50;
  std::int64_t max_tokens = 0;
  std::optional<std::string> system_prompt;
  std::string append_system_prompt;
  std::filesystem::path workspace;
  // Optional, explicit project root for hierarchical AGENTS.md/CLAUDE.md loading.
  std::optional<std::filesystem::path> project_root;
  // Called once the Run's ids and Session are known, before the first model
  // call, so a streaming host can emit its start events early.
  std::function<void(const protocol::RunIds&, bool resumed)> on_started;
  // Called before each model call; returned texts join the Turn as user input.
  std::function<std::vector<std::string>()> take_steering;
  // Overrides the built-in permission gate. ACP uses it to ask the client
  // instead of failing closed on an ASK decision.
  std::function<bool(const agent_core::ToolDefinition&, const nlohmann::json&, std::string&)>
      authorize;
  // MCP servers for this Run only, overlaid on config.yaml: a server with the
  // same name replaces the configured one. ACP sets them per Session.
  std::vector<config::McpServerConfig> session_mcp_servers;
  // The segment context profile (spec 10, 11) for this Run's Session. Off by default: the
  // built-in compaction then decides alone.
  bool segment_profile = false;
  // SessionCommand: `kPrompt` runs a Turn; the others run one Session command and no Turn
  // (`RunSessionCommand`).
  SessionCommand command = SessionCommand::kPrompt;
  // kCheckIdle: how long the host polls the profile for an idle trace (0 = one check).
  std::int64_t idle_timeout_ms = 0;
  // The profile's trace, metric and idle events, as the reference traces them (bunny.compaction,
  // bunny.emergency, bunny.idle, bunny_emergency_rebuild_total).
  std::function<void(const agent_modules::segment_compaction::SegmentTraceEvent&)> on_segment_trace;
  std::function<void(const agent_modules::segment_compaction::SegmentMetricEvent&)> on_segment_metric;
  std::function<void(const agent_modules::segment_compaction::SegmentIdleEvent&)> on_segment_idle;
  // Overrides the profile's lines and switches (tests shorten the idle threshold).
  std::optional<agent_modules::segment_compaction::CoordinatorOptions> segment_options;
  // Hosts that own a delegation runtime project the `task` tool from it: a model
  // can then spawn a child Agent whose Turn this service runs.
  agent_modules::subagent::DelegationRuntime* subagent = nullptr;
  // The host's assignment queue (the one `mcode/assignment/dispatch` dispatches through). Set, an
  // ordinary conversation Session's Turn is offered `assignment_create` (assignment_tool.h); a task
  // Session's Turn never is. Null where the host has no assignments, such as `mcode exec`.
  agent_modules::bunny::AssignmentQueue* assignments = nullptr;
  // The threadGoal switch of config.yaml. On, the goal tools are offered even to a Session without
  // a goal; off, the Session's own goal (if any) still applies. See local-runtime-v2/goal_turn.h.
  bool thread_goal = false;
  // Turns one Run may start for its goal, the first included (goal_turn::kDefaultTurnLimit).
  int goal_turn_limit = goal_turn::kDefaultTurnLimit;
};

struct RunOutcome {
  protocol::ExecStatus status = protocol::ExecStatus::kFailed;
  std::string answer;
  shared::Error error;
  protocol::SessionMetadata session;
  protocol::RunIds ids;
  agent_runtime::Usage usage;
  int steps = 0;
  int retries = 0;
  std::int64_t duration_ms = 0;
  bool resumed = false;
  std::string model_reference;
  // The Session's goal when the goal machinery was in effect and the Session has a goal.
  std::optional<goal_turn::GoalRun> goal;
};

class TurnService {
 public:
  using ProviderFactory =
      std::function<std::unique_ptr<agent_runtime::Provider>(agent_runtime::Api api)>;

  TurnService(config::Config config, SessionStore& store);
  ~TurnService();

  // Overrides the transport-backed provider factory; tests inject a scripted
  // provider here.
  void SetProviderFactory(ProviderFactory factory) { provider_factory_ = std::move(factory); }

  RunOutcome Run(const TurnRequest& request, const agent_core::TurnEvents& events,
                 const std::atomic<bool>* cancel);

  // Runs one Session command (context reset, manual compaction, idle check) for the Session of
  // `request`: no Turn, no model prompt. A command that needs the profile fails when it is off.
  RunOutcome RunSessionCommand(const TurnRequest& request, const agent_core::TurnEvents& events,
                               const std::atomic<bool>* cancel);

 private:
  // The profile's sinks, swappable per request: the coordinator outlives a Run, and a host that
  // hands in new sinks for a later Run must be heard (a background rebuild reads them too).
  struct SegmentSinks {
    std::function<void(const agent_modules::segment_compaction::SegmentTraceEvent&)> trace;
    std::function<void(const agent_modules::segment_compaction::SegmentMetricEvent&)> metric;
    std::function<void(const agent_modules::segment_compaction::SegmentIdleEvent&)> idle;
  };
  void UpdateSegmentSinks(const TurnRequest& request);
  // The coordinator of this process, created on first use with the request's lines and switches.
  std::shared_ptr<agent_modules::segment_compaction::SegmentCompactionCoordinator> Segment(
      const TurnRequest& request);
  config::Config config_;
  SessionStore& store_;
  ProviderFactory provider_factory_;
  std::unique_ptr<agent_runtime::HttpTransport> transport_;
  std::shared_ptr<agent_modules::background_task::Manager> background_;
  // Segment profile state of this process: background rebuilds span the Runs of one TurnService.
  std::shared_ptr<agent_modules::segment_compaction::SegmentCompactionCoordinator> segment_;
  std::shared_ptr<const SegmentSinks> segment_sinks_ =
      std::make_shared<const SegmentSinks>();
  // Prefix windows of the Sessions of this process (P15); reset by a committed compaction.
  PrefixWindowRegistry prefix_windows_;
};

}  // namespace mcode::app
