#pragma once

// Assignments a coordinator dispatches, stored as files. Mirrors the record of one dispatched task
// in AssignmentService.create (packages/local-runtime-v2/src/service/assignment/orchestration/
// assignment.service.ts), without SQLite; here:
//   <root>/<assignment_id>/record.json   one assignment, atomic (shared::WriteFileAtomic)
//   <root>/<assignment_id>/work/         the assignment's own working directory
// There is no index file: the constructor scans <root>/*/record.json once, and later reads are served
// from that scan plus the writes made through this store. Every operation holds one process-wide
// mutex. Worktrees, coordinator roles, tool registration and slot limits are not part of this store.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "shared/error.h"

namespace mcode::agent_modules::bunny {

enum class AssignmentState {
  kQueued,
  kRunning,
  kWaitingAnswer,
  kWaitingApproval,
  kCompleted,
  kFailed,
  kCancelled,
};

// The wire name, for example "waiting_answer".
const char* AssignmentStateName(AssignmentState state);

// Whether a record may move from `from` to `to`:
//   queued -> running | cancelled
//   running -> waiting_answer | waiting_approval | completed | failed | cancelled
//   waiting_answer | waiting_approval -> running
// completed, failed and cancelled are terminal.
bool CanTransition(AssignmentState from, AssignmentState to);

struct AssignmentRecord {
  std::string assignment_id;
  // The Bunny work line (WorklineStore space id) this task belongs to; empty when it has none.
  std::string space_id;
  std::string assigner_session_id;
  // The task's own Session id: the id the host's CreateSessionFn returned, or a fresh UUID when the
  // store has no CreateSessionFn.
  std::string session_id;
  std::string goal;
  // Criteria for "done"; empty when none were given.
  std::vector<std::string> done_when;
  bool report_back = true;
  AssignmentState state = AssignmentState::kQueued;
  // Absolute path of the task's own working directory: <root>/<assignment_id>/work.
  std::string work_dir;
  // Unix epoch milliseconds. Stamps are strictly increasing within the store (see NextStamp).
  std::int64_t created_at = 0;
  std::int64_t updated_at = 0;
};

class AssignmentStore {
 public:
  // Creates the host Session of one assignment under `parent_session_id` (the assigner) and
  // returns its id. An empty return means no Session was created; `error` then says why.
  // Dispatch calls it while holding the process-wide store lock, so it must not call into any
  // AssignmentStore.
  using CreateSessionFn = std::function<std::string(const std::string& parent_session_id,
                                                    const std::string& title, std::string& error)>;

  // `root` is the assignments directory (for example <dataDir>/bunny/assignments). The constructor
  // scans <root>/*/record.json and creates nothing. A record that cannot be read or does not match
  // its directory is not loaded, is listed in load_warnings(), and its file is left untouched.
  // `create_session` (optional) is the host's Session factory, injected once for the store's
  // lifetime. Without it Dispatch allocates a plain UUID as the session id.
  explicit AssignmentStore(std::filesystem::path root, CreateSessionFn create_session = nullptr);

  // Dispatches a new task: allocates a fresh assignment id and work directory
  // (<root>/<id>/work, created) and persists the record in state queued with the given report_back.
  // With a CreateSessionFn the session id is the id it returned; an empty return fails with
  // TASK_SPAWN_FAILED before anything is written, so no record and no work directory remain. A
  // write that fails removes the assignment directory again.
  bool Dispatch(const std::string& assigner_session_id, const std::string& goal,
                const std::vector<std::string>& done_when, const std::string& space_id,
                AssignmentRecord& out, shared::Error& error, bool report_back = true);

  // NOT_FOUND when no assignment has that id.
  bool Get(const std::string& assignment_id, AssignmentRecord& out, shared::Error& error) const;

  // Every assignment `assigner_session_id` dispatched, in creation order.
  bool ListByAssigner(const std::string& assigner_session_id,
                      std::vector<AssignmentRecord>& out, shared::Error& error) const;

  // Moves the record to `to`, writes record.json atomically and updates updated_at. A move that is
  // not allowed fails with INVALID_TRANSITION and writes nothing. A failed write fails with
  // STORAGE_ERROR and leaves the state as it was.
  bool Transition(const std::string& assignment_id, AssignmentState to, AssignmentRecord& out,
                  shared::Error& error);

  const std::filesystem::path& root() const { return root_; }
  // Problems found by the constructor's scan, one line per unreadable record.
  const std::vector<std::string>& load_warnings() const { return load_warnings_; }

 private:
  // A timestamp later than every stamp this store has handed out or loaded. Requires the mutex.
  std::int64_t NextStamp();

  std::filesystem::path root_;
  CreateSessionFn create_session_;
  std::map<std::string, AssignmentRecord> records_;
  std::vector<std::string> load_warnings_;
  std::int64_t last_stamp_ = 0;
};

}  // namespace mcode::agent_modules::bunny
