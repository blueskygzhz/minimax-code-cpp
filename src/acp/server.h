#pragma once

// ACP agent server: one client connection over stdio, several Sessions backed
// by the local Session store, one blocking Turn per `session/prompt`. Mirrors
// packages/tui/src/acp (agent.ts, extensions.ts, updates.ts, interactions.ts,
// side-question.ts) plus the extension surface packages/code-acp advertises.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "acp/json_rpc.h"
#include "agent-modules/bunny/assignment_queue.h"
#include "agent-modules/bunny/assignment_report.h"
#include "agent-modules/bunny/assignment_store.h"
#include "agent-modules/goal/store.h"
#include "agent-modules/subagent/runtime.h"
#include "agent-modules/subagent/types.h"
#include "config/config.h"
#include "local-runtime-v2/session_store.h"
#include "local-runtime-v2/turn_service.h"
#include "protocol/local.h"

namespace mcode::acp {

struct ServerOptions {
  std::string version = "0.0.0";
  std::string profile_label = "default";
  // Set when `--profile <name>` was passed; terminal auth methods then carry
  // `--profile <name>` (packages/code-acp `buildBootstrapInitializeResponse`).
  std::string explicit_profile;
  // `threadGoal: false` in config.yaml disables the goal extensions.
  bool goals_enabled = true;
  // Identity-prompt overrides, mirrored from `mcode acp --system-prompt*`.
  std::string system_prompt;
  std::string append_system_prompt;
  // Test seam: replaces the transport-backed model provider of every Turn.
  app::TurnService::ProviderFactory provider_factory;
};

// One queued message (`mcode/session/queue/*`).
struct QueuedItem {
  std::string item_id;
  std::string session_id;
  std::string status = "queued";
  std::string content;
  std::int64_t created_at = 0;
};

// An MCP server the client passed in `session/new` (ACP `McpServer`), before it
// is turned into a runtime server config. Mirrors `mapClientMcpServers`.
struct ClientMcpServer {
  std::string name;
  std::string type = "stdio";  // "stdio", "http" or "sse"
  std::string command;
  std::vector<std::string> args;
  std::map<std::string, std::string> env;
  std::string url;
  std::map<std::string, std::string> headers;
};

class Server {
 public:
  Server(config::Config config, app::SessionStore& store, ServerOptions options);
  // Joins the assignment runs still in flight (Serve joins them as well, when it ends).
  ~Server();

  // Serves until the client closes stdin or `cancel` fires. Returns 0 normally.
  int Serve(std::istream& in, std::ostream& out, const std::atomic<bool>* cancel);

  // The host's Session factory for bunny assignments. Each call creates a task Session under the
  // assigner through the same path as the delegation runtime (CreateDelegatedSession), so the id it
  // returns is a Session SessionStore can load. Failures come back as an empty id with `error` set.
  // The factory captures this Server, so it must not outlive it.
  agent_modules::bunny::AssignmentStore::CreateSessionFn AssignmentSessionFactory();

 private:
  struct SessionState {
    std::string session_id;
    std::filesystem::path cwd;
    protocol::PermissionMode permission = protocol::PermissionMode::kSmart;
    protocol::ContextMode context_mode = protocol::ContextMode::kStandard;
    protocol::PromptMode prompt_mode = protocol::PromptMode::kTui;
    std::string model;
    std::string effort;
    bool plan_mode = false;
    bool closed = false;
    std::atomic<bool> cancel{false};
    std::map<std::string, bool> always_allowed;  // tool name -> allowed forever

    // MCP servers the client gave this Session; overlaid on config.yaml servers.
    std::vector<ClientMcpServer> mcp_servers;

    // Prompt bookkeeping (`mcode/session/steer`, queue steering). A prompt Turn
    // is admitted under state_mutex, which is also where prompt_running is set.
    mutable std::mutex state_mutex;
    std::condition_variable state_changed;
    bool prompt_running = false;
    bool prompt_stopping = false;
    std::string active_turn_id;   // cleared when the prompt settles
    std::string started_turn_id;  // kept until the next admission
    std::string activation_error;  // why a queue item could not start a Turn
    std::vector<std::string> steering;
    std::vector<QueuedItem> queue;
    // Tool approvals this Session is blocked on: a delegated member waiting for
    // one reports `waiting` with a permission reason, as the reference does.
    std::atomic<int> pending_permissions{0};
  };

  // --- dispatch -------------------------------------------------------------
  nlohmann::json HandleRequest(const std::string& method, const nlohmann::json& params);
  void HandleNotification(const std::string& method, const nlohmann::json& params);

  // --- core methods ---------------------------------------------------------
  nlohmann::json Initialize(const nlohmann::json& params);
  static nlohmann::json AuthMethods(const std::string& explicit_profile);
  nlohmann::json Authenticate(const nlohmann::json& params);
  nlohmann::json SessionNew(const nlohmann::json& params);
  nlohmann::json SessionLoad(const nlohmann::json& params, bool replay);
  nlohmann::json SessionFork(const nlohmann::json& params);
  nlohmann::json SessionList(const nlohmann::json& params);
  nlohmann::json SessionClose(const nlohmann::json& params);
  nlohmann::json SessionSetMode(const nlohmann::json& params);
  nlohmann::json SessionSetModel(const nlohmann::json& params);
  nlohmann::json SessionSetConfigOption(const nlohmann::json& params);
  // `session/prompt` is answered from its own thread so that steering requests
  // arriving during the Turn are served. Validation and admission happen here.
  void StartPrompt(const nlohmann::json& id, const nlohmann::json& params);

  // --- extension methods ----------------------------------------------------
  nlohmann::json Activate(const nlohmann::json& params);
  nlohmann::json Steer(const nlohmann::json& params);
  nlohmann::json QueueList(const nlohmann::json& params);
  nlohmann::json QueueEnqueue(const nlohmann::json& params);
  nlohmann::json QueueUpdate(const nlohmann::json& params);
  nlohmann::json QueueDelete(const nlohmann::json& params);
  nlohmann::json QueueSteer(const nlohmann::json& params);
  nlohmann::json GoalGet(const nlohmann::json& params);
  nlohmann::json GoalCreate(const nlohmann::json& params);
  nlohmann::json GoalPatch(const nlohmann::json& params);
  nlohmann::json GoalClear(const nlohmann::json& params);
  nlohmann::json SideQuestion(const nlohmann::json& params);
  nlohmann::json DelegationGet(const nlohmann::json& params);
  nlohmann::json DelegationStop(const nlohmann::json& params);
  nlohmann::json DelegationMessage(const nlohmann::json& params);
  nlohmann::json DelegationTranscript(const nlohmann::json& params);

  // --- assignments ----------------------------------------------------------
  // `mcode/assignment/dispatch` through assignments_ (the slot queue); `mcode/assignment/list` over
  // assignment_store_.
  nlohmann::json AssignmentDispatch(const nlohmann::json& params);
  nlohmann::json AssignmentList(const nlohmann::json& params);
  // The queue's start hook: starts a thread that runs the task's Turn. Never runs the Turn itself,
  // since the queue calls it while its mutex is held. Before Serve has started, the start is kept
  // and launched by EnableAssignmentRuns.
  void StartAssignmentRun(const agent_modules::bunny::AssignmentRecord& started);
  void EnableAssignmentRuns();
  // Body of an assignment's thread: runs the task Session's Turn, moves the task to completed or
  // failed through assignments_->FinishRun (which frees its slot, may start the next queued task and
  // retries a failed write), then hands the final answer to assignment_reports_ with retries.
  void RunAssignment(agent_modules::bunny::AssignmentRecord record);
  // Called with +1 when a permission request starts blocking a Session and -1 when it is answered.
  // It moves the task whose run lives in that Session: running -> waiting_approval on the 0->1 edge
  // of pending_permissions, waiting_approval -> running on the 1->0 edge. It changes the counter
  // itself, under permission_mutex_, and never throws: a failed move is a warning.
  void PermissionPendingChanged(SessionState& session, int delta);
  // Waits until no assignment thread is left, including the ones a finishing run started.
  void JoinAssignmentRuns();
  // The DeliverFn of assignment_reports_: appends the combined report to the coordinator's ledger.
  bool DeliverAssignmentReport(const std::string& assigner_session_id,
                               const std::string& combined_text);

  // --- helpers --------------------------------------------------------------
  std::shared_ptr<SessionState> FindSession(const nlohmann::json& params);
  std::shared_ptr<SessionState> SessionStateFor(const protocol::SessionMetadata& metadata);
  nlohmann::json ControlState(const SessionState& session);
  nlohmann::json ModesState(const SessionState& session) const;
  nlohmann::json ModelsState(const SessionState& session) const;
  nlohmann::json ConfigOptions(const SessionState& session) const;
  nlohmann::json GoalJson(const agent_modules::goal::Goal& goal) const;
  nlohmann::json QueuedJson(const QueuedItem& item) const;
  std::vector<nlohmann::json> QueueSnapshot(const SessionState& session) const;

  // Queued messages survive a server restart, like the reference runtime.
  std::filesystem::path QueueFile(const std::string& session_id) const;
  void LoadQueue(SessionState& session) const;
  bool SaveQueue(const SessionState& session) const;

  // Session roots for delegation: the topmost parent of `session_id`.
  std::string RootSessionId(const std::string& session_id) const;

  // --- delegated agents -----------------------------------------------------
  // The runtime behind the `task` tool and `mcode/session/delegation/*`.
  void StartDelegation();
  // Creates the child Session of a spawned agent and attaches it to this process.
  std::string CreateDelegatedSession(const std::string& parent_session_id,
                                     const std::string& title, const std::string& agent_name,
                                     std::string& error);
  // Runs one child agent's Turn on the caller's (child) thread.
  agent_modules::subagent::ChildOutcome RunDelegatedTurn(
      const agent_modules::subagent::ChildSpec& spec);
  // Sets the child's model to task model > config subagentModel (worker role) > the parent's
  // model, and records the choice in the child's Session metadata before its Turn runs.
  void ApplyChildModel(const agent_modules::subagent::ChildSpec& spec, SessionState& child);
  // Token totals of `root_session_id`'s delegation tree, from each Session's usage.jsonl.
  agent_modules::subagent::DelegationTokens DelegationTokensOf(
      const std::string& root_session_id) const;
  // The host's live status for a Session whose Turn this process is running.
  std::optional<agent_modules::subagent::AgentStatus> LiveDelegationStatus(
      const std::string& session_id) const;
  // Members of `root_session_id`'s delegation tree: spawned children first, then
  // children that only exist on disk.
  std::vector<agent_modules::subagent::Member> DelegationMembers(const std::string& root_session_id,
                                                                 std::string& error) const;
  nlohmann::json DelegationSnapshot(const std::string& root_session_id) const;
  // Fails unless `target_session_id` is a member of this root's tree.
  std::string RequireDelegatedAgent(const std::string& session_id,
                                    const std::string& target_session_id);
  void NotifyDelegationUpdate(const std::string& root_session_id);

  bool RequestPermission(const std::shared_ptr<SessionState>& session, const std::string& tool_name,
                         const std::string& tool_description, const nlohmann::json& input,
                         const std::string& reason, std::string& denial);

  // Prompt Turns. AdmitPrompt returns false while another Turn holds the Session.
  // Every admitted Turn is released by ReleasePrompt, before its response is sent.
  bool AdmitPrompt(SessionState& session);
  void ReleasePrompt(SessionState& session);
  void RunPromptAndRespond(nlohmann::json id, std::shared_ptr<SessionState> session,
                           std::string prompt);
  // `queue/steer` on an idle Session: the item's content starts a prompt Turn.
  // RunActivatedPrompt runs on a prompt thread and puts the item back at the
  // head of the queue if no Turn began; WaitForActivatedTurn returns the new
  // Turn id, or throws the reason no Turn began.
  void RunActivatedPrompt(std::shared_ptr<SessionState> session, QueuedItem item);
  std::string WaitForActivatedTurn(const std::shared_ptr<SessionState>& session);

  // Runs one Turn for `session`, streaming its updates.
  app::RunOutcome RunOnce(const std::shared_ptr<SessionState>& session, const std::string& prompt,
                          const std::string& session_id);

  void SendUpdate(const std::string& session_id, const nlohmann::json& update) const;
  void NotifyExtension(const std::string& method, const nlohmann::json& params) const;

  config::Config config_;
  app::SessionStore& store_;
  ServerOptions options_;

  mutable std::mutex mutex_;
  std::map<std::string, std::shared_ptr<SessionState>> sessions_;
  std::unique_ptr<Connection> connection_;
  std::mutex worker_mutex_;
  std::string active_initialize_ = "pending";
  std::deque<nlohmann::json> requests_;
  std::condition_variable request_ready_;
  bool stopping_ = false;
  // Prompt threads, started by the request worker and joined when Serve ends.
  std::vector<std::thread> prompt_threads_;

  bool extension_notifications_ = false;
  std::unique_ptr<agent_modules::goal::Store> goals_;
  std::unique_ptr<agent_modules::subagent::DelegationRuntime> delegation_;
  // Assignments under <dataDir>/bunny/assignments; their task Sessions come from
  // AssignmentSessionFactory(). Dispatch goes through assignments_ (the concurrency slots of
  // `assignmentConcurrency`); list reads the store. assignments_ holds a reference to the store, so
  // it is declared after it and destroyed first.
  std::unique_ptr<agent_modules::bunny::AssignmentStore> assignment_store_;
  std::unique_ptr<agent_modules::bunny::AssignmentQueue> assignments_;
  // Reports of finished assignments, delivered into the coordinators' ledgers. It refers to
  // assignment_store_, so it is declared after it and destroyed before it.
  std::unique_ptr<agent_modules::bunny::AssignmentReportService> assignment_reports_;
  // Assignment threads. runs_mutex_ is taken only to change these fields, never while a Turn runs,
  // and it is taken after the queue's mutex, never before it. Starts made before Serve are kept in
  // deferred_runs_ until Serve has its connection.
  std::mutex runs_mutex_;
  bool runs_enabled_ = false;
  std::vector<agent_modules::bunny::AssignmentRecord> deferred_runs_;
  std::vector<std::thread> run_threads_;
  // Permission waits of assignments. assignment_run_sessions_ maps the Session of each live
  // assignment run to its assignment id (RunAssignment adds and removes it). permission_mutex_
  // guards it, and serializes every change of a Session's pending_permissions with the move that
  // change calls for, so the moves reach the queue in the order the changes happened. It is taken
  // before the queue's mutex, never after it, and never while a session's state_mutex is held.
  std::mutex permission_mutex_;
  std::map<std::string, std::string> assignment_run_sessions_;
};

// True unless `<data_dir>/config.yaml` sets `threadGoal: false`
// (packages/code-acp `readThreadGoalEnabledFromConfig`).
bool ReadThreadGoalEnabled(const std::filesystem::path& data_dir);

}  // namespace mcode::acp
