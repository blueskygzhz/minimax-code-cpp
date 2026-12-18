#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <unistd.h>

#include "agent-modules/bunny/assignment_store.h"
#include "shared/uuid.h"

namespace mcode::agent_modules::bunny {
namespace fs = std::filesystem;
namespace {

using State = AssignmentState;

constexpr std::array<State, 7> kAllStates = {
    State::kQueued,        State::kRunning,  State::kWaitingAnswer, State::kWaitingApproval,
    State::kCompleted,     State::kFailed,   State::kCancelled,
};

// The only transitions the state machine allows. A waiting task fails when its process stops (the
// restart), so waiting_answer and waiting_approval -> failed are allowed too.
const std::set<std::pair<State, State>> kAllowedEdges = {
    {State::kQueued, State::kRunning},
    {State::kQueued, State::kCancelled},
    {State::kRunning, State::kWaitingAnswer},
    {State::kRunning, State::kWaitingApproval},
    {State::kRunning, State::kCompleted},
    {State::kRunning, State::kFailed},
    {State::kRunning, State::kCancelled},
    {State::kWaitingAnswer, State::kRunning},
    {State::kWaitingAnswer, State::kFailed},
    {State::kWaitingApproval, State::kRunning},
    {State::kWaitingApproval, State::kFailed},
};

std::string ReadFile(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Restores owner permissions on a directory when the test scope ends, so cleanup can remove it.
class PermissionGuard {
 public:
  explicit PermissionGuard(fs::path path) : path_(std::move(path)) {}
  ~PermissionGuard() {
    std::error_code ec;
    fs::permissions(path_, fs::perms::owner_all, ec);
  }

 private:
  fs::path path_;
};

bool SameRecord(const AssignmentRecord& a, const AssignmentRecord& b) {
  return a.assignment_id == b.assignment_id && a.space_id == b.space_id &&
         a.assigner_session_id == b.assigner_session_id && a.session_id == b.session_id &&
         a.goal == b.goal && a.done_when == b.done_when && a.report_back == b.report_back &&
         a.state == b.state && a.work_dir == b.work_dir && a.created_at == b.created_at &&
         a.updated_at == b.updated_at;
}

// Whether `child` is inside `parent` (both are absolute paths).
bool Within(const std::string& parent, const std::string& child) {
  return child.rfind(parent + "/", 0) == 0;
}

// Checks every field of record.json against `record`.
void ExpectOnDisk(const fs::path& file, const AssignmentRecord& record) {
  const nlohmann::json doc = nlohmann::json::parse(ReadFile(file));
  EXPECT_EQ(doc.at("assignment_id").get<std::string>(), record.assignment_id);
  EXPECT_EQ(doc.at("space_id").get<std::string>(), record.space_id);
  EXPECT_EQ(doc.at("assigner_session_id").get<std::string>(), record.assigner_session_id);
  EXPECT_EQ(doc.at("session_id").get<std::string>(), record.session_id);
  EXPECT_EQ(doc.at("goal").get<std::string>(), record.goal);
  EXPECT_EQ(doc.at("done_when").get<std::vector<std::string>>(), record.done_when);
  EXPECT_EQ(doc.at("report_back").get<bool>(), record.report_back);
  EXPECT_EQ(doc.at("state").get<std::string>(), AssignmentStateName(record.state));
  EXPECT_EQ(doc.at("work_dir").get<std::string>(), record.work_dir);
  EXPECT_EQ(doc.at("created_at").get<std::int64_t>(), record.created_at);
  EXPECT_EQ(doc.at("updated_at").get<std::int64_t>(), record.updated_at);
}

// The transitions that bring a fresh queued record to `state`.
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
      return {State::kCancelled};
  }
  return {};
}

class AssignmentStoreTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-assignment-" + std::to_string(getpid()) + "-" + shared::NewUuid());
    fs::create_directories(tmp_);
  }

  void TearDown() override {
    std::error_code ec;
    fs::permissions(root(), fs::perms::owner_all, ec);
    fs::remove_all(tmp_, ec);
  }

  // Mirrors <dataDir>/bunny/assignments.
  fs::path root() const { return tmp_ / "bunny" / "assignments"; }
  fs::path record_file(const std::string& id) const { return root() / id / "record.json"; }

  // Dispatches one task; the record comes back empty when the dispatch failed.
  AssignmentRecord Dispatch(AssignmentStore& store, const std::string& assigner,
                            const std::string& goal) {
    AssignmentRecord record;
    shared::Error error;
    EXPECT_TRUE(store.Dispatch(assigner, goal, {}, "", record, error)) << error.message;
    return record;
  }

  // Brings a fresh queued record to `state` and returns its id.
  std::string DriveTo(AssignmentStore& store, State state) {
    const std::string id = Dispatch(store, "coord", "goal").assignment_id;
    for (State step : PathTo(state)) {
      AssignmentRecord moved;
      shared::Error error;
      EXPECT_TRUE(store.Transition(id, step, moved, error)) << error.message;
    }
    return id;
  }

  fs::path tmp_;
};

TEST_F(AssignmentStoreTest, TwoDispatchesFromOneCoordinatorGetSeparateSessionsAndDirectories) {
  AssignmentStore store(root());
  AssignmentRecord first;
  AssignmentRecord second;
  shared::Error error;
  ASSERT_TRUE(store.Dispatch("coord", "write the parser", {"tests pass"}, "space-1", first, error))
      << error.message;
  ASSERT_TRUE(store.Dispatch("coord", "write the docs", {}, "", second, error)) << error.message;

  EXPECT_NE(first.assignment_id, second.assignment_id);
  EXPECT_NE(first.session_id, second.session_id);
  EXPECT_NE(first.work_dir, second.work_dir);
  EXPECT_TRUE(fs::is_directory(first.work_dir));
  EXPECT_TRUE(fs::is_directory(second.work_dir));
  EXPECT_FALSE(Within(first.work_dir, second.work_dir));
  EXPECT_FALSE(Within(second.work_dir, first.work_dir));

  EXPECT_TRUE(fs::path(first.work_dir).is_absolute());
  EXPECT_EQ(first.work_dir, (root() / first.assignment_id / "work").string());
  EXPECT_EQ(first.state, AssignmentState::kQueued);
  EXPECT_TRUE(first.report_back);
  EXPECT_EQ(first.space_id, "space-1");
  EXPECT_EQ(first.done_when, std::vector<std::string>{"tests pass"});
  EXPECT_TRUE(second.space_id.empty());
  EXPECT_TRUE(second.done_when.empty());
  EXPECT_TRUE(fs::is_regular_file(record_file(first.assignment_id)));
  ExpectOnDisk(record_file(first.assignment_id), first);
  ExpectOnDisk(record_file(second.assignment_id), second);
}

TEST_F(AssignmentStoreTest, LegalChainMovesStateAndUpdatedAtOnDiskAndInMemory) {
  AssignmentStore store(root());
  const AssignmentRecord dispatched = Dispatch(store, "coord", "ship P17b");
  const std::string& id = dispatched.assignment_id;
  std::int64_t previous = dispatched.updated_at;

  const std::vector<State> chain = {State::kRunning, State::kWaitingAnswer, State::kRunning,
                                    State::kCompleted};
  for (State step : chain) {
    AssignmentRecord moved;
    shared::Error error;
    ASSERT_TRUE(store.Transition(id, step, moved, error)) << error.message;
    EXPECT_EQ(moved.state, step);
    EXPECT_GT(moved.updated_at, previous);
    EXPECT_EQ(moved.created_at, dispatched.created_at);
    previous = moved.updated_at;

    AssignmentRecord in_memory;
    ASSERT_TRUE(store.Get(id, in_memory, error)) << error.message;
    EXPECT_TRUE(SameRecord(in_memory, moved));
    ExpectOnDisk(record_file(id), moved);
  }
}

TEST_F(AssignmentStoreTest, IllegalTransitionsAreRefusedAndRecordFileIsUnchanged) {
  // Every pair of states: the eleven allowed edges move, every other pair is refused with
  // INVALID_TRANSITION and leaves record.json byte for byte as it was.
  AssignmentStore store(root());
  for (State from : kAllStates) {
    for (State to : kAllStates) {
      const std::string id = DriveTo(store, from);
      const std::string before = ReadFile(record_file(id));
      AssignmentRecord out;
      shared::Error error;
      const bool allowed = kAllowedEdges.count({from, to}) > 0;
      const std::string label =
          std::string(AssignmentStateName(from)) + " -> " + AssignmentStateName(to);
      if (allowed) {
        EXPECT_TRUE(store.Transition(id, to, out, error)) << label << ": " << error.message;
        EXPECT_EQ(out.state, to) << label;
        continue;
      }
      EXPECT_FALSE(store.Transition(id, to, out, error)) << label;
      EXPECT_EQ(error.code, "INVALID_TRANSITION") << label;
      EXPECT_EQ(ReadFile(record_file(id)), before) << label;
      AssignmentRecord unchanged;
      ASSERT_TRUE(store.Get(id, unchanged, error)) << error.message;
      EXPECT_EQ(unchanged.state, from) << label;
    }
  }
}

TEST_F(AssignmentStoreTest, NamedIllegalTransitionsAreRefused) {
  AssignmentStore store(root());
  shared::Error error;
  AssignmentRecord out;

  const std::string queued = Dispatch(store, "coord", "a").assignment_id;
  const std::string before_queued = ReadFile(record_file(queued));
  EXPECT_FALSE(store.Transition(queued, State::kCompleted, out, error));
  EXPECT_EQ(error.code, "INVALID_TRANSITION");
  EXPECT_EQ(ReadFile(record_file(queued)), before_queued);

  const std::string done = DriveTo(store, State::kCompleted);
  const std::string before_done = ReadFile(record_file(done));
  EXPECT_FALSE(store.Transition(done, State::kRunning, out, error));
  EXPECT_EQ(error.code, "INVALID_TRANSITION");
  EXPECT_EQ(ReadFile(record_file(done)), before_done);

  for (State terminal : {State::kFailed, State::kCancelled}) {
    const std::string id = DriveTo(store, terminal);
    const std::string before = ReadFile(record_file(id));
    EXPECT_FALSE(store.Transition(id, State::kRunning, out, error));
    EXPECT_EQ(error.code, "INVALID_TRANSITION");
    EXPECT_EQ(ReadFile(record_file(id)), before);
  }
}

TEST_F(AssignmentStoreTest, RestartRestoresRecordsAndKeepsRunningStatus) {
  std::vector<AssignmentRecord> coord_a_before;
  AssignmentRecord z_before;
  {
    AssignmentStore store(root());
    const AssignmentRecord x = Dispatch(store, "coord-a", "x");
    Dispatch(store, "coord-a", "y");
    const AssignmentRecord z = Dispatch(store, "coord-b", "z");
    shared::Error error;
    AssignmentRecord scratch;
    ASSERT_TRUE(store.Transition(x.assignment_id, State::kRunning, scratch, error))
        << error.message;
    ASSERT_TRUE(store.Transition(z.assignment_id, State::kRunning, scratch, error))
        << error.message;
    ASSERT_TRUE(store.Transition(z.assignment_id, State::kCompleted, z_before, error))
        << error.message;
    ASSERT_TRUE(store.ListByAssigner("coord-a", coord_a_before, error)) << error.message;
  }
  ASSERT_EQ(coord_a_before.size(), 2u);
  EXPECT_EQ(coord_a_before[0].goal, "x");
  EXPECT_EQ(coord_a_before[1].goal, "y");

  AssignmentStore restarted(root());
  EXPECT_TRUE(restarted.load_warnings().empty());
  shared::Error error;
  std::vector<AssignmentRecord> coord_a_after;
  ASSERT_TRUE(restarted.ListByAssigner("coord-a", coord_a_after, error)) << error.message;
  ASSERT_EQ(coord_a_after.size(), coord_a_before.size());
  for (std::size_t i = 0; i < coord_a_after.size(); ++i) {
    EXPECT_TRUE(SameRecord(coord_a_after[i], coord_a_before[i])) << "index " << i;
  }

  // The running task stays running; nothing is rewritten on restart.
  EXPECT_EQ(coord_a_after[0].state, State::kRunning);
  EXPECT_EQ(coord_a_after[1].state, State::kQueued);
  ExpectOnDisk(record_file(coord_a_after[0].assignment_id), coord_a_after[0]);

  AssignmentRecord z_after;
  ASSERT_TRUE(restarted.Get(z_before.assignment_id, z_after, error)) << error.message;
  EXPECT_TRUE(SameRecord(z_after, z_before));
  EXPECT_EQ(z_after.state, State::kCompleted);

  // A dispatch after restart is stamped after everything already on disk, and the restarted
  // store keeps working: the running task can still be completed.
  AssignmentRecord later = Dispatch(restarted, "coord-a", "later");
  EXPECT_GT(later.created_at, z_before.updated_at);
  AssignmentRecord completed;
  ASSERT_TRUE(restarted.Transition(coord_a_after[0].assignment_id, State::kCompleted, completed,
                                   error))
      << error.message;
  EXPECT_EQ(completed.state, State::kCompleted);
}

TEST_F(AssignmentStoreTest, ListByAssignerReturnsOnlyThatCoordinatorsTasksInCreationOrder) {
  AssignmentStore store(root());
  const AssignmentRecord a1 = Dispatch(store, "coord-a", "a1");
  const AssignmentRecord b1 = Dispatch(store, "coord-b", "b1");
  const AssignmentRecord a2 = Dispatch(store, "coord-a", "a2");

  shared::Error error;
  std::vector<AssignmentRecord> a_list;
  ASSERT_TRUE(store.ListByAssigner("coord-a", a_list, error)) << error.message;
  ASSERT_EQ(a_list.size(), 2u);
  EXPECT_EQ(a_list[0].assignment_id, a1.assignment_id);
  EXPECT_EQ(a_list[1].assignment_id, a2.assignment_id);
  for (const AssignmentRecord& record : a_list) EXPECT_EQ(record.assigner_session_id, "coord-a");

  std::vector<AssignmentRecord> b_list;
  ASSERT_TRUE(store.ListByAssigner("coord-b", b_list, error)) << error.message;
  ASSERT_EQ(b_list.size(), 1u);
  EXPECT_EQ(b_list[0].assignment_id, b1.assignment_id);

  std::vector<AssignmentRecord> none;
  ASSERT_TRUE(store.ListByAssigner("coord-c", none, error)) << error.message;
  EXPECT_TRUE(none.empty());
}

TEST_F(AssignmentStoreTest, InvalidInputAndUnknownIdsAreRefused) {
  AssignmentStore store(root());
  AssignmentRecord out;
  shared::Error error;

  EXPECT_FALSE(store.Dispatch("coord", "", {}, "", out, error));
  EXPECT_EQ(error.code, "INVALID_ARGUMENT");
  EXPECT_FALSE(store.Dispatch("coord", " \t\n", {}, "", out, error));
  EXPECT_EQ(error.code, "INVALID_ARGUMENT");
  EXPECT_FALSE(store.Dispatch("", "goal", {}, "", out, error));
  EXPECT_EQ(error.code, "INVALID_ARGUMENT");
  EXPECT_FALSE(store.Dispatch("  ", "goal", {}, "", out, error));
  EXPECT_EQ(error.code, "INVALID_ARGUMENT");

  EXPECT_FALSE(store.Transition("", State::kRunning, out, error));
  EXPECT_EQ(error.code, "INVALID_ARGUMENT");
  const std::string unknown = shared::NewUuid();
  EXPECT_FALSE(store.Transition(unknown, State::kRunning, out, error));
  EXPECT_EQ(error.code, "NOT_FOUND");
  EXPECT_FALSE(store.Get(unknown, out, error));
  EXPECT_EQ(error.code, "NOT_FOUND");
  EXPECT_FALSE(store.Get("", out, error));
  EXPECT_EQ(error.code, "INVALID_ARGUMENT");

  std::vector<AssignmentRecord> listed;
  EXPECT_FALSE(store.ListByAssigner("", listed, error));
  EXPECT_EQ(error.code, "INVALID_ARGUMENT");

  // Refused calls wrote nothing: the store directory was never created.
  EXPECT_FALSE(fs::exists(root()));
}

TEST_F(AssignmentStoreTest, FailedRecordWriteLeavesRecordAndStateUnchanged) {
  if (geteuid() == 0) GTEST_SKIP() << "root ignores directory permissions";

  AssignmentStore store(root());
  const AssignmentRecord dispatched = Dispatch(store, "coord", "goal");
  const std::string& id = dispatched.assignment_id;
  shared::Error error;
  AssignmentRecord running;
  ASSERT_TRUE(store.Transition(id, State::kRunning, running, error)) << error.message;
  const std::string before = ReadFile(record_file(id));

  {
    // The assignment directory becomes read-only, so record.json.tmp cannot be created.
    PermissionGuard guard(root() / id);
    fs::permissions(root() / id, fs::perms::owner_read | fs::perms::owner_exec,
                    fs::perm_options::replace);
    AssignmentRecord refused;
    EXPECT_FALSE(store.Transition(id, State::kWaitingAnswer, refused, error));
    EXPECT_EQ(error.code, "STORAGE_ERROR");
  }

  EXPECT_EQ(ReadFile(record_file(id)), before);
  AssignmentRecord in_memory;
  ASSERT_TRUE(store.Get(id, in_memory, error)) << error.message;
  EXPECT_TRUE(SameRecord(in_memory, running));
  EXPECT_EQ(in_memory.state, State::kRunning);

  // Once the directory is writable again the same move succeeds.
  AssignmentRecord moved;
  ASSERT_TRUE(store.Transition(id, State::kWaitingAnswer, moved, error)) << error.message;
  EXPECT_EQ(moved.state, State::kWaitingAnswer);
  ExpectOnDisk(record_file(id), moved);
}

TEST_F(AssignmentStoreTest, UnreadableRecordIsReportedAndLeftAlone) {
  AssignmentStore store(root());
  const AssignmentRecord good = Dispatch(store, "coord", "good");

  const std::string broken_id = "00000000-0000-4000-8000-000000000001";
  fs::create_directories(root() / broken_id);
  {
    std::ofstream out(root() / broken_id / "record.json", std::ios::binary);
    out << "{not json";
  }
  const std::string before = ReadFile(root() / broken_id / "record.json");

  AssignmentStore restarted(root());
  EXPECT_EQ(restarted.load_warnings().size(), 1u);
  EXPECT_EQ(ReadFile(root() / broken_id / "record.json"), before);

  shared::Error error;
  AssignmentRecord out;
  ASSERT_TRUE(restarted.Get(good.assignment_id, out, error)) << error.message;
  EXPECT_TRUE(SameRecord(out, good));
  EXPECT_FALSE(restarted.Get(broken_id, out, error));
  EXPECT_EQ(error.code, "NOT_FOUND");
}

}  // namespace
}  // namespace mcode::agent_modules::bunny
