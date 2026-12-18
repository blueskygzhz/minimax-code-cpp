#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "agent-modules/bunny/assignment_queue.h"
#include "agent-modules/bunny/assignment_store.h"
#include "shared/uuid.h"

namespace mcode::agent_modules::bunny {
namespace fs = std::filesystem;
namespace {

using State = AssignmentState;

std::string ReadFile(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// State name -> number of records with it, as record.json files on disk say.
std::map<std::string, int> DiskStateCounts(const fs::path& root) {
  std::map<std::string, int> counts;
  std::error_code ec;
  for (const fs::directory_entry& entry : fs::directory_iterator(root, ec)) {
    const fs::path file = entry.path() / "record.json";
    if (!fs::is_regular_file(file)) continue;
    const nlohmann::json doc = nlohmann::json::parse(ReadFile(file));
    ++counts[doc.at("state").get<std::string>()];
  }
  return counts;
}

// The same count as the records the store holds in memory.
std::map<std::string, int> MemoryStateCounts(const AssignmentStore& store) {
  std::map<std::string, int> counts;
  for (const AssignmentRecord& record : store.ListAll()) {
    ++counts[AssignmentStateName(record.state)];
  }
  return counts;
}

class AssignmentSlotsTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-slots-" + std::to_string(getpid()) + "-" + shared::NewUuid());
    fs::create_directories(tmp_);
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(tmp_, ec);
  }

  // Mirrors <dataDir>/bunny/assignments.
  fs::path root() const { return tmp_ / "bunny" / "assignments"; }
  fs::path ledger_file(const std::string& id) const { return root() / id / "events.jsonl"; }
  fs::path record_file(const std::string& id) const { return root() / id / "record.json"; }

  AssignmentRecord Dispatch(AssignmentQueue& queue, const std::string& goal) {
    AssignmentRecord record;
    shared::Error error;
    EXPECT_TRUE(queue.Dispatch("coord", goal, {}, "", record, error)) << error.message;
    return record;
  }

  AssignmentRecord Move(AssignmentQueue& queue, const std::string& id, State to) {
    AssignmentRecord moved;
    shared::Error error;
    EXPECT_TRUE(queue.Transition(id, to, moved, error)) << error.message;
    return moved;
  }

  State StateOf(const AssignmentQueue& queue, const std::string& id) const {
    AssignmentView view;
    shared::Error error;
    EXPECT_TRUE(queue.Get(id, view, error)) << error.message;
    return view.record.state;
  }

  int PositionOf(const AssignmentQueue& queue, const std::string& id) const {
    AssignmentView view;
    shared::Error error;
    EXPECT_TRUE(queue.Get(id, view, error)) << error.message;
    return view.queue_position;
  }

  // The queued ids, oldest first, as ListQueued reports them with their places.
  std::vector<std::string> QueuedIds(const AssignmentQueue& queue) const {
    std::vector<std::string> ids;
    int expected_place = 1;
    for (const AssignmentView& view : queue.ListQueued()) {
      EXPECT_EQ(view.queue_position, expected_place++);
      ids.push_back(view.record.assignment_id);
    }
    return ids;
  }

  // The ids in the order they moved from queued to running, read from their ledgers. at_ms stamps
  // are strictly increasing within a store, so sorting by them gives the real order.
  std::vector<std::string> StartOrder(const AssignmentStore& store,
                                      const std::vector<std::string>& ids) const {
    std::vector<std::pair<std::int64_t, std::string>> starts;
    for (const std::string& id : ids) {
      std::vector<AssignmentEvent> events;
      shared::Error error;
      EXPECT_TRUE(store.Events(id, events, error)) << error.message;
      for (const AssignmentEvent& event : events) {
        if (event.from_state && *event.from_state == State::kQueued &&
            event.to_state == State::kRunning) {
          starts.emplace_back(event.at_ms, id);
        }
      }
    }
    std::sort(starts.begin(), starts.end());
    std::vector<std::string> order;
    for (const auto& start : starts) order.push_back(start.second);
    return order;
  }

  fs::path tmp_;
};

// A. Two slots: the third dispatch waits in the queue at place 1.
TEST_F(AssignmentSlotsTest, ThirdDispatchQueuesAtPlaceOneBehindTwoRunningTasks) {
  AssignmentStore store(root());
  AssignmentQueue queue(store, 2);
  const std::string first = Dispatch(queue, "first").assignment_id;
  const std::string second = Dispatch(queue, "second").assignment_id;
  const std::string third = Dispatch(queue, "third").assignment_id;

  EXPECT_EQ(StateOf(queue, first), State::kRunning);
  EXPECT_EQ(StateOf(queue, second), State::kRunning);
  EXPECT_EQ(StateOf(queue, third), State::kQueued);
  EXPECT_EQ(PositionOf(queue, first), -1);
  EXPECT_EQ(PositionOf(queue, second), -1);
  EXPECT_EQ(PositionOf(queue, third), 1);
  EXPECT_EQ(queue.OccupiedSlots(), 2);
  EXPECT_EQ(QueuedIds(queue), std::vector<std::string>({third}));
  EXPECT_EQ(DiskStateCounts(root()), MemoryStateCounts(store));
}

// A dispatch that finds a free slot is running when Dispatch returns, not queued.
TEST_F(AssignmentSlotsTest, DispatchWithFreeSlotIsRunningAndLedgerShowsTheStart) {
  AssignmentStore store(root());
  AssignmentQueue queue(store, 2);
  AssignmentRecord out;
  shared::Error error;
  ASSERT_TRUE(queue.Dispatch("coord", "direct", {}, "", out, error)) << error.message;
  EXPECT_EQ(out.state, State::kRunning);
  EXPECT_EQ(PositionOf(queue, out.assignment_id), -1);

  std::vector<AssignmentEvent> events;
  ASSERT_TRUE(store.Events(out.assignment_id, events, error)) << error.message;
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].to_state, State::kQueued);
  EXPECT_EQ(events[1].from_state, std::optional<State>(State::kQueued));
  EXPECT_EQ(events[1].to_state, State::kRunning);
}

// B. A running task that waits for an answer frees its slot; the queue head starts at once.
TEST_F(AssignmentSlotsTest, WaitingAnswerFreesSlotAndStartsTheQueueHeadAtOnce) {
  AssignmentStore store(root());
  AssignmentQueue queue(store, 2);
  const std::string first = Dispatch(queue, "first").assignment_id;
  const std::string second = Dispatch(queue, "second").assignment_id;
  const std::string third = Dispatch(queue, "third").assignment_id;

  Move(queue, first, State::kWaitingAnswer);

  EXPECT_EQ(StateOf(queue, first), State::kWaitingAnswer);
  EXPECT_EQ(StateOf(queue, third), State::kRunning);
  EXPECT_EQ(PositionOf(queue, third), -1);
  EXPECT_TRUE(queue.ListQueued().empty());
  // Two tasks hold a slot: second and the started third. The waiting first holds none.
  EXPECT_EQ(queue.OccupiedSlots(), 2);
  EXPECT_EQ(StateOf(queue, second), State::kRunning);
  EXPECT_EQ(DiskStateCounts(root()), MemoryStateCounts(store));

  // waiting_approval holds no slot either: with nothing queued, the slot simply frees.
  Move(queue, second, State::kWaitingApproval);
  EXPECT_EQ(queue.OccupiedSlots(), 1);
  EXPECT_EQ(StateOf(queue, second), State::kWaitingApproval);
}

// C1. Completing a running task with nothing queued starts nothing.
TEST_F(AssignmentSlotsTest, CompletingWithEmptyQueueStartsNothing) {
  AssignmentStore store(root());
  AssignmentQueue queue(store, 2);
  const std::string first = Dispatch(queue, "first").assignment_id;
  const std::string second = Dispatch(queue, "second").assignment_id;
  std::vector<AssignmentEvent> before;
  shared::Error error;
  ASSERT_TRUE(store.Events(second, before, error)) << error.message;

  Move(queue, first, State::kCompleted);

  EXPECT_EQ(StateOf(queue, first), State::kCompleted);
  EXPECT_EQ(queue.OccupiedSlots(), 1);
  EXPECT_TRUE(queue.ListQueued().empty());
  std::vector<AssignmentEvent> after;
  ASSERT_TRUE(store.Events(second, after, error)) << error.message;
  EXPECT_EQ(after.size(), before.size());
  EXPECT_EQ(StartOrder(store, {first, second}), std::vector<std::string>({first, second}));
}

// C2. A release starts the oldest queued task, not the newest one.
TEST_F(AssignmentSlotsTest, ReleaseStartsTheOldestQueuedTaskFirst) {
  AssignmentStore store(root());
  AssignmentQueue queue(store, 2);
  const std::string r1 = Dispatch(queue, "r1").assignment_id;
  const std::string r2 = Dispatch(queue, "r2").assignment_id;
  const std::string r3 = Dispatch(queue, "r3").assignment_id;
  const std::string r4 = Dispatch(queue, "r4").assignment_id;
  ASSERT_EQ(QueuedIds(queue), std::vector<std::string>({r3, r4}));

  // r2 completes first, so r3 (the oldest queued) starts; r4 moves up to place 1.
  Move(queue, r2, State::kCompleted);
  EXPECT_EQ(StateOf(queue, r3), State::kRunning);
  EXPECT_EQ(StateOf(queue, r4), State::kQueued);
  EXPECT_EQ(PositionOf(queue, r4), 1);
  EXPECT_EQ(queue.OccupiedSlots(), 2);

  // A failed release frees its slot the same way.
  Move(queue, r1, State::kFailed);
  EXPECT_EQ(StateOf(queue, r4), State::kRunning);
  EXPECT_TRUE(queue.ListQueued().empty());
  EXPECT_EQ(StartOrder(store, {r1, r2, r3, r4}), std::vector<std::string>({r1, r2, r3, r4}));
}

// D. Five dispatches with two slots start strictly in dispatch order.
TEST_F(AssignmentSlotsTest, FiveDispatchesStartInDispatchOrder) {
  AssignmentStore store(root());
  AssignmentQueue queue(store, 2);
  std::vector<std::string> ids;
  for (int i = 1; i <= 5; ++i)
    ids.push_back(Dispatch(queue, "task " + std::to_string(i)).assignment_id);

  EXPECT_EQ(QueuedIds(queue), std::vector<std::string>({ids[2], ids[3], ids[4]}));
  // Each completion releases one slot; the oldest queued task takes it.
  Move(queue, ids[0], State::kCompleted);
  EXPECT_EQ(StateOf(queue, ids[2]), State::kRunning);
  Move(queue, ids[1], State::kCompleted);
  EXPECT_EQ(StateOf(queue, ids[3]), State::kRunning);
  Move(queue, ids[2], State::kCompleted);
  EXPECT_EQ(StateOf(queue, ids[4]), State::kRunning);

  EXPECT_EQ(StartOrder(store, ids), ids);
  EXPECT_TRUE(queue.ListQueued().empty());
  EXPECT_EQ(queue.OccupiedSlots(), 2);
}

// E. A restart keeps the occupancy and the queue places it had before.
TEST_F(AssignmentSlotsTest, RestartKeepsOccupancyAndQueuePositions) {
  std::vector<std::string> ids;
  std::map<std::string, std::string> ledgers_before;
  {
    AssignmentStore store(root());
    AssignmentQueue queue(store, 2);
    for (int i = 1; i <= 5; ++i)
      ids.push_back(Dispatch(queue, "task " + std::to_string(i)).assignment_id);
    Move(queue, ids[0], State::kWaitingAnswer);  // ids[2] starts
    ASSERT_EQ(queue.OccupiedSlots(), 2);
    ASSERT_EQ(QueuedIds(queue), std::vector<std::string>({ids[3], ids[4]}));
    for (const std::string& id : ids) ledgers_before[id] = ReadFile(ledger_file(id));
  }

  AssignmentStore restarted(root());
  AssignmentQueue queue(restarted, 2);
  EXPECT_TRUE(queue.warnings().empty());
  EXPECT_EQ(queue.OccupiedSlots(), 2);
  EXPECT_EQ(StateOf(queue, ids[0]), State::kWaitingAnswer);
  EXPECT_EQ(PositionOf(queue, ids[0]), -1);
  EXPECT_EQ(StateOf(queue, ids[1]), State::kRunning);
  EXPECT_EQ(StateOf(queue, ids[2]), State::kRunning);
  EXPECT_EQ(PositionOf(queue, ids[3]), 1);
  EXPECT_EQ(PositionOf(queue, ids[4]), 2);
  EXPECT_EQ(QueuedIds(queue), std::vector<std::string>({ids[3], ids[4]}));

  // Nothing was started or written by the restart itself.
  for (const std::string& id : ids) EXPECT_EQ(ReadFile(ledger_file(id)), ledgers_before[id]);

  // The restarted queue keeps the order: the oldest queued task starts next.
  Move(queue, ids[1], State::kCompleted);
  EXPECT_EQ(StateOf(queue, ids[3]), State::kRunning);
  EXPECT_EQ(QueuedIds(queue), std::vector<std::string>({ids[4]}));
}

// F. More tasks run than the limit after a restart: nothing is ended, nothing starts until the
// count is back below the limit, and a warning says so.
TEST_F(AssignmentSlotsTest, RestartAboveLimitKeepsRunningAndStartsNothingUntilBelowLimit) {
  std::vector<std::string> ids;
  {
    AssignmentStore store(root());
    AssignmentQueue wide(store, 3);
    for (int i = 1; i <= 5; ++i)
      ids.push_back(Dispatch(wide, "task " + std::to_string(i)).assignment_id);
    ASSERT_EQ(wide.OccupiedSlots(), 3);
    ASSERT_EQ(QueuedIds(wide), std::vector<std::string>({ids[3], ids[4]}));
  }

  AssignmentStore restarted(root());
  AssignmentQueue queue(restarted, 2);
  ASSERT_EQ(queue.warnings().size(), 1u);
  EXPECT_NE(queue.warnings()[0].find("3 assignments are running"), std::string::npos);
  EXPECT_NE(queue.warnings()[0].find("limit is 2"), std::string::npos);

  // Not terminated: the three running tasks are still running, on disk too.
  for (int i = 0; i < 3; ++i) EXPECT_EQ(StateOf(queue, ids[i]), State::kRunning);
  EXPECT_EQ(queue.OccupiedSlots(), 3);
  EXPECT_EQ(DiskStateCounts(root()).at("running"), 3);
  EXPECT_EQ(QueuedIds(queue), std::vector<std::string>({ids[3], ids[4]}));

  // Down to 2 running: still not below the limit, so nothing starts.
  Move(queue, ids[0], State::kCompleted);
  EXPECT_EQ(queue.OccupiedSlots(), 2);
  EXPECT_EQ(StateOf(queue, ids[3]), State::kQueued);
  EXPECT_EQ(QueuedIds(queue), std::vector<std::string>({ids[3], ids[4]}));

  // Down to 1 running: below the limit, so the oldest queued task starts.
  Move(queue, ids[1], State::kCompleted);
  EXPECT_EQ(StateOf(queue, ids[3]), State::kRunning);
  EXPECT_EQ(QueuedIds(queue), std::vector<std::string>({ids[4]}));
  EXPECT_EQ(queue.OccupiedSlots(), 2);
  EXPECT_EQ(queue.warnings().size(), 1u);
}

// A queued task that has a free slot after a restart (its start was interrupted) is started by the
// constructor, so no slot stays idle while a task waits.
TEST_F(AssignmentSlotsTest, RestartStartsAQueuedTaskThatHasAFreeSlot) {
  std::string id;
  {
    AssignmentStore store(root());
    AssignmentRecord record;
    shared::Error error;
    ASSERT_TRUE(store.Dispatch("coord", "interrupted", {}, "", record, error)) << error.message;
    id = record.assignment_id;
  }
  AssignmentStore restarted(root());
  AssignmentQueue queue(restarted, 2);
  EXPECT_EQ(StateOf(queue, id), State::kRunning);
  EXPECT_EQ(queue.OccupiedSlots(), 1);
}

// Queued tasks start only through the queue; a queued task can still be cancelled.
TEST_F(AssignmentSlotsTest, QueuedTaskCannotBeStartedOutsideTheQueueButCanBeCancelled) {
  AssignmentStore store(root());
  AssignmentQueue queue(store, 1);
  const std::string running = Dispatch(queue, "running").assignment_id;
  const std::string waiting = Dispatch(queue, "waiting").assignment_id;
  ASSERT_EQ(StateOf(queue, waiting), State::kQueued);

  AssignmentRecord refused;
  shared::Error error;
  EXPECT_FALSE(queue.Transition(waiting, State::kRunning, refused, error));
  EXPECT_EQ(error.code, "INVALID_TRANSITION");
  EXPECT_EQ(StateOf(queue, waiting), State::kQueued);
  EXPECT_EQ(queue.OccupiedSlots(), 1);

  Move(queue, waiting, State::kCancelled);
  EXPECT_EQ(StateOf(queue, waiting), State::kCancelled);
  EXPECT_TRUE(queue.ListQueued().empty());
  EXPECT_EQ(StateOf(queue, running), State::kRunning);
}

// The default limit is the upstream MAX_ACTIVE_ASSIGNMENTS, 20; the 21st task queues.
TEST_F(AssignmentSlotsTest, DefaultLimitIsTwentyAndTheTwentyFirstTaskQueues) {
  EXPECT_EQ(kDefaultMaxActiveAssignments, 20);
  AssignmentStore store(root());
  AssignmentQueue queue(store);
  EXPECT_EQ(queue.max_active(), 20);
  std::vector<std::string> ids;
  for (int i = 1; i <= 21; ++i)
    ids.push_back(Dispatch(queue, "task " + std::to_string(i)).assignment_id);
  EXPECT_EQ(queue.OccupiedSlots(), 20);
  EXPECT_EQ(StateOf(queue, ids[20]), State::kQueued);
  EXPECT_EQ(PositionOf(queue, ids[20]), 1);
}

TEST_F(AssignmentSlotsTest, LimitBelowOneIsRefused) {
  AssignmentStore store(root());
  EXPECT_THROW(AssignmentQueue(store, 0), std::invalid_argument);
}

// G1. The ledger append of the queued start fails: the release still stands, the queued task keeps
// its place, and the counts match what is on disk.
TEST_F(AssignmentSlotsTest, FailedLedgerWriteOfQueuedStartKeepsCountsEqualToDisk) {
  AssignmentStore store(root());
  AssignmentQueue queue(store, 2);
  const std::string r1 = Dispatch(queue, "r1").assignment_id;
  const std::string r2 = Dispatch(queue, "r2").assignment_id;
  const std::string r3 = Dispatch(queue, "r3").assignment_id;

  // r3's events.jsonl cannot be opened for appending: a directory sits where the file is.
  const fs::path parked = tmp_ / "parked-ledger";
  fs::rename(ledger_file(r3), parked);
  fs::create_directory(ledger_file(r3));

  Move(queue, r1, State::kCompleted);

  EXPECT_EQ(StateOf(queue, r1), State::kCompleted);
  EXPECT_EQ(StateOf(queue, r2), State::kRunning);
  EXPECT_EQ(StateOf(queue, r3), State::kQueued);
  EXPECT_EQ(PositionOf(queue, r3), 1);
  EXPECT_EQ(queue.OccupiedSlots(), 1);
  ASSERT_EQ(queue.warnings().size(), 1u);
  EXPECT_NE(queue.warnings()[0].find(r3), std::string::npos);
  EXPECT_EQ(DiskStateCounts(root()), MemoryStateCounts(store));
  EXPECT_EQ(MemoryStateCounts(store).at("running"), 1);
  EXPECT_EQ(MemoryStateCounts(store).at("queued"), 1);

  // Once the ledger is writable again, the retry starts r3 and the count is 2 on disk.
  fs::remove(ledger_file(r3));
  fs::rename(parked, ledger_file(r3));
  queue.StartPending();
  EXPECT_EQ(StateOf(queue, r3), State::kRunning);
  EXPECT_EQ(queue.OccupiedSlots(), 2);
  EXPECT_EQ(queue.warnings().size(), 1u);
  EXPECT_EQ(DiskStateCounts(root()), MemoryStateCounts(store));
  EXPECT_EQ(DiskStateCounts(root()).at("running"), 2);
}

// G2. The record write of the queued start fails after its ledger line was appended: the line is
// cut away again, so the ledger, the record and the counts all still say queued.
TEST_F(AssignmentSlotsTest, FailedRecordWriteOfQueuedStartRollsBackLedgerAndKeepsCounts) {
  AssignmentStore store(root());
  AssignmentQueue queue(store, 2);
  const std::string r1 = Dispatch(queue, "r1").assignment_id;
  const std::string r2 = Dispatch(queue, "r2").assignment_id;
  const std::string r3 = Dispatch(queue, "r3").assignment_id;
  const std::string ledger_before = ReadFile(ledger_file(r3));

  // r3's record.json cannot be replaced: a directory sits where the file is.
  fs::remove(record_file(r3));
  fs::create_directory(record_file(r3));

  Move(queue, r1, State::kFailed);

  EXPECT_EQ(StateOf(queue, r1), State::kFailed);
  EXPECT_EQ(StateOf(queue, r2), State::kRunning);
  EXPECT_EQ(StateOf(queue, r3), State::kQueued);
  EXPECT_EQ(PositionOf(queue, r3), 1);
  EXPECT_EQ(queue.OccupiedSlots(), 1);
  ASSERT_EQ(queue.warnings().size(), 1u);
  EXPECT_EQ(ReadFile(ledger_file(r3)), ledger_before);
  std::vector<AssignmentEvent> events;
  shared::Error error;
  ASSERT_TRUE(store.Events(r3, events, error)) << error.message;
  EXPECT_EQ(events.size(), 1u);
  EXPECT_EQ(MemoryStateCounts(store).at("running"), 1);
  EXPECT_EQ(MemoryStateCounts(store).at("queued"), 1);

  // The obstacle is removed; the retry starts r3 and ledger and record agree again.
  fs::remove(record_file(r3));
  queue.StartPending();
  EXPECT_EQ(StateOf(queue, r3), State::kRunning);
  EXPECT_EQ(queue.OccupiedSlots(), 2);
  EXPECT_EQ(queue.warnings().size(), 1u);
  EXPECT_EQ(DiskStateCounts(root()), MemoryStateCounts(store));
  EXPECT_EQ(DiskStateCounts(root()).at("running"), 2);
}

}  // namespace
}  // namespace mcode::agent_modules::bunny
