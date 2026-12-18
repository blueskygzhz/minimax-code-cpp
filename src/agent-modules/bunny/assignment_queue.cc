#include "agent-modules/bunny/assignment_queue.h"

#include <algorithm>
#include <iostream>
#include <set>
#include <stdexcept>
#include <utility>

namespace mcode::agent_modules::bunny {

namespace {

// Tasks holding a slot in `all`.
int CountRunning(const std::vector<AssignmentRecord>& all) {
  return static_cast<int>(std::count_if(all.begin(), all.end(), [](const AssignmentRecord& r) {
    return r.state == AssignmentState::kRunning;
  }));
}

// The 1-based place of `id` among the queued tasks of `all` (creation order), or -1.
int QueuePositionIn(const std::vector<AssignmentRecord>& all, const std::string& id) {
  int place = 0;
  for (const AssignmentRecord& record : all) {
    if (record.state != AssignmentState::kQueued) continue;
    ++place;
    if (record.assignment_id == id) return place;
  }
  return -1;
}

bool IsWaiting(AssignmentState state) {
  return state == AssignmentState::kWaitingAnswer || state == AssignmentState::kWaitingApproval;
}

bool IsTerminal(AssignmentState state) {
  return state == AssignmentState::kCompleted || state == AssignmentState::kFailed ||
         state == AssignmentState::kCancelled;
}

// The assignments whose run thread this process still has (see "Live runs" in the header). A
// waiting task keeps its entry: its thread is still here. Process-wide, because every queue of the
// process reads the same assignments directory.
std::mutex& LiveRunsMutex() {
  static std::mutex mutex;
  return mutex;
}

std::set<std::string>& LiveRuns() {
  static std::set<std::string> runs;
  return runs;
}

void HoldRun(const std::string& assignment_id) {
  std::lock_guard<std::mutex> lock(LiveRunsMutex());
  LiveRuns().insert(assignment_id);
}

void ReleaseRun(const std::string& assignment_id) {
  std::lock_guard<std::mutex> lock(LiveRunsMutex());
  LiveRuns().erase(assignment_id);
}

bool IsLiveRun(const std::string& assignment_id) {
  std::lock_guard<std::mutex> lock(LiveRunsMutex());
  return LiveRuns().count(assignment_id) > 0;
}

}  // namespace

AssignmentQueue::AssignmentQueue(AssignmentStore& store, int max_active, StartFn on_start,
                                 RetryPolicy retry)
    : store_(store),
      max_active_(max_active),
      on_start_(std::move(on_start)),
      retry_(std::move(retry)) {
  if (max_active < 1) throw std::invalid_argument("max_active must be at least 1");

  std::lock_guard<std::mutex> lock(mutex_);
  // A running or waiting task without a live run in this process is a leftover of a process that
  // stopped: its run thread is gone and nothing will move it. A waiting task's authorization
  // channel went with that process too, so it is failed like a running one.
  for (const AssignmentRecord& record : store_.ListAll()) {
    const bool running = record.state == AssignmentState::kRunning;
    if ((!running && !IsWaiting(record.state)) || IsLiveRun(record.assignment_id)) continue;
    const std::string was =
        running ? "was running" : std::string("was ") + AssignmentStateName(record.state);
    AssignmentRecord ended;
    shared::Error failure;
    if (store_.Transition(record.assignment_id, AssignmentState::kFailed, ended, failure,
                          kInterruptedByRestart)) {
      interrupted_on_start_.push_back({record.assignment_id, record.assigner_session_id});
      warnings_.push_back("assignment " + record.assignment_id + " " + was +
                          " when the process stopped; interrupted by restart: marked "
                          "failed" +
                          (running ? " and its slot released" : ""));
    } else {
      warnings_.push_back("assignment " + record.assignment_id + " " + was +
                          " when the process stopped and is interrupted by restart, "
                          "but it could not be marked failed (" +
                          failure.message + "); it keeps " +
                          (running ? "its slot" : "its state"));
    }
  }

  const int running = CountRunning(store_.ListAll());
  if (running > max_active_) {
    warnings_.push_back(std::to_string(running) + " assignments are running but the limit is " +
                        std::to_string(max_active_) +
                        "; they keep running, and no queued assignment starts until fewer than " +
                        std::to_string(max_active_) + " hold a slot");
  }
  StartPendingLocked();
}

bool AssignmentQueue::Dispatch(const std::string& assigner_session_id, const std::string& goal,
                               const std::vector<std::string>& done_when,
                               const std::string& space_id, AssignmentRecord& out,
                               shared::Error& error, bool report_back, int* queue_position) {
  std::lock_guard<std::mutex> lock(mutex_);
  AssignmentRecord created;
  if (!store_.Dispatch(assigner_session_id, goal, done_when, space_id, created, error,
                       report_back)) {
    return false;
  }
  // The new task is the newest queued one, so it starts only when every older queued task has.
  StartPendingLocked();
  if (queue_position != nullptr) {
    *queue_position = QueuePositionIn(store_.ListAll(), created.assignment_id);
  }
  return store_.Get(created.assignment_id, out, error);
}

bool AssignmentQueue::Transition(const std::string& assignment_id, AssignmentState to,
                                 AssignmentRecord& out, shared::Error& error) {
  std::lock_guard<std::mutex> lock(mutex_);
  return TransitionLocked(assignment_id, to, out, error);
}

bool AssignmentQueue::FinishRun(const std::string& assignment_id, AssignmentState to,
                                AssignmentRecord& out, shared::Error& error) {
  const std::size_t retries = retry_.pauses.size();
  for (std::size_t attempt = 0;; ++attempt) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (TransitionLocked(assignment_id, to, out, error)) return true;
    }
    if (attempt >= retries) break;
    // Paused without the mutex, so Dispatch and the other callers are not held up.
    retry_.pause(retry_.pauses[attempt]);
  }

  // The run has ended and will not move the task again: release it, so that a queue of this process
  // that is built later (a restart in the same process) finds the task interrupted.
  ReleaseRun(assignment_id);
  const std::string message = "assignment " + assignment_id + " could not be recorded as " +
                              AssignmentStateName(to) + " after " +
                              std::to_string(retries + 1) + " attempts (" + error.message +
                              "); it stays running on disk until a restart marks it interrupted";
  std::lock_guard<std::mutex> lock(mutex_);
  warnings_.push_back(message);
  std::cerr << "warning: " << message << "\n";
  return false;
}

bool AssignmentQueue::Get(const std::string& assignment_id, AssignmentView& out,
                          shared::Error& error) const {
  std::lock_guard<std::mutex> lock(mutex_);
  AssignmentRecord record;
  if (!store_.Get(assignment_id, record, error)) return false;
  out.record = std::move(record);
  out.queue_position = QueuePositionIn(store_.ListAll(), assignment_id);
  return true;
}

std::vector<AssignmentView> AssignmentQueue::ListQueued() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<AssignmentView> queued;
  int place = 0;
  for (AssignmentRecord& record : store_.ListAll()) {
    if (record.state != AssignmentState::kQueued) continue;
    AssignmentView view;
    view.queue_position = ++place;
    view.record = std::move(record);
    queued.push_back(std::move(view));
  }
  return queued;
}

int AssignmentQueue::OccupiedSlots() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return CountRunning(store_.ListAll());
}

void AssignmentQueue::StartPending() {
  std::lock_guard<std::mutex> lock(mutex_);
  StartPendingLocked();
}

std::vector<std::string> AssignmentQueue::warnings() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return warnings_;
}

std::vector<InterruptedAssignment> AssignmentQueue::InterruptedOnStart() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return interrupted_on_start_;
}

bool AssignmentQueue::TransitionLocked(const std::string& assignment_id, AssignmentState to,
                                       AssignmentRecord& out, shared::Error& error) {
  AssignmentRecord current;
  shared::Error lookup;
  if (store_.Get(assignment_id, current, lookup) && current.state == AssignmentState::kQueued &&
      to == AssignmentState::kRunning) {
    error = shared::RuntimeError(
        "INVALID_TRANSITION",
        "assignment " + assignment_id + " is queued; it starts only when the queue admits it");
    return false;
  }
  if (!store_.Transition(assignment_id, to, out, error)) return false;
  // A waiting task keeps its live run: its thread is still in this process and resumes it. Only an
  // end releases it (the slot is counted from the state, not from this set).
  if (IsTerminal(to)) {
    ReleaseRun(assignment_id);
  } else {
    HoldRun(assignment_id);
  }
  StartPendingLocked();
  return true;
}

void AssignmentQueue::StartPendingLocked() {
  while (true) {
    // Creation order, so the first queued record is the oldest queued task.
    const std::vector<AssignmentRecord> all = store_.ListAll();
    if (CountRunning(all) >= max_active_) return;
    const auto head = std::find_if(all.begin(), all.end(), [](const AssignmentRecord& record) {
      return record.state == AssignmentState::kQueued;
    });
    if (head == all.end()) return;

    AssignmentRecord started;
    shared::Error error;
    if (!store_.Transition(head->assignment_id, AssignmentState::kRunning, started, error)) {
      warnings_.push_back("queued assignment " + head->assignment_id +
                          " could not start and keeps its place: " + error.message);
      return;
    }
    HoldRun(started.assignment_id);
    if (on_start_) on_start_(started);
  }
}

}  // namespace mcode::agent_modules::bunny
