#pragma once

// The delegated-agent runtime: it spawns child Agents of a Session, runs each
// one on its own thread through the host's Turn runner, reports their status,
// stops them (a target cascades to its own children), continues a settled child
// (task_append) and pages their transcripts. Mirrors the delegation surface of
// packages/tui/src/runtime (adapters/delegation-access.ts, delegation.ts): the
// `task` tool of packages/agent-tools/src/desktop/local-task.ts is the entry
// that spawns one, and task_query / task_output / task_stop / task_append read
// the task handle it leaves behind.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "agent-modules/subagent/types.h"

namespace mcode::agent_modules::subagent {

// SUBAGENT_CONFIG_DEFAULTS.maxConcurrentPerSession (packages/config/src/
// subagent-config.ts): child Agents a parent Session may run at once.
constexpr int kDefaultConcurrencyLimit = 4;

// The task error code the reference reports for an admission past the limit
// (SUBAGENT_CONCURRENCY_LIMIT of packages/agent-tools/src/desktop/local-task.ts).
extern const char* const kConcurrencyLimitCode;

// One child run: the Session the host created for it and the briefing it runs.
struct ChildSpec {
  std::string session_id;
  std::string parent_session_id;
  std::string description;
  std::string prompt;
  std::string agent_name;
  // The `model` the task call named ("provider/model"), or empty when it named none.
  std::string requested_model;
};

// How a child run settled. The status is already the reportable one.
struct ChildOutcome {
  AgentStatus status = AgentStatus::kFailed;
  std::string error_message;
  std::string final_text;
};

// The host supplies everything that touches persistence or a model.
struct Runner {
  // Creates the child Session after `parent_session_id` and returns its id, or
  // an empty id and the reason it could not be created.
  std::function<std::string(const std::string& parent_session_id, const std::string& title,
                            const std::string& agent_name, std::string& error)>
      create_session;
  // Runs the child Turn to completion. Called on the child's own thread.
  std::function<ChildOutcome(const ChildSpec& spec)> run;
  // Requests that the host abort a Session. True means the request was accepted;
  // the Turn may take longer to settle.
  std::function<bool(const std::string& session_id)> cancel;
  // Delivers text into a child's running Turn. Returns the Turn id it joined, or
  // an empty id when the child has no running Turn to receive it.
  std::function<std::string(const std::string& session_id, const std::string& text)> steer;
  // The host's live status for a Session it is driving, when it has one: a child
  // whose Turn is blocked on a permission decision reads as waiting there.
  std::function<std::optional<AgentStatus>(const std::string& session_id)> live_status;
};

// The handle `task` returns and task_query / task_output / task_stop address.
struct TaskHandle {
  std::string task_id;
  std::string session_id;
  std::string parent_session_id;
  std::string description;
  std::string agent_name;
  AgentStatus status = AgentStatus::kUnknown;
  std::string error_message;
};

class DelegationRuntime {
 public:
  explicit DelegationRuntime(Runner runner);
  ~DelegationRuntime();

  DelegationRuntime(const DelegationRuntime&) = delete;
  DelegationRuntime& operator=(const DelegationRuntime&) = delete;

  // Launches one child Agent and returns its Session id. The run continues in
  // the background; `error_code` (optional) carries SUBAGENT_CONCURRENCY_LIMIT or
  // TASK_SPAWN_FAILED when the id is empty. `requested_model` (optional) is the
  // task call's `model`, handed to the host through ChildSpec.
  std::string Spawn(const std::string& parent_session_id, const std::string& description,
                    const std::string& prompt, const std::string& agent_name, std::string& error,
                    std::string* error_code = nullptr, const std::string& requested_model = "");

  // Continues a child with `text`. An idle child starts a new Turn under a new
  // task id; a running child joins the Turn in flight. `mode` is "activated" or
  // "steered", matching the reference's admission acknowledgement.
  bool Append(const std::string& session_id, const std::string& text, std::string& mode,
              std::string& task_id, std::string& error);

  // The member record of `session_id`, when this process spawned it.
  std::optional<Member> Find(const std::string& session_id) const;
  AgentStatus Status(const std::string& session_id) const;
  // The child's last answer, once its run settled.
  std::string FinalText(const std::string& session_id) const;

  // Members this process spawned below `root_session_id`, in spawn order.
  std::vector<Member> MembersUnder(const std::string& root_session_id) const;

  // Task handles of the children `owner_session_id` spawned.
  std::vector<TaskHandle> TasksOf(const std::string& owner_session_id) const;
  std::optional<TaskHandle> TaskById(const std::string& task_id) const;
  // The task id `task` reported for `session_id` (a continued child has a new one).
  std::string TaskIdOf(const std::string& session_id) const;

  // Reads the child's output after `offset` bytes. `done` is false while the
  // child's Turn is still running, so a caller can wait for new output.
  bool ReadOutput(const std::string& task_id, std::size_t offset, std::size_t limit_bytes,
                  std::string& content, std::size_t& next_offset, bool& done,
                  std::string& error) const;

  // How many child Agents one parent Session may run at once
  // (subagent.maxConcurrentPerSession).
  void SetConcurrencyLimit(int limit);
  int ConcurrencyLimit() const;
  // Children of `parent_session_id` that hold a slot right now.
  int ActiveChildrenOf(const std::string& parent_session_id) const;

  // Stops the whole tree of `root_session_id`, or only `target` and everything
  // below it, and reports what the stop did.
  StopReceipt Stop(const std::string& root_session_id, const std::optional<std::string>& target);

  // Waits until the child's run settles; false when it is still running.
  bool WaitFor(const std::string& session_id, std::int64_t timeout_ms) const;

  // Called with the root Session id whenever a member's status changes.
  void SetObserver(std::function<void(const std::string& root_session_id)> observer);

 private:
  struct Record;

  std::shared_ptr<Record> RecordOf(const std::string& session_id) const;
  std::string RootOf(const std::string& session_id) const;
  AgentStatus StatusOf(const Record& record) const;
  void Notify(const std::string& root_session_id) const;
  void RunChild(const std::shared_ptr<Record>& record);

  Runner runner_;
  mutable std::mutex mutex_;
  std::map<std::string, std::shared_ptr<Record>> members_;
  std::vector<std::string> order_;  // spawn order, oldest first
  std::function<void(const std::string&)> observer_;
  int concurrency_limit_ = kDefaultConcurrencyLimit;
};

}  // namespace mcode::agent_modules::subagent
