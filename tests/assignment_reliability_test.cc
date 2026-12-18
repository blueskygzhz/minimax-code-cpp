#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <unistd.h>

#include "agent-modules/bunny/assignment_queue.h"
#include "agent-modules/bunny/assignment_report.h"
#include "agent-modules/bunny/assignment_retry.h"
#include "agent-modules/bunny/assignment_store.h"
#include "shared/error.h"
#include "shared/uuid.h"

// Reliability of the assignment driver's write-backs: a failed final move is retried and then
// warned about; a failed report is retried without a second delivery; a running task that no run of
// this process holds is interrupted at the start of a queue. Failures are injected by putting a
// directory where a file must be replaced (the atomic rename then fails), and every retry pause is
// injected, so nothing here waits for real time.

namespace mcode::agent_modules::bunny {
namespace fs = std::filesystem;
namespace {

using Ms = std::chrono::milliseconds;
using State = AssignmentState;

constexpr const char* kParent = "coordinator-1";

std::string ReadFile(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void WriteFile(const fs::path& file, const std::string& text) {
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  out << text;
}

std::size_t CountOf(const std::string& text, const std::string& needle) {
  std::size_t count = 0;
  for (std::size_t at = text.find(needle); at != std::string::npos;
       at = text.find(needle, at + needle.size())) {
    ++count;
  }
  return count;
}

// `retries` retries, each paused for 0 ms. `on_pause` runs at each pause, numbered from 1.
RetryPolicy Instant(std::size_t retries, std::function<void(int)> on_pause = nullptr) {
  RetryPolicy policy;
  policy.pauses.assign(retries, Ms(0));
  auto count = std::make_shared<int>(0);
  policy.pause = [count, on_pause](Ms) {
    const int number = ++*count;
    if (on_pause) on_pause(number);
  };
  return policy;
}

// The default schedule, with every pause recorded instead of waited for.
RetryPolicy RecordedDefault(std::shared_ptr<std::vector<Ms>> seen) {
  RetryPolicy policy;
  policy.pause = [seen](Ms delay) { seen->push_back(delay); };
  return policy;
}

class AssignmentReliabilityTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-assignment-reliability-" + std::to_string(getpid()) + "-" + shared::NewUuid());
    fs::create_directories(tmp_);
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(tmp_, ec);
  }

  // Mirrors <dataDir>/bunny/assignments and <dataDir>/bunny/assignment-reports.json.
  fs::path root() const { return tmp_ / "bunny" / "assignments"; }
  fs::path state_file() const { return tmp_ / "bunny" / "assignment-reports.json"; }
  fs::path record_file(const std::string& id) const { return root() / id / "record.json"; }

  std::string DispatchTo(AssignmentQueue& queue, const std::string& goal) {
    AssignmentRecord record;
    shared::Error error;
    EXPECT_TRUE(queue.Dispatch(kParent, goal, {}, "", record, error)) << error.message;
    return record.assignment_id;
  }

  std::string DispatchToStore(AssignmentStore& store, const std::string& goal) {
    AssignmentRecord record;
    shared::Error error;
    EXPECT_TRUE(store.Dispatch(kParent, goal, {}, "", record, error)) << error.message;
    return record.assignment_id;
  }

  // A dispatched task moved to `to` (completed or failed) through the store, as a finished run
  // would have left it, with no queue involved.
  std::string FinishedTask(AssignmentStore& store, const std::string& goal, State to) {
    const std::string id = DispatchToStore(store, goal);
    AssignmentRecord running;
    shared::Error error;
    EXPECT_TRUE(store.Transition(id, State::kRunning, running, error)) << error.message;
    AssignmentRecord done;
    EXPECT_TRUE(store.Transition(id, to, done, error)) << error.message;
    return id;
  }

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

  // Makes record.json of `id` impossible to replace: a directory sits where the file is. Returns
  // the record's bytes, to put back with HealRecord.
  std::string BreakRecord(const std::string& id) {
    const std::string saved = ReadFile(record_file(id));
    fs::remove(record_file(id));
    fs::create_directory(record_file(id));
    return saved;
  }

  void HealRecord(const std::string& id, const std::string& saved) {
    fs::remove_all(record_file(id));
    WriteFile(record_file(id), saved);
  }

  fs::path tmp_;
};

TEST_F(AssignmentReliabilityTest, DefaultRetryScheduleIsFiftyToEightHundredMilliseconds) {
  EXPECT_EQ(RetryPolicy().pauses,
            std::vector<Ms>({Ms(50), Ms(100), Ms(200), Ms(400), Ms(800)}));
}

// A1: the final move fails twice, then succeeds on the third attempt; the task completes and its
// slot goes to the queued task.
TEST_F(AssignmentReliabilityTest, A1_FinishRetriesTwoFailedWritesThenCompletesAndReleasesTheSlot) {
  AssignmentStore store(root());
  std::string first;
  std::string saved;
  int pauses_taken = 0;
  // The pause after the second failure heals record.json, so the third attempt can write.
  AssignmentQueue queue(store, 1, nullptr, Instant(5, [&](int number) {
                          pauses_taken = number;
                          if (number == 2) HealRecord(first, saved);
                        }));
  first = DispatchTo(queue, "first");
  const std::string second = DispatchTo(queue, "second");
  ASSERT_EQ(StateOf(queue, first), State::kRunning);
  ASSERT_EQ(StateOf(queue, second), State::kQueued);
  saved = BreakRecord(first);

  AssignmentRecord out;
  shared::Error error;
  EXPECT_TRUE(queue.FinishRun(first, State::kCompleted, out, error)) << error.message;
  EXPECT_EQ(pauses_taken, 2);
  EXPECT_EQ(out.state, State::kCompleted);
  EXPECT_EQ(StateOf(store, first), State::kCompleted);
  EXPECT_EQ(StateOf(store, second), State::kRunning);
  EXPECT_EQ(queue.OccupiedSlots(), 1);
  EXPECT_TRUE(queue.warnings().empty());

  // The disk says the same as the store does.
  AssignmentStore restarted(root());
  EXPECT_EQ(StateOf(restarted, first), State::kCompleted);
  EXPECT_EQ(StateOf(restarted, second), State::kRunning);
}

// A2: all six attempts fail (the first and five retries). The task stays running, honestly, and
// the warning names it. The retries are paced 50, 100, 200, 400 and 800 ms (recorded, not waited).
TEST_F(AssignmentReliabilityTest, A2_FinishGivesUpAfterSixAttemptsLeavesTheTaskRunningAndWarns) {
  AssignmentStore store(root());
  auto seen = std::make_shared<std::vector<Ms>>();
  AssignmentQueue queue(store, 1, nullptr, RecordedDefault(seen));
  const std::string first = DispatchTo(queue, "first");
  const std::string second = DispatchTo(queue, "second");
  BreakRecord(first);  // never healed

  AssignmentRecord out;
  shared::Error error;
  EXPECT_FALSE(queue.FinishRun(first, State::kCompleted, out, error));
  EXPECT_EQ(error.code, "STORAGE_ERROR");
  EXPECT_EQ(*seen, std::vector<Ms>({Ms(50), Ms(100), Ms(200), Ms(400), Ms(800)}));

  // Nothing was recorded: running in memory and on the ledger, and the queued task keeps waiting.
  EXPECT_EQ(StateOf(store, first), State::kRunning);
  std::vector<AssignmentEvent> events;
  ASSERT_TRUE(store.Events(first, events, error)) << error.message;
  EXPECT_EQ(events.size(), 2u);  // dispatched, running; the failed attempts left no line
  EXPECT_EQ(StateOf(store, second), State::kQueued);
  EXPECT_EQ(queue.OccupiedSlots(), 1);

  ASSERT_EQ(queue.warnings().size(), 1u);
  EXPECT_NE(queue.warnings()[0].find(first), std::string::npos) << queue.warnings()[0];
  EXPECT_NE(queue.warnings()[0].find("after 6 attempts"), std::string::npos)
      << queue.warnings()[0];
}

// B1 (delivery): the report is added, its delivery is refused twice, and the third delivery is
// accepted. The report is delivered exactly once, and later retries deliver nothing again.
TEST_F(AssignmentReliabilityTest, B1_DeliveryRefusedTwiceThenAcceptedIsDeliveredExactlyOnce) {
  AssignmentStore store(root());
  const std::string id = FinishedTask(store, "delivered late", State::kCompleted);
  int calls = 0;
  std::vector<std::string> delivered;
  AssignmentReportService service(
      store, state_file(),
      [&](const std::string&, const std::string& text) {
        ++calls;
        if (calls <= 2) return false;
        delivered.push_back(text);
        return true;
      },
      Instant(5));

  shared::Error error;
  // The completion event is accepted; the refused delivery keeps the report awaiting.
  EXPECT_TRUE(service.OnAssignmentFinishedWithRetry(id, "final", error)) << error.message;
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(service.AwaitingCount(kParent), 1u);
  service.Flush();
  EXPECT_EQ(calls, 2);
  EXPECT_EQ(service.AwaitingCount(kParent), 1u);
  service.Flush();
  EXPECT_EQ(calls, 3);
  EXPECT_EQ(service.AwaitingCount(kParent), 0u);
  EXPECT_TRUE(service.IsSettled(id));

  ASSERT_EQ(delivered.size(), 1u);
  EXPECT_EQ(CountOf(delivered[0], "<task-report>"), 1u);
  EXPECT_EQ(CountOf(delivered[0], "assignment_id: " + id), 1u);

  // A repeated completion event and a Flush deliver nothing more.
  EXPECT_TRUE(service.OnAssignmentFinishedWithRetry(id, "final", error)) << error.message;
  service.Flush();
  EXPECT_EQ(calls, 3);
  EXPECT_EQ(service.warnings().size(), 2u);  // one per refused delivery
}

// B1 (store): the report cannot be stored twice in a row, then it can. The retry adds it once,
// and the delivery happens once.
TEST_F(AssignmentReliabilityTest, B1_ReportStoreFailsTwiceThenSucceedsAndIsDeliveredOnce) {
  AssignmentStore store(root());
  const std::string id = FinishedTask(store, "stored late", State::kFailed);
  int calls = 0;
  std::vector<std::string> delivered;
  int pauses_taken = 0;
  AssignmentReportService service(
      store, state_file(),
      [&](const std::string&, const std::string& text) {
        ++calls;
        delivered.push_back(text);
        return true;
      },
      Instant(5, [&](int number) {
        pauses_taken = number;
        if (number == 2) fs::remove_all(state_file());
      }));
  // The state file is a directory from now on, so the first two saves fail; the pause after the
  // second one heals it. (It is made after construction: a service reads an existing state file.)
  fs::create_directories(state_file());

  shared::Error error;
  EXPECT_TRUE(service.OnAssignmentFinishedWithRetry(id, "final", error)) << error.message;
  EXPECT_EQ(pauses_taken, 2);
  ASSERT_EQ(calls, 1);
  EXPECT_EQ(CountOf(delivered[0], "assignment_id: " + id), 1u);
  EXPECT_TRUE(service.IsSettled(id));

  // Retrying the completion event is idempotent: the duplicate check is by assignment_id.
  EXPECT_TRUE(service.OnAssignmentFinished(id, "final", error)) << error.message;
  EXPECT_TRUE(service.OnAssignmentFinishedWithRetry(id, "final", error)) << error.message;
  service.Flush();
  EXPECT_EQ(calls, 1);
  EXPECT_TRUE(service.warnings().empty());

  // After a restart the settled report is not delivered again.
  int restarted_calls = 0;
  AssignmentReportService restarted(store, state_file(), [&](const std::string&, const std::string&) {
    ++restarted_calls;
    return true;
  });
  restarted.Flush();
  EXPECT_EQ(restarted_calls, 0);
}

// B2: the report never gets stored. It is retried five times, then a warning names the assignment
// and nothing is delivered.
TEST_F(AssignmentReliabilityTest, B2_ReportThatNeverStoresIsWarnedAboutAfterSixAttempts) {
  AssignmentStore store(root());
  const std::string id = FinishedTask(store, "never stored", State::kCompleted);
  auto seen = std::make_shared<std::vector<Ms>>();
  int calls = 0;
  AssignmentReportService service(store, state_file(),
                                  [&](const std::string&, const std::string&) {
                                    ++calls;
                                    return true;
                                  },
                                  RecordedDefault(seen));
  // Made after construction (a service reads an existing state file): every save fails from now on.
  fs::create_directories(state_file());

  shared::Error error;
  EXPECT_FALSE(service.OnAssignmentFinishedWithRetry(id, "final", error));
  EXPECT_EQ(seen->size(), 5u);
  EXPECT_EQ(calls, 0);
  EXPECT_FALSE(service.IsSettled(id));
  EXPECT_EQ(service.AwaitingCount(kParent), 0u);
  ASSERT_EQ(service.warnings().size(), 1u);
  EXPECT_NE(service.warnings()[0].find(id), std::string::npos) << service.warnings()[0];
  EXPECT_NE(service.warnings()[0].find("after 6 attempts"), std::string::npos)
      << service.warnings()[0];
}

// C1: a running record with no run in this process (a process that stopped while it ran) is
// interrupted when a queue is built over the store. The queued task behind it starts.
TEST_F(AssignmentReliabilityTest, C1_LeftoverRunningTaskIsInterruptedAndTheQueuedTaskStarts) {
  std::string leftover;
  std::string queued;
  {
    // The process that stops: its store moves one task to running and leaves another queued. No
    // queue or run exists in it.
    AssignmentStore before_stop(root());
    leftover = DispatchToStore(before_stop, "leftover");
    AssignmentRecord running;
    shared::Error error;
    ASSERT_TRUE(before_stop.Transition(leftover, State::kRunning, running, error))
        << error.message;
    queued = DispatchToStore(before_stop, "queued");
  }

  AssignmentStore restarted(root());
  std::vector<std::string> started;
  AssignmentQueue queue(restarted, 1, [&](const AssignmentRecord& record) {
    started.push_back(record.assignment_id);
  });

  AssignmentRecord after;
  shared::Error error;
  ASSERT_TRUE(restarted.Get(leftover, after, error)) << error.message;
  EXPECT_EQ(after.state, State::kFailed);
  EXPECT_EQ(after.state_reason, kInterruptedByRestart);
  EXPECT_NE(after.state_reason.find("interrupted by restart"), std::string::npos);

  // The ledger and record.json carry the reason too, so a later restart keeps it.
  std::vector<AssignmentEvent> events;
  ASSERT_TRUE(restarted.Events(leftover, events, error)) << error.message;
  ASSERT_FALSE(events.empty());
  EXPECT_EQ(events.back().to_state, State::kFailed);
  EXPECT_EQ(events.back().state_reason, kInterruptedByRestart);
  const nlohmann::json record_json = nlohmann::json::parse(ReadFile(record_file(leftover)));
  EXPECT_EQ(record_json.at("state").get<std::string>(), "failed");
  EXPECT_EQ(record_json.at("state_reason").get<std::string>(), kInterruptedByRestart);
  AssignmentStore reread(root());
  ASSERT_TRUE(reread.Get(leftover, after, error)) << error.message;
  EXPECT_EQ(after.state_reason, kInterruptedByRestart);

  // The slot is free, so the queued task starts, and it is the only start.
  EXPECT_EQ(StateOf(queue, queued), State::kRunning);
  EXPECT_EQ(started, std::vector<std::string>({queued}));
  EXPECT_EQ(queue.OccupiedSlots(), 1);
  ASSERT_EQ(queue.warnings().size(), 1u);
  EXPECT_NE(queue.warnings()[0].find(leftover), std::string::npos) << queue.warnings()[0];
  EXPECT_NE(queue.warnings()[0].find("interrupted by restart"), std::string::npos)
      << queue.warnings()[0];
}

// C2: a task this process runs is not taken for a leftover when a second store and queue are built
// over the same directory, as a new Server in the same process would build them. Only the queue
// level is covered: a Server built over the directory is not exercised here.
TEST_F(AssignmentReliabilityTest, C2_ALiveRunOfThisProcessIsNotTakenForALeftover) {
  AssignmentStore store(root());
  AssignmentQueue queue(store, 2);
  const std::string first = DispatchTo(queue, "first");
  const std::string second = DispatchTo(queue, "second");
  ASSERT_EQ(queue.OccupiedSlots(), 2);

  AssignmentStore new_store(root());
  AssignmentQueue new_queue(new_store, 2);
  EXPECT_TRUE(new_queue.warnings().empty());
  EXPECT_EQ(StateOf(new_store, first), State::kRunning);
  EXPECT_EQ(StateOf(new_store, second), State::kRunning);
  EXPECT_EQ(new_queue.OccupiedSlots(), 2);

  // The first queue still owns the runs: finishing one frees its slot through it.
  AssignmentRecord out;
  shared::Error error;
  EXPECT_TRUE(queue.FinishRun(first, State::kCompleted, out, error)) << error.message;
  EXPECT_EQ(queue.OccupiedSlots(), 1);
}

// C3: a run whose final write failed for good is released. The next queue of this process finds
// the task interrupted, as a restart would.
TEST_F(AssignmentReliabilityTest, C3_RunReleasedAfterItsFinalWriteFailedIsInterruptedByNextQueue) {
  AssignmentStore store(root());
  AssignmentQueue queue(store, 1, nullptr, Instant(5));
  const std::string id = DispatchTo(queue, "abandoned");
  const std::string saved = BreakRecord(id);
  AssignmentRecord out;
  shared::Error error;
  ASSERT_FALSE(queue.FinishRun(id, State::kCompleted, out, error));
  HealRecord(id, saved);

  AssignmentStore restarted(root());
  AssignmentQueue next(restarted, 1);
  AssignmentRecord after;
  ASSERT_TRUE(restarted.Get(id, after, error)) << error.message;
  EXPECT_EQ(after.state, State::kFailed);
  EXPECT_EQ(after.state_reason, kInterruptedByRestart);
  ASSERT_EQ(next.warnings().size(), 1u);
  EXPECT_NE(next.warnings()[0].find(id), std::string::npos) << next.warnings()[0];
}

constexpr const char* kInterruptedText =
    "interrupted by restart: the task did not finish before the process stopped.";

// Dispatches a task and moves it to running in a store, then drops the store: a process that
// stopped while the task ran. Returns the assignment id.
std::string StoppedWhileRunning(const fs::path& root, const std::string& goal) {
  AssignmentStore before_stop(root);
  AssignmentRecord record;
  shared::Error error;
  EXPECT_TRUE(before_stop.Dispatch(kParent, goal, {}, "", record, error)) << error.message;
  AssignmentRecord running;
  EXPECT_TRUE(before_stop.Transition(record.assignment_id, State::kRunning, running, error))
      << error.message;
  return record.assignment_id;
}

// N1 (notification): the queue lists the leftover it interrupted. Its assigner is then sent a
// report of it as failed, and the report waits while the assigner is busy and goes out when the
// assigner goes idle. This is the Queue and ReportService layer; the Server layer is covered in
// assignment_driver_test.cc.
TEST_F(AssignmentReliabilityTest, N1_InterruptedLeftoverIsReportedAsFailedWhenTheAssignerIsIdle) {
  const std::string leftover = StoppedWhileRunning(root(), "interrupted goal");

  AssignmentStore restarted(root());
  AssignmentQueue queue(restarted, 1);
  const std::vector<InterruptedAssignment> interrupted = queue.InterruptedOnStart();
  ASSERT_EQ(interrupted.size(), 1u);
  EXPECT_EQ(interrupted[0].assignment_id, leftover);
  EXPECT_EQ(interrupted[0].assigner_session_id, kParent);

  std::vector<std::string> delivered;
  AssignmentReportService service(restarted, state_file(),
                                  [&](const std::string& assigner, const std::string& text) {
                                    EXPECT_EQ(assigner, kParent);
                                    delivered.push_back(text);
                                    return true;
                                  });
  service.SetCoordinatorBusy(kParent, true);
  shared::Error error;
  for (const InterruptedAssignment& item : interrupted) {
    ASSERT_TRUE(service.OnAssignmentFinished(item.assignment_id, kInterruptedText, error))
        << error.message;
  }
  EXPECT_TRUE(delivered.empty());
  EXPECT_EQ(service.AwaitingCount(kParent), 1u);

  service.SetCoordinatorBusy(kParent, false);
  ASSERT_EQ(delivered.size(), 1u);
  EXPECT_EQ(CountOf(delivered[0], "<task-report>"), 1u);
  EXPECT_EQ(CountOf(delivered[0], "assignment_id: " + leftover), 1u);
  EXPECT_EQ(CountOf(delivered[0], "state: failed"), 1u);
  EXPECT_EQ(CountOf(delivered[0], "goal: interrupted goal"), 1u);
  EXPECT_NE(delivered[0].find(kInterruptedText), std::string::npos) << delivered[0];
  EXPECT_EQ(service.AwaitingCount(kParent), 0u);
  EXPECT_TRUE(service.IsSettled(leftover));
}

// N2 (no repeat): the first restart lists the leftover and its report is not accepted, so it stays
// awaiting on disk. Later restarts list nothing, a repeated notice adds no second report, and the
// one report is delivered once, then never again.
TEST_F(AssignmentReliabilityTest, N2_InterruptedLeftoverIsNotNotifiedAgainByLaterRestarts) {
  const std::string leftover = StoppedWhileRunning(root(), "notified once");
  bool accept = false;
  std::vector<std::string> delivered;
  const auto deliver = [&](const std::string&, const std::string& text) {
    if (!accept) return false;
    delivered.push_back(text);
    return true;
  };
  shared::Error error;

  {
    // Restart 1: the leftover is listed and its report is added; the delivery is refused.
    AssignmentStore first(root());
    AssignmentQueue queue(first, 1);
    ASSERT_EQ(queue.InterruptedOnStart().size(), 1u);
    AssignmentReportService service(first, state_file(), deliver);
    ASSERT_TRUE(service.OnAssignmentFinished(leftover, kInterruptedText, error)) << error.message;
    EXPECT_EQ(service.AwaitingCount(kParent), 1u);
  }

  // Restart 2: the leftover is failed on disk now, so this queue lists nothing. The report is still
  // awaiting, and a repeated notice adds no second entry.
  AssignmentStore second(root());
  AssignmentQueue queue(second, 1);
  EXPECT_TRUE(queue.InterruptedOnStart().empty());
  EXPECT_EQ(StateOf(second, leftover), State::kFailed);
  AssignmentReportService service(second, state_file(), deliver);
  EXPECT_EQ(service.AwaitingCount(kParent), 1u);
  ASSERT_TRUE(service.OnAssignmentFinished(leftover, kInterruptedText, error)) << error.message;
  EXPECT_EQ(service.AwaitingCount(kParent), 1u);
  EXPECT_TRUE(delivered.empty());

  // The delivery is accepted on the next Flush: exactly one delivery.
  accept = true;
  service.Flush();
  ASSERT_EQ(delivered.size(), 1u);
  EXPECT_EQ(CountOf(delivered[0], "assignment_id: " + leftover), 1u);
  EXPECT_TRUE(service.IsSettled(leftover));

  // Restart 3: nothing is listed, the settled report is not sent again, and the state file keeps
  // one entry for the leftover.
  AssignmentStore third(root());
  AssignmentQueue next(third, 1);
  EXPECT_TRUE(next.InterruptedOnStart().empty());
  int calls_after_restart = 0;
  AssignmentReportService restarted(third, state_file(), [&](const std::string&, const std::string&) {
    ++calls_after_restart;
    return true;
  });
  ASSERT_TRUE(restarted.OnAssignmentFinished(leftover, kInterruptedText, error)) << error.message;
  restarted.Flush();
  EXPECT_EQ(calls_after_restart, 0);
  EXPECT_EQ(delivered.size(), 1u);
  const nlohmann::json document = nlohmann::json::parse(ReadFile(state_file()));
  ASSERT_EQ(document.at("reports").size(), 1u);
  EXPECT_EQ(document.at("reports")[0].at("assignment_id").get<std::string>(), leftover);
  EXPECT_TRUE(document.at("reports")[0].at("settled").get<bool>());
}

}  // namespace
}  // namespace mcode::agent_modules::bunny
