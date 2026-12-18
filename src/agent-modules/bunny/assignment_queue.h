#pragma once

// User-wide concurrency slots for assigned tasks, over one AssignmentStore. Mirrors the admission
// rules of AssignmentQueue (packages/local-runtime-v2/src/service/assignment/orchestration/
// assignment-queue.ts) and MAX_ACTIVE_ASSIGNMENTS (contracts.ts):
//   - running holds a slot. queued, waiting_answer, waiting_approval and the terminal states do
//   not.
//   - Dispatch writes the task queued, then starts the oldest queued task while fewer than N hold a
//     slot. A task that finds a free slot is therefore running before Dispatch returns; one that
//     does not keeps its place in the FIFO and is reported with its queue_position.
//   - A slot frees when a running task moves to waiting_*, completed, failed or cancelled; the
//     oldest queued task then starts. Starts are strictly FIFO: a head whose start fails keeps its
//     place and nothing behind it starts until it does.
//   - Occupancy and queue places are read from the store's records, which change only after their
//     ledger line and record.json are written. A failed start therefore leaves the counts equal to
//     what is on disk.
//   - Restart: a running or waiting_* record that no run of this process holds is a leftover of a
//     process that stopped; its run thread is gone. The constructor moves it to failed with
//     state_reason "interrupted by restart", frees its slot if it held one, records a warning and
//     lists it in InterruptedOnStart() so the host can report it to its assigner. Occupancy is then
//     rebuilt from the records. If more than N tasks are running, they keep running and a warning
//     is recorded; nothing queued starts until fewer than N hold a slot.
//   - Live runs: the set of tasks whose run thread this process still has. A task enters it when
//     its running state is on disk (a start, or a Transition to running), and stays in it while it
//     waits (waiting_*), since the thread is still here. It leaves it only when it ends: a Transition
//     to completed, failed or cancelled through this queue, or FinishRun giving up on it. Slots are
//     counted from the records' states, never from this set. The set is per process, so a second
//     queue in the same process (a new Server over the same directory, for example) keeps the tasks
//     this process still runs. This assumes one process per assignments directory, as the store's
//     process-wide lock does.
//   - A waiting task that resumes (waiting_* -> running) is not an admission and is not refused
//     when the slots are full, as upstream does; it can take the count above N, as a restart can.
//   - Queued tasks start only through the queue: Transition refuses queued -> running.
//
// Every operation holds this queue's mutex, except the pauses of FinishRun's retries. The store's
// own lock is taken inside it, never the other way round.

#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "agent-modules/bunny/assignment_retry.h"
#include "agent-modules/bunny/assignment_store.h"
#include "shared/error.h"

namespace mcode::agent_modules::bunny {

// MAX_ACTIVE_ASSIGNMENTS in the upstream contracts.
inline constexpr int kDefaultMaxActiveAssignments = 20;

// The state_reason of a running task that a restart found without a run.
inline constexpr const char* kInterruptedByRestart = "interrupted by restart";

// An assignment as the queue reports it.
struct AssignmentView {
  AssignmentRecord record;
  // 1-based FIFO place while the task is queued (1 starts next); -1 when it is not queued.
  int queue_position = -1;
};

// A leftover that the constructor moved to failed (kInterruptedByRestart).
struct InterruptedAssignment {
  std::string assignment_id;
  std::string assigner_session_id;
};

class AssignmentQueue {
 public:
  // Called with each record the queue starts (queued -> running), once its running state is on
  // disk. It runs while the queue's mutex is held, so it must not block and must not call into the
  // queue; the host starts the task's work on another thread.
  using StartFn = std::function<void(const AssignmentRecord& started)>;

  // `store` must outlive the queue. Throws std::invalid_argument when max_active is below 1.
  // The constructor first ends the leftovers: each running or waiting task that no run of this
  // process holds is moved to failed with kInterruptedByRestart, and a warning names it. It then rebuilds
  // occupancy from the store, warns when more than max_active tasks are running, and starts queued
  // tasks if slots are free. `on_start` (optional) is called for every start, including the ones
  // made by the constructor. `retry` sets the schedule of FinishRun's retries.
  explicit AssignmentQueue(AssignmentStore& store, int max_active = kDefaultMaxActiveAssignments,
                           StartFn on_start = nullptr, RetryPolicy retry = RetryPolicy());

  int max_active() const { return max_active_; }

  // Dispatches through the store, then starts queued tasks oldest first while a slot is free. `out`
  // is the record after that: running when the task got a slot at once, queued otherwise. When
  // `queue_position` is given it receives the task's 1-based place (-1 when it is not queued). Both
  // are taken under the queue's mutex, so they describe the same moment. Fails with whatever
  // AssignmentStore::Dispatch fails with, and then nothing is queued.
  bool Dispatch(const std::string& assigner_session_id, const std::string& goal,
                const std::vector<std::string>& done_when, const std::string& space_id,
                AssignmentRecord& out, shared::Error& error, bool report_back = true,
                int* queue_position = nullptr);

  // Moves the task like AssignmentStore::Transition, then starts queued tasks while a slot is free.
  // A task that stops running frees its slot here. Refuses queued -> running with
  // INVALID_TRANSITION: a queued task starts only when the queue admits it.
  bool Transition(const std::string& assignment_id, AssignmentState to, AssignmentRecord& out,
                  shared::Error& error);

  // The final move of a task whose run has ended (to completed or failed), made by the run's own
  // thread. Each attempt is Transition. A failed attempt is retried under the retry policy; once
  // the last one fails, the run is released (the task is no longer held live, so the next queue
  // of this process finds it interrupted), a warning says the move was not recorded, and false is
  // returned with the last error. A success is the same as Transition's.
  bool FinishRun(const std::string& assignment_id, AssignmentState to, AssignmentRecord& out,
                 shared::Error& error);

  // NOT_FOUND when no assignment has that id. queue_position is -1 unless the task is queued.
  bool Get(const std::string& assignment_id, AssignmentView& out, shared::Error& error) const;

  // The queued tasks, oldest first, with places 1..n.
  std::vector<AssignmentView> ListQueued() const;

  // How many tasks hold a slot now (running).
  int OccupiedSlots() const;

  // Starts queued tasks, oldest first, while fewer than max_active tasks hold a slot. A failed
  // start is recorded in warnings() and ends the pass, so the head keeps its place.
  void StartPending();

  // Problems found at construction and while starting tasks, one line each.
  std::vector<std::string> warnings() const;

  // The leftovers this queue's constructor moved to failed, in creation order. Only those whose
  // move was recorded are listed; a leftover that could not be marked failed keeps running and is
  // not listed. Fixed at construction: a later queue lists only what its own construction moved, so
  // a leftover that an earlier restart already moved is not listed again.
  std::vector<InterruptedAssignment> InterruptedOnStart() const;

 private:
  // Transition's body. Requires mutex_.
  bool TransitionLocked(const std::string& assignment_id, AssignmentState to, AssignmentRecord& out,
                        shared::Error& error);
  // Starts queued tasks. Requires mutex_.
  void StartPendingLocked();

  AssignmentStore& store_;
  const int max_active_;
  const StartFn on_start_;
  const RetryPolicy retry_;
  mutable std::mutex mutex_;
  std::vector<std::string> warnings_;
  std::vector<InterruptedAssignment> interrupted_on_start_;
};

}  // namespace mcode::agent_modules::bunny
