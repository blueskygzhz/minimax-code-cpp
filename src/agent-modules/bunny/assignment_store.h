#pragma once

// Assignments a coordinator dispatches, stored as files. Mirrors the record of one dispatched task
// in AssignmentService.create (packages/local-runtime-v2/src/service/assignment/orchestration/
// assignment.service.ts), without SQLite; here:
//   <root>/<assignment_id>/record.json   one assignment, atomic (shared::WriteFileAtomic)
//   <root>/<assignment_id>/events.jsonl  append-only event ledger of the assignment (see below)
//   <root>/<assignment_id>/work/         the assignment's own working directory
// The ledger is the commit point of every state change: an event is appended and fsynced before
// record.json is replaced. record.json is therefore a snapshot of the ledger, and when it is missing,
// unreadable or behind, the constructor rebuilds it by replaying the ledger. The constructor scans
// <root>/*/ once, and later reads are served from that scan plus the writes made through this store.
// Every operation holds one process-wide mutex. Worktrees, coordinator roles, tool registration and
// slot limits are not part of this store.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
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
//   waiting_answer | waiting_approval -> running | failed
// completed, failed and cancelled are terminal.
bool CanTransition(AssignmentState from, AssignmentState to);

// One line of <root>/<assignment_id>/events.jsonl:
//   {"seq", "event_id", "assignment_id", "type", "from_state", "to_state", "at_ms"}
// type is "dispatched" (seq 1 only, from_state null, to_state queued, and a "dispatch" object with
// the full record snapshot, which is what lets a lost record.json be rebuilt) or "transition".
// at_ms is the record stamp the event made: created_at for dispatched, updated_at for transition.
enum class AssignmentEventType { kDispatched, kTransition };

struct AssignmentEvent {
  // 1-based and contiguous within an assignment.
  std::int64_t seq = 0;
  // A UUID; the dedupe key. A repeated event_id in the ledger is applied only once.
  std::string event_id;
  std::string assignment_id;
  AssignmentEventType type = AssignmentEventType::kDispatched;
  // Empty for a dispatched event.
  std::optional<AssignmentState> from_state;
  AssignmentState to_state = AssignmentState::kQueued;
  std::int64_t at_ms = 0;
  // The reason the move gave (AssignmentRecord::state_reason); empty when it gave none. Written to
  // the line as "state_reason" only when it is not empty.
  std::string state_reason;
};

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
  // Why the record is in `state`, when the move that set it gave a reason (for example
  // "interrupted by restart" for a running task that a restart found). Empty when none was given.
  // Stored in record.json and in the ledger line of the move.
  std::string state_reason;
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
  // scans <root>/*/ and creates nothing. Per assignment directory:
  //   - events.jsonl is replayed (duplicate event_ids are applied once; seq must be 1..n with no gap,
  //     and every transition must be allowed). A ledger that fails this is reported in
  //     load_warnings(), the assignment is not loaded (Events reports LEDGER_CORRUPT for it), and no
  //     file is touched.
  //   - A usable ledger decides the state. If record.json is missing, unreadable or differs from it,
  //     record.json is rewritten from the ledger and a warning says why.
  //   - Without a usable ledger, a valid record.json is loaded as it is (an assignment dispatched
  //     before the ledger existed). An unreadable record.json is reported and left untouched.
  // `create_session` (optional) is the host's Session factory, injected once for the store's
  // lifetime. Without it Dispatch allocates a plain UUID as the session id.
  explicit AssignmentStore(std::filesystem::path root, CreateSessionFn create_session = nullptr);

  // Dispatches a new task: allocates a fresh assignment id and work directory
  // (<root>/<id>/work, created) and persists the record in state queued with the given report_back.
  // Its dispatched event is appended to events.jsonl before record.json is written.
  // With a CreateSessionFn the session id is the id it returned; an empty return fails with
  // TASK_SPAWN_FAILED before anything is written, so no record and no work directory remain. A
  // write that fails removes the assignment directory again.
  bool Dispatch(const std::string& assigner_session_id, const std::string& goal,
                const std::vector<std::string>& done_when, const std::string& space_id,
                AssignmentRecord& out, shared::Error& error, bool report_back = true);

  // NOT_FOUND when no assignment has that id.
  bool Get(const std::string& assignment_id, AssignmentRecord& out, shared::Error& error) const;

  // Every loaded assignment, in creation order. Records change only after their ledger line and
  // record.json are written, so this is what is on disk.
  std::vector<AssignmentRecord> ListAll() const;

  // Every assignment `assigner_session_id` dispatched, in creation order.
  bool ListByAssigner(const std::string& assigner_session_id,
                      std::vector<AssignmentRecord>& out, shared::Error& error) const;

  // Moves the record to `to`: appends a transition event to events.jsonl (one write and one fsync
  // per line), then replaces record.json atomically and updates updated_at. If the replacement
  // fails, the appended lines are truncated away again, so the ledger still matches record.json.
  // A move that is not allowed fails with INVALID_TRANSITION and writes nothing. A failed write
  // fails with STORAGE_ERROR and leaves the state as it was. An assignment dispatched before the
  // ledger existed gets a dispatched snapshot event for its current state first. `state_reason`
  // becomes the record's state_reason (empty clears it).
  bool Transition(const std::string& assignment_id, AssignmentState to, AssignmentRecord& out,
                  shared::Error& error, const std::string& state_reason = "");

  // The events of one assignment in seq order, read-only. NOT_FOUND for an unknown id,
  // LEDGER_CORRUPT for an assignment whose ledger failed the constructor's replay, and an empty
  // list for an assignment that has no ledger yet.
  bool Events(const std::string& assignment_id, std::vector<AssignmentEvent>& out,
              shared::Error& error) const;

  const std::filesystem::path& root() const { return root_; }
  // Problems found by the constructor's scan, one line per problem.
  const std::vector<std::string>& load_warnings() const { return load_warnings_; }

 private:
  // A timestamp later than every stamp this store has handed out or loaded. Requires the mutex.
  std::int64_t NextStamp();
  // Loads one <root>/<id> directory into the maps. Requires the mutex.
  void LoadAssignment(const std::filesystem::path& directory);

  std::filesystem::path root_;
  CreateSessionFn create_session_;
  std::map<std::string, AssignmentRecord> records_;
  // The replayed ledger of each assignment that has one.
  std::map<std::string, std::vector<AssignmentEvent>> ledgers_;
  // Assignments whose events.jsonl failed the replay; they are not loaded.
  std::set<std::string> corrupt_ledgers_;
  std::vector<std::string> load_warnings_;
  std::int64_t last_stamp_ = 0;
};

}  // namespace mcode::agent_modules::bunny
