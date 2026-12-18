#include <array>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "agent-modules/bunny/assignment_queue.h"
#include "agent-modules/bunny/assignment_store.h"
#include "shared/error.h"
#include "shared/uuid.h"

// A task that waits (waiting_approval or waiting_answer) belongs to the process whose run thread
// waits for it. Its authorization channel goes with that process, so:
//   - a process that stops while the task waits leaves it as a leftover: the next queue over the
//     directory moves it to failed with "interrupted by restart", lists it for its assigner, and
//     warns about it (A, B2);
//   - a waiting task whose run thread is still alive in this process is not a leftover (B1);
//   - waiting_* -> failed is allowed, and nothing else leaves a terminal state (C1, C2).

namespace mcode::agent_modules::bunny {
namespace fs = std::filesystem;
namespace {

using State = AssignmentState;

constexpr const char* kCoordinator = "coordinator-wait-crash";

// Exit codes of the child when a setup step fails before the kill.
constexpr int kChildDispatchFailed = 10;
constexpr int kChildTransitionFailed = 11;
constexpr int kChildNotWaiting = 12;
constexpr int kChildException = 13;
constexpr int kChildSurvivedKill = 14;

// The child's life: a queue of one slot, one dispatch, the task moved to waiting_approval through
// the queue, then SIGKILL. Never returns.
[[noreturn]] void DieWaitingForApproval(const fs::path& root) {
  try {
    AssignmentStore store(root);
    AssignmentQueue queue(store, 1, [](const AssignmentRecord&) {});
    AssignmentRecord record;
    shared::Error error;
    if (!queue.Dispatch(kCoordinator, "killed while waiting", {}, "", record, error)) {
      _exit(kChildDispatchFailed);
    }
    AssignmentRecord waiting;
    if (!queue.Transition(record.assignment_id, State::kWaitingApproval, waiting, error)) {
      _exit(kChildTransitionFailed);
    }
    AssignmentView view;
    if (!queue.Get(record.assignment_id, view, error) ||
        view.record.state != State::kWaitingApproval) {
      _exit(kChildNotWaiting);
    }
  } catch (...) {
    _exit(kChildException);
  }
  raise(SIGKILL);
  _exit(kChildSurvivedKill);
}

// The run threads of the tests: each one stays alive until Release, and is joined on destruction,
// so a failed assertion cannot leave a joinable thread behind.
class LiveThreads {
 public:
  ~LiveThreads() {
    Release();
    for (std::thread& thread : threads_) {
      if (thread.joinable()) thread.join();
    }
  }

  void Start() {
    threads_.emplace_back([this] {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this] { return open_; });
    });
  }

  void Release() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      open_ = true;
    }
    cv_.notify_all();
  }

  std::size_t size() const { return threads_.size(); }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool open_ = false;
  std::vector<std::thread> threads_;
};

// The states on the way from queued to `state`, as the record would have moved (each step allowed).
std::vector<State> PathTo(State state) {
  switch (state) {
    case State::kQueued:
      return {};
    case State::kRunning:
      return {State::kRunning};
    case State::kWaitingAnswer:
      return {State::kRunning, State::kWaitingAnswer};
    case State::kWaitingApproval:
      return {State::kRunning, State::kWaitingApproval};
    case State::kCompleted:
      return {State::kRunning, State::kCompleted};
    case State::kFailed:
      return {State::kRunning, State::kFailed};
    case State::kCancelled:
      return {State::kRunning, State::kCancelled};
  }
  return {};
}

constexpr std::array<State, 7> kEveryState = {
    State::kQueued,         State::kRunning,   State::kWaitingAnswer, State::kWaitingApproval,
    State::kCompleted,      State::kFailed,    State::kCancelled,
};

class AssignmentWaitCrashTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-assignment-wait-crash-" + std::to_string(getpid()) + "-" + shared::NewUuid());
    fs::create_directories(tmp_);
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(tmp_, ec);
  }

  // Mirrors <dataDir>/bunny/assignments.
  fs::path root() const { return tmp_ / "bunny" / "assignments"; }

  State StateOf(const AssignmentStore& store, const std::string& id) const {
    AssignmentRecord record;
    shared::Error error;
    EXPECT_TRUE(store.Get(id, record, error)) << error.message;
    return record.state;
  }

  State StateOf(const AssignmentQueue& queue, const std::string& id) const {
    AssignmentView view;
    shared::Error error;
    EXPECT_TRUE(queue.Get(id, view, error)) << error.message;
    return view.record.state;
  }

  // Dispatches a task through the store and moves it along PathTo(state). Returns its id.
  std::string TaskAt(AssignmentStore& store, State state) {
    AssignmentRecord record;
    shared::Error error;
    EXPECT_TRUE(store.Dispatch(kCoordinator, "goal", {}, "", record, error)) << error.message;
    for (State step : PathTo(state)) {
      AssignmentRecord moved;
      EXPECT_TRUE(store.Transition(record.assignment_id, step, moved, error)) << error.message;
    }
    return record.assignment_id;
  }

  fs::path tmp_;
};

TEST_F(AssignmentWaitCrashTest, A_SigkilledWhileWaitingForApprovalIsInterruptedByTheNextProcess) {
  const pid_t pid = fork();
  ASSERT_GE(pid, 0) << "fork failed";
  if (pid == 0) DieWaitingForApproval(root());

  int status = 0;
  ASSERT_EQ(waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFSIGNALED(status)) << "the child was not killed by a signal; exit status "
                                   << (WIFEXITED(status) ? WEXITSTATUS(status) : -1);
  EXPECT_EQ(WTERMSIG(status), SIGKILL);

  // The task is still waiting on disk: the crash did not move it.
  AssignmentStore restarted(root());
  const std::vector<AssignmentRecord> before = restarted.ListAll();
  ASSERT_EQ(before.size(), 1u);
  ASSERT_EQ(before[0].state, State::kWaitingApproval);
  const std::string id = before[0].assignment_id;

  std::vector<std::string> started;
  AssignmentQueue queue(restarted, 1, [&](const AssignmentRecord& record) {
    started.push_back(record.assignment_id);
  });

  AssignmentRecord after;
  shared::Error error;
  ASSERT_TRUE(restarted.Get(id, after, error)) << error.message;
  EXPECT_EQ(after.state, State::kFailed);
  EXPECT_EQ(after.state_reason, kInterruptedByRestart);
  EXPECT_EQ(queue.OccupiedSlots(), 0);

  std::vector<AssignmentEvent> events;
  ASSERT_TRUE(restarted.Events(id, events, error)) << error.message;
  ASSERT_FALSE(events.empty());
  ASSERT_TRUE(events.back().from_state.has_value());
  EXPECT_EQ(*events.back().from_state, State::kWaitingApproval);
  EXPECT_EQ(events.back().to_state, State::kFailed);
  EXPECT_EQ(events.back().state_reason, kInterruptedByRestart);

  const std::vector<std::string> warnings = queue.warnings();
  ASSERT_EQ(warnings.size(), 1u);
  EXPECT_NE(warnings[0].find(id), std::string::npos) << warnings[0];
  EXPECT_NE(warnings[0].find("waiting_approval"), std::string::npos) << warnings[0];
  EXPECT_NE(warnings[0].find("interrupted by restart"), std::string::npos) << warnings[0];

  // The leftover is listed for its assigner, once, in this restart.
  const std::vector<InterruptedAssignment> interrupted = queue.InterruptedOnStart();
  ASSERT_EQ(interrupted.size(), 1u);
  EXPECT_EQ(interrupted[0].assignment_id, id);
  EXPECT_EQ(interrupted[0].assigner_session_id, kCoordinator);

  // Nothing was waiting for a slot, so a new task runs at once and is the only start.
  AssignmentRecord next;
  ASSERT_TRUE(queue.Dispatch(kCoordinator, "dispatched after the restart", {}, "", next, error))
      << error.message;
  EXPECT_EQ(next.state, State::kRunning);
  EXPECT_EQ(started, std::vector<std::string>({next.assignment_id}));
  EXPECT_EQ(queue.OccupiedSlots(), 1);
}

// B1: a waiting task whose run thread is still alive in this process is not a leftover. A second
// store and queue over the same directory (a new Server in the same process) leave it waiting, with
// no warning and no notice; its thread then resumes and finishes it through the first queue.
TEST_F(AssignmentWaitCrashTest, B1_WaitingTaskWhoseRunThreadIsAliveIsNotALeftover) {
  LiveThreads live;
  AssignmentStore store(root());
  AssignmentQueue queue(store, 1, [&](const AssignmentRecord&) { live.Start(); });
  AssignmentRecord record;
  shared::Error error;
  ASSERT_TRUE(queue.Dispatch(kCoordinator, "waits in this process", {}, "", record, error))
      << error.message;
  ASSERT_EQ(live.size(), 1u);
  const std::string id = record.assignment_id;

  AssignmentRecord waiting;
  ASSERT_TRUE(queue.Transition(id, State::kWaitingApproval, waiting, error)) << error.message;

  AssignmentStore new_store(root());
  AssignmentQueue new_queue(new_store, 1);
  EXPECT_TRUE(new_queue.warnings().empty());
  EXPECT_TRUE(new_queue.InterruptedOnStart().empty());
  EXPECT_EQ(StateOf(new_store, id), State::kWaitingApproval);
  EXPECT_EQ(new_queue.OccupiedSlots(), 0);

  // The run thread ends: it resumes the task and completes it through the first queue.
  live.Release();
  AssignmentRecord resumed;
  ASSERT_TRUE(queue.Transition(id, State::kRunning, resumed, error)) << error.message;
  AssignmentRecord done;
  ASSERT_TRUE(queue.FinishRun(id, State::kCompleted, done, error)) << error.message;
  EXPECT_EQ(done.state, State::kCompleted);
  EXPECT_EQ(queue.OccupiedSlots(), 0);
}

// B2 (control): a waiting task that no run of this process holds, dropped by a process that
// stopped, is a leftover in the next queue even though nothing else is wrong with it.
TEST_F(AssignmentWaitCrashTest, B2_WaitingTaskWithNoLiveRunIsAFailedLeftoverInTheSameProcess) {
  std::string id;
  {
    AssignmentStore before_stop(root());
    id = TaskAt(before_stop, State::kWaitingApproval);
  }

  AssignmentStore restarted(root());
  AssignmentQueue queue(restarted, 1);
  EXPECT_EQ(StateOf(restarted, id), State::kFailed);
  ASSERT_EQ(queue.warnings().size(), 1u);
  EXPECT_NE(queue.warnings()[0].find(id), std::string::npos) << queue.warnings()[0];
  EXPECT_NE(queue.warnings()[0].find("waiting_approval"), std::string::npos)
      << queue.warnings()[0];
  ASSERT_EQ(queue.InterruptedOnStart().size(), 1u);
  EXPECT_EQ(queue.InterruptedOnStart()[0].assignment_id, id);
}

// C1: the state machine. waiting_answer and waiting_approval may fail; queued may not; a terminal
// state moves nowhere, through the store as well as through CanTransition.
TEST_F(AssignmentWaitCrashTest, C1_WaitingStatesMayFailAndTerminalStatesMoveNowhere) {
  EXPECT_TRUE(CanTransition(State::kWaitingAnswer, State::kFailed));
  EXPECT_TRUE(CanTransition(State::kWaitingApproval, State::kFailed));
  EXPECT_FALSE(CanTransition(State::kQueued, State::kFailed));
  for (State terminal : {State::kCompleted, State::kFailed, State::kCancelled}) {
    for (State to : kEveryState) {
      EXPECT_FALSE(CanTransition(terminal, to))
          << AssignmentStateName(terminal) << " -> " << AssignmentStateName(to);
    }
  }

  AssignmentStore store(root());
  shared::Error error;
  for (State waiting : {State::kWaitingAnswer, State::kWaitingApproval}) {
    const std::string id = TaskAt(store, waiting);
    AssignmentRecord failed;
    ASSERT_TRUE(store.Transition(id, State::kFailed, failed, error))
        << AssignmentStateName(waiting) << ": " << error.message;
    EXPECT_EQ(failed.state, State::kFailed);
    EXPECT_EQ(failed.state_reason, "");
    // The move is in the ledger, so a restarted store reads it back as failed.
    AssignmentStore restarted(root());
    EXPECT_EQ(StateOf(restarted, id), State::kFailed) << AssignmentStateName(waiting);
    std::vector<AssignmentEvent> events;
    ASSERT_TRUE(restarted.Events(id, events, error)) << error.message;
    ASSERT_FALSE(events.empty());
    ASSERT_TRUE(events.back().from_state.has_value());
    EXPECT_EQ(*events.back().from_state, waiting);
    EXPECT_EQ(events.back().to_state, State::kFailed);
  }

  const std::string queued = TaskAt(store, State::kQueued);
  AssignmentRecord refused;
  EXPECT_FALSE(store.Transition(queued, State::kFailed, refused, error));
  EXPECT_EQ(error.code, "INVALID_TRANSITION");
  EXPECT_EQ(StateOf(store, queued), State::kQueued);

  for (State terminal : {State::kCompleted, State::kFailed, State::kCancelled}) {
    const std::string id = TaskAt(store, terminal);
    for (State to : kEveryState) {
      AssignmentRecord out;
      EXPECT_FALSE(store.Transition(id, to, out, error))
          << AssignmentStateName(terminal) << " -> " << AssignmentStateName(to);
      EXPECT_EQ(error.code, "INVALID_TRANSITION")
          << AssignmentStateName(terminal) << " -> " << AssignmentStateName(to);
      EXPECT_EQ(StateOf(store, id), terminal);
    }
  }
}

// C2: a waiting task that fails through the queue frees its run and nothing else changes: the
// queued task behind it keeps its place and the slot it got.
TEST_F(AssignmentWaitCrashTest, C2_WaitingTaskFailedThroughTheQueueKeepsTheQueueConsistent) {
  AssignmentStore store(root());
  AssignmentQueue queue(store, 1);
  AssignmentRecord first;
  AssignmentRecord second;
  shared::Error error;
  ASSERT_TRUE(queue.Dispatch(kCoordinator, "first", {}, "", first, error)) << error.message;
  ASSERT_TRUE(queue.Dispatch(kCoordinator, "second", {}, "", second, error)) << error.message;
  ASSERT_EQ(second.state, State::kQueued);

  AssignmentRecord waiting;
  ASSERT_TRUE(queue.Transition(first.assignment_id, State::kWaitingAnswer, waiting, error))
      << error.message;
  EXPECT_EQ(StateOf(queue, second.assignment_id), State::kRunning);

  AssignmentRecord failed;
  ASSERT_TRUE(queue.Transition(first.assignment_id, State::kFailed, failed, error))
      << error.message;
  EXPECT_EQ(failed.state, State::kFailed);
  EXPECT_EQ(StateOf(queue, second.assignment_id), State::kRunning);
  EXPECT_EQ(queue.OccupiedSlots(), 1);
  EXPECT_TRUE(queue.warnings().empty());

  AssignmentRecord refused;
  EXPECT_FALSE(queue.Transition(first.assignment_id, State::kCompleted, refused, error));
  EXPECT_EQ(error.code, "INVALID_TRANSITION");
}

}  // namespace
}  // namespace mcode::agent_modules::bunny
