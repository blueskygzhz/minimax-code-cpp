#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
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

std::string ReadFile(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// The lines of a file without their newlines.
std::vector<std::string> SplitLines(const std::string& text) {
  std::vector<std::string> lines;
  std::string current;
  for (char c : text) {
    if (c == '\n') {
      lines.push_back(current);
      current.clear();
    } else {
      current.push_back(c);
    }
  }
  if (!current.empty()) lines.push_back(current);
  return lines;
}

void WriteFile(const fs::path& file, const std::string& text) {
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  out << text;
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

class AssignmentLedgerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-ledger-" + std::to_string(getpid()) + "-" + shared::NewUuid());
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
  fs::path ledger_file(const std::string& id) const { return root() / id / "events.jsonl"; }

  AssignmentRecord Dispatch(AssignmentStore& store, const std::string& goal) {
    AssignmentRecord record;
    shared::Error error;
    EXPECT_TRUE(store.Dispatch("coord", goal, {}, "", record, error)) << error.message;
    return record;
  }

  // Moves `id` through `steps`, each of which must be allowed.
  void Move(AssignmentStore& store, const std::string& id, const std::vector<State>& steps) {
    for (State step : steps) {
      AssignmentRecord moved;
      shared::Error error;
      EXPECT_TRUE(store.Transition(id, step, moved, error)) << error.message;
    }
  }

  std::vector<std::string> LedgerLines(const std::string& id) const {
    return SplitLines(ReadFile(ledger_file(id)));
  }

  void WriteLedgerLines(const std::string& id, const std::vector<std::string>& lines) const {
    std::string text;
    for (const std::string& line : lines) text += line + "\n";
    WriteFile(ledger_file(id), text);
  }

  fs::path tmp_;
};

TEST_F(AssignmentLedgerTest, DispatchAndTwoTransitionsWriteThreeOrderedEvents) {
  AssignmentStore store(root());
  const AssignmentRecord dispatched = Dispatch(store, "ship P17c");
  const std::string& id = dispatched.assignment_id;
  shared::Error error;
  AssignmentRecord running;
  ASSERT_TRUE(store.Transition(id, State::kRunning, running, error)) << error.message;
  AssignmentRecord waiting;
  ASSERT_TRUE(store.Transition(id, State::kWaitingAnswer, waiting, error)) << error.message;

  const std::vector<std::string> lines = LedgerLines(id);
  ASSERT_EQ(lines.size(), 3u);

  std::vector<nlohmann::json> events;
  for (const std::string& line : lines) events.push_back(nlohmann::json::parse(line));
  EXPECT_EQ(events[0]["seq"].get<std::int64_t>(), 1);
  EXPECT_EQ(events[1]["seq"].get<std::int64_t>(), 2);
  EXPECT_EQ(events[2]["seq"].get<std::int64_t>(), 3);

  EXPECT_EQ(events[0]["type"], "dispatched");
  EXPECT_TRUE(events[0]["from_state"].is_null());
  EXPECT_EQ(events[0]["to_state"], "queued");
  EXPECT_EQ(events[0]["at_ms"].get<std::int64_t>(), dispatched.created_at);

  EXPECT_EQ(events[1]["type"], "transition");
  EXPECT_EQ(events[1]["from_state"], "queued");
  EXPECT_EQ(events[1]["to_state"], "running");
  EXPECT_EQ(events[1]["at_ms"].get<std::int64_t>(), running.updated_at);

  EXPECT_EQ(events[2]["type"], "transition");
  EXPECT_EQ(events[2]["from_state"], "running");
  EXPECT_EQ(events[2]["to_state"], "waiting_answer");
  EXPECT_EQ(events[2]["at_ms"].get<std::int64_t>(), waiting.updated_at);

  std::set<std::string> event_ids;
  for (const nlohmann::json& event : events) {
    EXPECT_EQ(event["assignment_id"], id);
    event_ids.insert(event["event_id"].get<std::string>());
  }
  EXPECT_EQ(event_ids.size(), 3u);
  for (const std::string& event_id : event_ids) EXPECT_EQ(event_id.size(), 36u);

  std::vector<AssignmentEvent> listed;
  ASSERT_TRUE(store.Events(id, listed, error)) << error.message;
  ASSERT_EQ(listed.size(), 3u);
  for (std::size_t i = 0; i < listed.size(); ++i) {
    EXPECT_EQ(listed[i].seq, static_cast<std::int64_t>(i) + 1);
    EXPECT_EQ(listed[i].event_id, events[i]["event_id"].get<std::string>());
  }
  EXPECT_EQ(listed[0].type, AssignmentEventType::kDispatched);
  EXPECT_FALSE(listed[0].from_state.has_value());
  EXPECT_EQ(listed[1].type, AssignmentEventType::kTransition);
  EXPECT_EQ(listed[1].from_state, std::optional<State>(State::kQueued));
  EXPECT_EQ(listed[1].to_state, State::kRunning);
  EXPECT_EQ(listed[2].from_state, std::optional<State>(State::kRunning));
  EXPECT_EQ(listed[2].to_state, State::kWaitingAnswer);
}

TEST_F(AssignmentLedgerTest, DeletedRecordIsRebuiltFromEventsAfterRestart) {
  std::string id;
  AssignmentRecord before;
  std::string ledger_before;
  {
    AssignmentStore store(root());
    id = Dispatch(store, "goal").assignment_id;
    Move(store, id, {State::kRunning, State::kWaitingAnswer});
    shared::Error error;
    ASSERT_TRUE(store.Get(id, before, error)) << error.message;
    ledger_before = ReadFile(ledger_file(id));
  }
  fs::remove(record_file(id));

  AssignmentStore restarted(root());
  EXPECT_FALSE(restarted.load_warnings().empty());
  shared::Error error;
  AssignmentRecord after;
  ASSERT_TRUE(restarted.Get(id, after, error)) << error.message;
  EXPECT_TRUE(SameRecord(after, before));
  EXPECT_EQ(after.state, State::kWaitingAnswer);
  EXPECT_EQ(ReadFile(ledger_file(id)), ledger_before);
  ASSERT_TRUE(fs::is_regular_file(record_file(id)));
  ExpectOnDisk(record_file(id), after);
}

TEST_F(AssignmentLedgerTest, CorruptRecordIsRebuiltFromEventsAfterRestart) {
  std::string id;
  AssignmentRecord before;
  {
    AssignmentStore store(root());
    id = Dispatch(store, "goal").assignment_id;
    Move(store, id, {State::kRunning});
    shared::Error error;
    ASSERT_TRUE(store.Get(id, before, error)) << error.message;
  }
  WriteFile(record_file(id), "this is not json");
  const std::string ledger_before = ReadFile(ledger_file(id));

  AssignmentStore restarted(root());
  EXPECT_FALSE(restarted.load_warnings().empty());
  shared::Error error;
  AssignmentRecord after;
  ASSERT_TRUE(restarted.Get(id, after, error)) << error.message;
  EXPECT_EQ(after.state, State::kRunning);
  EXPECT_TRUE(SameRecord(after, before));
  EXPECT_EQ(ReadFile(ledger_file(id)), ledger_before);
  ExpectOnDisk(record_file(id), after);
}

TEST_F(AssignmentLedgerTest, RepeatedEventIdIsAppliedOnce) {
  std::string id;
  {
    AssignmentStore store(root());
    id = Dispatch(store, "goal").assignment_id;
    Move(store, id, {State::kRunning, State::kWaitingAnswer});
  }
  // A replayed write: the seq 2 line (running) is appended again, after waiting_answer.
  std::vector<std::string> lines = LedgerLines(id);
  ASSERT_EQ(lines.size(), 3u);
  const std::string duplicate = lines[1];
  lines.push_back(duplicate);
  WriteLedgerLines(id, lines);
  fs::remove(record_file(id));

  AssignmentStore restarted(root());
  shared::Error error;
  AssignmentRecord out;
  ASSERT_TRUE(restarted.Get(id, out, error)) << error.message;
  EXPECT_EQ(out.state, State::kWaitingAnswer);
  std::vector<AssignmentEvent> events;
  ASSERT_TRUE(restarted.Events(id, events, error)) << error.message;
  ASSERT_EQ(events.size(), 3u);
  EXPECT_EQ(events[2].seq, 3);
  EXPECT_EQ(events[2].to_state, State::kWaitingAnswer);
  EXPECT_EQ(LedgerLines(id).size(), 4u);  // the file itself is left as it was
}

TEST_F(AssignmentLedgerTest, MissingMiddleLineMarksTheAssignmentCorrupt) {
  AssignmentStore store(root());
  const std::string broken = Dispatch(store, "broken").assignment_id;
  Move(store, broken, {State::kRunning, State::kWaitingAnswer});
  const std::string healthy = Dispatch(store, "healthy").assignment_id;
  const std::string record_before = ReadFile(record_file(broken));

  std::vector<std::string> lines = LedgerLines(broken);
  ASSERT_EQ(lines.size(), 3u);
  lines.erase(lines.begin() + 1);  // seq 1, then seq 3
  WriteLedgerLines(broken, lines);
  const std::string ledger_before = ReadFile(ledger_file(broken));

  AssignmentStore restarted(root());
  ASSERT_EQ(restarted.load_warnings().size(), 1u);
  EXPECT_NE(restarted.load_warnings()[0].find("events.jsonl"), std::string::npos);
  EXPECT_NE(restarted.load_warnings()[0].find("seq 3"), std::string::npos);

  AssignmentRecord out;
  shared::Error error;
  EXPECT_FALSE(restarted.Get(broken, out, error));
  EXPECT_EQ(error.code, "NOT_FOUND");
  std::vector<AssignmentEvent> events;
  EXPECT_FALSE(restarted.Events(broken, events, error));
  EXPECT_EQ(error.code, "LEDGER_CORRUPT");

  // Nothing is deleted or rewritten, and the healthy assignment still loads.
  EXPECT_TRUE(fs::is_regular_file(ledger_file(broken)));
  EXPECT_EQ(ReadFile(ledger_file(broken)), ledger_before);
  EXPECT_EQ(ReadFile(record_file(broken)), record_before);
  ASSERT_TRUE(restarted.Get(healthy, out, error)) << error.message;
  EXPECT_EQ(out.state, State::kQueued);
}

TEST_F(AssignmentLedgerTest, ReadOnlyDirectoryFailsTransitionAndLeavesRecordAndLedgerAlone) {
  if (geteuid() == 0) GTEST_SKIP() << "root ignores directory permissions";

  AssignmentStore store(root());
  const std::string id = Dispatch(store, "goal").assignment_id;
  Move(store, id, {State::kRunning});
  const std::string record_before = ReadFile(record_file(id));
  const std::string ledger_before = ReadFile(ledger_file(id));

  {
    // The directory is read-only: record.json.tmp cannot be created, so the replacement fails
    // after the event was appended. The appended line is cut away again.
    PermissionGuard guard(root() / id);
    fs::permissions(root() / id, fs::perms::owner_read | fs::perms::owner_exec,
                    fs::perm_options::replace);
    AssignmentRecord refused;
    shared::Error error;
    EXPECT_FALSE(store.Transition(id, State::kWaitingAnswer, refused, error));
    EXPECT_EQ(error.code, "STORAGE_ERROR");
    EXPECT_FALSE(error.message.empty());
  }

  EXPECT_EQ(ReadFile(record_file(id)), record_before);
  EXPECT_EQ(ReadFile(ledger_file(id)), ledger_before);
  AssignmentRecord in_memory;
  shared::Error error;
  ASSERT_TRUE(store.Get(id, in_memory, error)) << error.message;
  EXPECT_EQ(in_memory.state, State::kRunning);

  {
    // The ledger itself cannot be appended to: the transition fails at its first step.
    fs::permissions(ledger_file(id), fs::perms::owner_read, fs::perm_options::replace);
    AssignmentRecord refused;
    EXPECT_FALSE(store.Transition(id, State::kWaitingAnswer, refused, error));
    EXPECT_EQ(error.code, "STORAGE_ERROR");
    EXPECT_EQ(ReadFile(record_file(id)), record_before);
    EXPECT_EQ(ReadFile(ledger_file(id)), ledger_before);
    fs::permissions(ledger_file(id), fs::perms::owner_all, fs::perm_options::replace);
  }

  // Once the directory is writable again the same move is recorded as the next event.
  AssignmentRecord moved;
  ASSERT_TRUE(store.Transition(id, State::kWaitingAnswer, moved, error)) << error.message;
  EXPECT_EQ(LedgerLines(id).size(), 3u);
  ExpectOnDisk(record_file(id), moved);
}

TEST_F(AssignmentLedgerTest, FailedLedgerAppendReturnsStorageErrorAndLeavesRecordAlone) {
  AssignmentStore store(root());
  const std::string id = Dispatch(store, "goal").assignment_id;
  Move(store, id, {State::kRunning});
  const std::string record_before = ReadFile(record_file(id));
  const std::string ledger_before = ReadFile(ledger_file(id));

  // The ledger cannot be opened for appending: a directory sits where events.jsonl is.
  const fs::path parked = tmp_ / "parked-ledger";
  fs::rename(ledger_file(id), parked);
  fs::create_directory(ledger_file(id));

  AssignmentRecord refused;
  shared::Error error;
  EXPECT_FALSE(store.Transition(id, State::kWaitingAnswer, refused, error));
  EXPECT_EQ(error.code, "STORAGE_ERROR");
  EXPECT_EQ(ReadFile(record_file(id)), record_before);
  AssignmentRecord in_memory;
  ASSERT_TRUE(store.Get(id, in_memory, error)) << error.message;
  EXPECT_EQ(in_memory.state, State::kRunning);

  fs::remove(ledger_file(id));
  fs::rename(parked, ledger_file(id));
  EXPECT_EQ(ReadFile(ledger_file(id)), ledger_before);
  AssignmentRecord moved;
  ASSERT_TRUE(store.Transition(id, State::kWaitingAnswer, moved, error)) << error.message;
}

TEST_F(AssignmentLedgerTest, AssignmentWithoutLedgerIsLoadedAndGetsASnapshotOnTransition) {
  std::string id;
  {
    AssignmentStore store(root());
    id = Dispatch(store, "legacy").assignment_id;
    Move(store, id, {State::kRunning});
  }
  // Simulates an assignment dispatched before events.jsonl existed.
  fs::remove(ledger_file(id));

  AssignmentStore restarted(root());
  EXPECT_TRUE(restarted.load_warnings().empty());
  shared::Error error;
  std::vector<AssignmentEvent> events;
  ASSERT_TRUE(restarted.Events(id, events, error)) << error.message;
  EXPECT_TRUE(events.empty());

  AssignmentRecord completed;
  ASSERT_TRUE(restarted.Transition(id, State::kCompleted, completed, error)) << error.message;
  ASSERT_TRUE(restarted.Events(id, events, error)) << error.message;
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].seq, 1);
  EXPECT_EQ(events[0].type, AssignmentEventType::kDispatched);
  EXPECT_EQ(events[0].to_state, State::kRunning);
  EXPECT_EQ(events[1].seq, 2);
  EXPECT_EQ(events[1].from_state, std::optional<State>(State::kRunning));
  EXPECT_EQ(events[1].to_state, State::kCompleted);

  // The ledger now holds the whole history from its snapshot on, so the record can be rebuilt.
  fs::remove(record_file(id));
  AssignmentStore rebuilt(root());
  AssignmentRecord out;
  ASSERT_TRUE(rebuilt.Get(id, out, error)) << error.message;
  EXPECT_EQ(out.state, State::kCompleted);
  EXPECT_TRUE(SameRecord(out, completed));
}

TEST_F(AssignmentLedgerTest, LedgerAheadOfRecordWinsAfterRestart) {
  std::string id;
  {
    AssignmentStore store(root());
    id = Dispatch(store, "goal").assignment_id;
    Move(store, id, {State::kRunning});
  }
  // A crash between the ledger append and the record replacement: the ledger has seq 3, record.json
  // still says running.
  const std::vector<std::string> lines = LedgerLines(id);
  const nlohmann::json running = nlohmann::json::parse(lines[1]);
  nlohmann::json next = running;
  next["seq"] = 3;
  next["event_id"] = shared::NewUuid();
  next["from_state"] = "running";
  next["to_state"] = "waiting_answer";
  next["at_ms"] = running["at_ms"].get<std::int64_t>() + 1;
  std::string text;
  for (const std::string& line : lines) text += line + "\n";
  text += next.dump() + "\n";
  WriteFile(ledger_file(id), text);

  AssignmentStore restarted(root());
  EXPECT_FALSE(restarted.load_warnings().empty());
  shared::Error error;
  AssignmentRecord out;
  ASSERT_TRUE(restarted.Get(id, out, error)) << error.message;
  EXPECT_EQ(out.state, State::kWaitingAnswer);
  EXPECT_EQ(out.updated_at, next["at_ms"].get<std::int64_t>());
  ExpectOnDisk(record_file(id), out);
}

}  // namespace
}  // namespace mcode::agent_modules::bunny
