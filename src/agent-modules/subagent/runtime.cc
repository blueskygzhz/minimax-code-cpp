#include "agent-modules/subagent/runtime.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <utility>

#include "agent-runtime/types.h"
#include "shared/uuid.h"

namespace mcode::agent_modules::subagent {
namespace {

// Maximum wait for child Turns to settle after an accepted cancellation.
constexpr std::int64_t kStopWaitMs = 2000;

std::string NewTaskId() { return "task_" + shared::NewUuid(); }

}  // namespace

const char* const kConcurrencyLimitCode = "SUBAGENT_CONCURRENCY_LIMIT";

struct DelegationRuntime::Record {
  Member member;
  // The task handle `task` returned; a continued child gets a fresh one.
  std::string task_id;
  // The briefing the child runs. Not part of the reported member.
  std::string prompt;
  // The task call's model, handed to the host with every run of this child.
  std::string requested_model;
  std::string final_text;
  mutable std::mutex mutex;
  mutable std::condition_variable settled;
  bool done = false;
  bool stop_requested = false;
  std::thread thread;

  ~Record() {
    if (thread.joinable()) thread.join();
  }
};

DelegationRuntime::DelegationRuntime(Runner runner) : runner_(std::move(runner)) {}

DelegationRuntime::~DelegationRuntime() {
  std::vector<std::shared_ptr<Record>> records;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    // A settling run reports through the observer, which is a host callback: it
    // must not fire once this object is on its way out.
    observer_ = nullptr;
    for (const auto& entry : members_) records.push_back(entry.second);
  }
  for (const std::shared_ptr<Record>& record : records) {
    if (runner_.cancel) runner_.cancel(record->member.session_id);
  }
  for (const std::shared_ptr<Record>& record : records) {
    std::unique_lock<std::mutex> lock(record->mutex);
    record->settled.wait_for(lock, std::chrono::milliseconds(kStopWaitMs),
                             [&record] { return record->done; });
  }
  // The threads are joined before any member of this object goes away; a child
  // still inside its run keeps reading `runner_`.
  for (const std::shared_ptr<Record>& record : records) {
    if (record->thread.joinable()) record->thread.join();
  }
}

void DelegationRuntime::SetObserver(std::function<void(const std::string&)> observer) {
  std::lock_guard<std::mutex> lock(mutex_);
  observer_ = std::move(observer);
}

void DelegationRuntime::Notify(const std::string& root_session_id) const {
  std::function<void(const std::string&)> observer;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    observer = observer_;
  }
  if (observer) observer(root_session_id);
}

std::shared_ptr<DelegationRuntime::Record> DelegationRuntime::RecordOf(
    const std::string& session_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = members_.find(session_id);
  return it == members_.end() ? nullptr : it->second;
}

std::string DelegationRuntime::RootOf(const std::string& session_id) const {
  std::string current = session_id;
  for (int depth = 0; depth < 64; ++depth) {
    std::shared_ptr<Record> record = RecordOf(current);
    if (!record) break;
    if (record->member.parent_session_id.empty()) break;
    current = record->member.parent_session_id;
  }
  return current;
}

AgentStatus DelegationRuntime::StatusOf(const Record& record) const {
  if (runner_.live_status) {
    const std::optional<AgentStatus> live = runner_.live_status(record.member.session_id);
    if (live) return *live;
  }
  std::lock_guard<std::mutex> lock(record.mutex);
  return record.member.status;
}

std::string DelegationRuntime::Spawn(const std::string& parent_session_id,
                                     const std::string& description, const std::string& prompt,
                                     const std::string& agent_name, std::string& error,
                                     std::string* error_code, const std::string& requested_model) {
  auto fail = [&](const char* code, const std::string& message) {
    if (error_code) *error_code = code;
    error = message;
    return std::string();
  };
  if (!runner_.create_session || !runner_.run) {
    return fail("TASK_SPAWN_FAILED", "this host cannot run a delegated agent.");
  }
  // Admission (subagent-concurrency-admission.ts): a parent Session only runs
  // `maxConcurrentPerSession` child Agents at once.
  if (ActiveChildrenOf(parent_session_id) >= ConcurrencyLimit()) {
    return fail(kConcurrencyLimitCode,
                "the parent Session has reached its child-Agent concurrency limit.");
  }
  std::string create_error;
  const std::string session_id =
      runner_.create_session(parent_session_id, description, agent_name, create_error);
  if (session_id.empty()) {
    return fail("TASK_SPAWN_FAILED",
                create_error.empty() ? "the delegated Session could not be created." : create_error);
  }

  auto record = std::make_shared<Record>();
  record->member.session_id = session_id;
  record->member.parent_session_id = parent_session_id;
  record->member.agent_name = agent_name;
  record->member.task = description;
  record->member.status = AgentStatus::kQueued;
  record->member.created_at_ms = agent_runtime::NowMillis();
  record->member.updated_at_ms = record->member.created_at_ms;
  record->prompt = prompt;
  record->requested_model = requested_model;
  record->task_id = NewTaskId();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    members_[session_id] = record;
    order_.push_back(session_id);
  }
  const std::string root = RootOf(session_id);
  record->thread = std::thread(&DelegationRuntime::RunChild, this, record);
  Notify(root);
  return session_id;
}

void DelegationRuntime::RunChild(const std::shared_ptr<Record>& record) {
  ChildSpec spec;
  {
    std::lock_guard<std::mutex> lock(record->mutex);
    spec.session_id = record->member.session_id;
    spec.parent_session_id = record->member.parent_session_id;
    spec.description = record->member.task;
    spec.agent_name = record->member.agent_name;
    spec.prompt = record->prompt;
    spec.requested_model = record->requested_model;
    if (record->stop_requested) {
      record->member.status = AgentStatus::kStopped;
      record->done = true;
      record->settled.notify_all();
      return;
    }
    record->member.status = AgentStatus::kRunning;
    record->member.updated_at_ms = agent_runtime::NowMillis();
  }
  const std::string root = RootOf(record->member.session_id);
  Notify(root);

  const ChildOutcome outcome = runner_.run(spec);

  {
    std::lock_guard<std::mutex> lock(record->mutex);
    record->member.status =
        record->stop_requested && IsActiveStatus(outcome.status) ? AgentStatus::kStopped
                                                                 : outcome.status;
    record->member.error_message = outcome.error_message;
    record->final_text = outcome.final_text;
    record->member.updated_at_ms = agent_runtime::NowMillis();
    record->done = true;
    record->settled.notify_all();
  }
  Notify(root);
}

std::optional<Member> DelegationRuntime::Find(const std::string& session_id) const {
  std::shared_ptr<Record> record = RecordOf(session_id);
  if (!record) return std::nullopt;
  Member member;
  {
    std::lock_guard<std::mutex> lock(record->mutex);
    member = record->member;
  }
  member.status = StatusOf(*record);
  return member;
}

AgentStatus DelegationRuntime::Status(const std::string& session_id) const {
  std::shared_ptr<Record> record = RecordOf(session_id);
  if (!record) return AgentStatus::kUnknown;
  return StatusOf(*record);
}

std::string DelegationRuntime::FinalText(const std::string& session_id) const {
  std::shared_ptr<Record> record = RecordOf(session_id);
  if (!record) return "";
  std::lock_guard<std::mutex> lock(record->mutex);
  return record->final_text;
}

std::vector<Member> DelegationRuntime::MembersUnder(const std::string& root_session_id) const {
  std::vector<std::shared_ptr<Record>> records;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const std::string& session_id : order_) {
      auto it = members_.find(session_id);
      if (it != members_.end()) records.push_back(it->second);
    }
  }
  std::vector<Member> out;
  for (const std::shared_ptr<Record>& record : records) {
    if (RootOf(record->member.session_id) != root_session_id) continue;
    Member member;
    {
      std::lock_guard<std::mutex> lock(record->mutex);
      member = record->member;
    }
    member.status = StatusOf(*record);
    out.push_back(std::move(member));
  }
  return out;
}

bool DelegationRuntime::Append(const std::string& session_id, const std::string& text,
                               std::string& mode, std::string& task_id, std::string& error) {
  std::shared_ptr<Record> record = RecordOf(session_id);
  if (!record) {
    error = "Task not found: " + session_id;
    return false;
  }
  // A child that is still inside its Turn takes the text as a steer: it produces
  // one merged answer for that Turn, so no new task is created for it.
  if (IsActiveStatus(StatusOf(*record)) && runner_.steer) {
    const std::string turn_id = runner_.steer(session_id, text);
    if (!turn_id.empty()) {
      std::lock_guard<std::mutex> lock(record->mutex);
      mode = "steered";
      task_id = record->task_id;
      return true;
    }
  }
  {
    std::lock_guard<std::mutex> lock(record->mutex);
    if (!record->done) {
      error = "The delegated agent is shutting down and cannot take new work.";
      return false;
    }
    // An idle child starts a new Turn under a fresh task id.
    record->prompt = text;
    record->task_id = NewTaskId();
    record->final_text.clear();
    record->member.error_message.clear();
    record->member.status = AgentStatus::kQueued;
    record->member.updated_at_ms = agent_runtime::NowMillis();
    record->done = false;
    record->stop_requested = false;
    mode = "activated";
    task_id = record->task_id;
    if (record->thread.joinable()) record->thread.join();
    record->thread = std::thread(&DelegationRuntime::RunChild, this, record);
  }
  Notify(RootOf(session_id));
  return true;
}

std::vector<TaskHandle> DelegationRuntime::TasksOf(const std::string& owner_session_id) const {
  std::vector<std::shared_ptr<Record>> records;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const std::string& session_id : order_) {
      auto it = members_.find(session_id);
      if (it != members_.end()) records.push_back(it->second);
    }
  }
  std::vector<TaskHandle> out;
  for (const std::shared_ptr<Record>& record : records) {
    TaskHandle handle;
    {
      std::lock_guard<std::mutex> lock(record->mutex);
      if (record->member.parent_session_id != owner_session_id) continue;
      handle.task_id = record->task_id;
      handle.session_id = record->member.session_id;
      handle.parent_session_id = record->member.parent_session_id;
      handle.description = record->member.task;
      handle.agent_name = record->member.agent_name;
      handle.error_message = record->member.error_message;
    }
    handle.status = StatusOf(*record);
    out.push_back(std::move(handle));
  }
  return out;
}

std::optional<TaskHandle> DelegationRuntime::TaskById(const std::string& task_id) const {
  std::vector<std::shared_ptr<Record>> records;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const std::string& session_id : order_) {
      auto it = members_.find(session_id);
      if (it != members_.end()) records.push_back(it->second);
    }
  }
  for (const std::shared_ptr<Record>& record : records) {
    TaskHandle handle;
    {
      std::lock_guard<std::mutex> lock(record->mutex);
      if (record->task_id != task_id) continue;
      handle.task_id = record->task_id;
      handle.session_id = record->member.session_id;
      handle.parent_session_id = record->member.parent_session_id;
      handle.description = record->member.task;
      handle.agent_name = record->member.agent_name;
      handle.error_message = record->member.error_message;
    }
    handle.status = StatusOf(*record);
    return handle;
  }
  return std::nullopt;
}

std::string DelegationRuntime::TaskIdOf(const std::string& session_id) const {
  std::shared_ptr<Record> record = RecordOf(session_id);
  if (!record) return "";
  std::lock_guard<std::mutex> lock(record->mutex);
  return record->task_id;
}

bool DelegationRuntime::ReadOutput(const std::string& task_id, std::size_t offset,
                                   std::size_t limit_bytes, std::string& content,
                                   std::size_t& next_offset, bool& done,
                                   std::string& error) const {
  std::shared_ptr<Record> record;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const std::string& session_id : order_) {
      auto it = members_.find(session_id);
      if (it == members_.end()) continue;
      if (it->second->task_id == task_id) record = it->second;
    }
  }
  if (!record) {
    error = "Task not found: " + task_id;
    return false;
  }
  std::lock_guard<std::mutex> lock(record->mutex);
  const std::string& text = record->final_text;
  const std::size_t from = offset > text.size() ? text.size() : offset;
  std::size_t take = text.size() - from;
  if (limit_bytes > 0 && take > limit_bytes) take = limit_bytes;
  content = text.substr(from, take);
  next_offset = from + take;
  done = record->done;
  return true;
}

void DelegationRuntime::SetConcurrencyLimit(int limit) {
  std::lock_guard<std::mutex> lock(mutex_);
  concurrency_limit_ = limit > 0 ? limit : kDefaultConcurrencyLimit;
}

int DelegationRuntime::ConcurrencyLimit() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return concurrency_limit_;
}

int DelegationRuntime::ActiveChildrenOf(const std::string& parent_session_id) const {
  std::vector<std::shared_ptr<Record>> records;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const std::string& session_id : order_) {
      auto it = members_.find(session_id);
      if (it != members_.end()) records.push_back(it->second);
    }
  }
  int active = 0;
  for (const std::shared_ptr<Record>& record : records) {
    {
      std::lock_guard<std::mutex> lock(record->mutex);
      if (record->member.parent_session_id != parent_session_id) continue;
    }
    if (IsActiveStatus(StatusOf(*record))) ++active;
  }
  return active;
}

bool DelegationRuntime::WaitFor(const std::string& session_id, std::int64_t timeout_ms) const {
  std::shared_ptr<Record> record = RecordOf(session_id);
  if (!record) return true;
  std::unique_lock<std::mutex> lock(record->mutex);
  return record->settled.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                  [&record] { return record->done; });
}

StopReceipt DelegationRuntime::Stop(const std::string& root_session_id,
                                    const std::optional<std::string>& target) {
  StopReceipt receipt;
  receipt.root_session_id = root_session_id;
  receipt.target_session_id = target;

  // The scope is the whole tree, or the target and every member delegated below it.
  std::vector<std::shared_ptr<Record>> scope;
  {
    std::vector<std::shared_ptr<Record>> all;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (const std::string& session_id : order_) {
        auto it = members_.find(session_id);
        if (it != members_.end()) all.push_back(it->second);
      }
    }
    // Root and parent lookups take the map lock themselves, so they stay outside it.
    for (const std::shared_ptr<Record>& record : all) {
      if (target) {
        // A member is inside the subtree when its parent chain reaches the target.
        std::string current = record->member.session_id;
        bool inside = false;
        for (int depth = 0; depth < 64; ++depth) {
          if (current == *target) {
            inside = true;
            break;
          }
          std::shared_ptr<Record> parent = RecordOf(current);
          if (!parent || parent->member.parent_session_id.empty()) break;
          current = parent->member.parent_session_id;
        }
        if (!inside) continue;
      } else if (RootOf(record->member.session_id) != root_session_id) {
        continue;
      }
      scope.push_back(record);
    }
  }

  if (target) {
    // A target may be a Session this process did not spawn (an older member of
    // the tree); the host still has to cancel its Turn when it accepts that stop.
    if (runner_.cancel && !RecordOf(*target) && runner_.cancel(*target)) {
      receipt.stopped_session_ids.push_back(*target);
    }
  } else {
    // Match the reference: an accepted abort of an idle root still counts as
    // stopped, while a host that cannot find the root must not claim it did.
    receipt.root_stopped = runner_.cancel && runner_.cancel(root_session_id);
  }

  // Statuses before the stop decide who can still be stopped and who already failed.
  for (const std::shared_ptr<Record>& record : scope) {
    const std::string& session_id = record->member.session_id;
    const AgentStatus status = StatusOf(*record);
    if (status == AgentStatus::kFailed) {
      receipt.failed_session_ids.push_back(session_id);
      continue;
    }
    if (!IsActiveStatus(status)) continue;

    const bool accepted = runner_.cancel && runner_.cancel(session_id);
    if (accepted) {
      {
        std::lock_guard<std::mutex> lock(record->mutex);
        record->stop_requested = true;
      }
      // The receipt reports accepted aborts, as the TS runtime does; a provider
      // can still take time to observe cancellation and settle its Turn.
      receipt.stopped_session_ids.push_back(session_id);
    }
  }

  // Give accepted aborts a bounded chance to settle before the caller resumes.
  // The receipt still reflects the accepted request, as in the TS runtime.
  for (const std::string& session_id : receipt.stopped_session_ids) {
    WaitFor(session_id, kStopWaitMs);
  }

  // Any still-active member whose abort was not accepted remains active. Accepted
  // stops are not duplicated here even if the underlying Turn is still settling.
  for (const std::shared_ptr<Record>& record : scope) {
    const std::string& session_id = record->member.session_id;
    if (!IsActiveStatus(StatusOf(*record))) continue;
    const bool already_stopped =
        std::find(receipt.stopped_session_ids.begin(), receipt.stopped_session_ids.end(),
                  session_id) != receipt.stopped_session_ids.end();
    if (!already_stopped) receipt.active_session_ids.push_back(session_id);
  }
  std::sort(receipt.failed_session_ids.begin(), receipt.failed_session_ids.end());
  Notify(root_session_id);
  return receipt;
}

}  // namespace mcode::agent_modules::subagent
