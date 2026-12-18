#include <csignal>
#include <filesystem>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "agent-modules/bunny/assignment_queue.h"
#include "agent-modules/bunny/assignment_store.h"
#include "shared/error.h"
#include "shared/uuid.h"

// A real process crash: a child process runs a queue, dispatches one task, and is killed with
// SIGKILL while the task is running (no destructor, no final write). The task is left running on
// disk, and the next process over the same directory interrupts it: it is failed with
// "interrupted by restart", the slot is freed, and the next dispatch runs at once.
//
// The child runs in a fork of the test binary, so it only builds the store and queue, dispatches,
// and exits with a code. It uses no gtest macros. The parent checks how the child ended.

namespace mcode::agent_modules::bunny {
namespace fs = std::filesystem;
namespace {

constexpr const char* kCoordinator = "coordinator-crash";

// Exit codes of the child when a setup step fails before the kill.
constexpr int kChildDispatchFailed = 10;
constexpr int kChildNotRunning = 11;
constexpr int kChildException = 12;
constexpr int kChildSurvivedKill = 13;

// The child's life: a queue of one slot whose starts do nothing (the task never runs, so it stays
// running), one dispatch, then SIGKILL. Never returns.
[[noreturn]] void DieWhileRunning(const fs::path& root) {
  try {
    AssignmentStore store(root);
    AssignmentQueue queue(store, 1, [](const AssignmentRecord&) {});
    AssignmentRecord record;
    shared::Error error;
    if (!queue.Dispatch(kCoordinator, "killed while running", {}, "", record, error)) {
      _exit(kChildDispatchFailed);
    }
    AssignmentView view;
    if (!queue.Get(record.assignment_id, view, error) ||
        view.record.state != AssignmentState::kRunning) {
      _exit(kChildNotRunning);
    }
  } catch (...) {
    _exit(kChildException);
  }
  raise(SIGKILL);
  _exit(kChildSurvivedKill);
}

class AssignmentCrashTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-assignment-crash-" + std::to_string(getpid()) + "-" + shared::NewUuid());
    fs::create_directories(tmp_);
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(tmp_, ec);
  }

  // Mirrors <dataDir>/bunny/assignments.
  fs::path root() const { return tmp_ / "bunny" / "assignments"; }

  fs::path tmp_;
};

TEST_F(AssignmentCrashTest, SigkilledWhileRunningIsInterruptedByTheNextProcess) {
  const pid_t pid = fork();
  ASSERT_GE(pid, 0) << "fork failed";
  if (pid == 0) DieWhileRunning(root());

  int status = 0;
  ASSERT_EQ(waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFSIGNALED(status)) << "the child was not killed by a signal; exit status "
                                   << (WIFEXITED(status) ? WEXITSTATUS(status) : -1);
  EXPECT_EQ(WTERMSIG(status), SIGKILL);

  // The task is still running on disk: the crash did not finish it.
  AssignmentStore restarted(root());
  const std::vector<AssignmentRecord> before = restarted.ListAll();
  ASSERT_EQ(before.size(), 1u);
  ASSERT_EQ(before[0].state, AssignmentState::kRunning);
  const std::string id = before[0].assignment_id;

  std::vector<std::string> started;
  AssignmentQueue queue(restarted, 1, [&](const AssignmentRecord& record) {
    started.push_back(record.assignment_id);
  });

  AssignmentRecord after;
  shared::Error error;
  ASSERT_TRUE(restarted.Get(id, after, error)) << error.message;
  EXPECT_EQ(after.state, AssignmentState::kFailed);
  EXPECT_EQ(after.state_reason, kInterruptedByRestart);
  EXPECT_NE(after.state_reason.find("interrupted by restart"), std::string::npos);
  EXPECT_EQ(queue.OccupiedSlots(), 0);

  std::vector<AssignmentEvent> events;
  ASSERT_TRUE(restarted.Events(id, events, error)) << error.message;
  ASSERT_FALSE(events.empty());
  EXPECT_EQ(events.back().to_state, AssignmentState::kFailed);
  EXPECT_EQ(events.back().state_reason, kInterruptedByRestart);

  const std::vector<std::string> warnings = queue.warnings();
  ASSERT_FALSE(warnings.empty());
  EXPECT_NE(warnings[0].find(id), std::string::npos) << warnings[0];
  EXPECT_NE(warnings[0].find("interrupted by restart"), std::string::npos) << warnings[0];

  // The leftover is listed for its assigner, once, in this restart.
  const std::vector<InterruptedAssignment> interrupted = queue.InterruptedOnStart();
  ASSERT_EQ(interrupted.size(), 1u);
  EXPECT_EQ(interrupted[0].assignment_id, id);
  EXPECT_EQ(interrupted[0].assigner_session_id, kCoordinator);

  // The slot is free, so a new task runs at once, and it is the only start.
  AssignmentRecord next;
  int place = 99;
  ASSERT_TRUE(queue.Dispatch(kCoordinator, "dispatched after the restart", {}, "", next, error,
                             true, &place))
      << error.message;
  EXPECT_EQ(next.state, AssignmentState::kRunning);
  EXPECT_EQ(place, -1);
  EXPECT_EQ(started, std::vector<std::string>({next.assignment_id}));
  EXPECT_EQ(queue.OccupiedSlots(), 1);
}

}  // namespace
}  // namespace mcode::agent_modules::bunny
