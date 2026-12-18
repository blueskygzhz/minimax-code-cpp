#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <unistd.h>

#include "acp/server.h"
#include "agent-modules/bunny/assignment_store.h"
#include "config/config.h"
#include "config/data_dir.h"
#include "local-runtime-v2/session_store.h"
#include "protocol/local.h"
#include "shared/uuid.h"

namespace mcode::acp {
namespace fs = std::filesystem;
namespace {

using agent_modules::bunny::AssignmentRecord;
using agent_modules::bunny::AssignmentStore;

nlohmann::json ReadJsonFile(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  return nlohmann::json::parse(in);
}

// Assignments are dispatched through a real Server backed by a real file SessionStore, the same
// Session creation path the host wires into AssignmentStore.
class AssignmentSessionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-assignment-session-" + std::to_string(getpid()) + "-" + shared::NewUuid());
    fs::create_directories(tmp_ / "workspace");
    config_ = config::DefaultConfig();
    config_.providers["minimax"].api_key.clear();
    config_.providers["minimax"].api_key_env = "MCODE_ASSIGNMENT_SESSION_MISSING_KEY";
    store_ = std::make_unique<app::SessionStore>(config::ResolveRuntimePaths(tmp_ / "data"));
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(tmp_, ec);
  }

  fs::path assignments_root() const { return tmp_ / "bunny" / "assignments"; }

  fs::path record_file(const std::string& assignment_id) const {
    return assignments_root() / assignment_id / "record.json";
  }

  // A conversation Session on disk, playing the coordinator that dispatches assignments.
  std::string CreateParentSession() {
    protocol::SessionMetadata metadata;
    metadata.session_id = shared::NewUuid();
    metadata.workspace_dir = (tmp_ / "workspace").string();
    metadata.kind = protocol::SessionKind::kConversation;
    metadata.status = protocol::SessionStatusView::kStarted;
    std::string error;
    EXPECT_TRUE(store_->Create(metadata, error)) << error;
    return metadata.session_id;
  }

  fs::path tmp_;
  config::Config config_;
  std::unique_ptr<app::SessionStore> store_;
};

TEST_F(AssignmentSessionTest, DispatchedSessionIsARealTaskSessionUnderTheAssigner) {
  const std::string parent = CreateParentSession();
  Server server(config_, *store_, ServerOptions{});
  AssignmentStore assignments(assignments_root(), server.AssignmentSessionFactory());

  AssignmentRecord record;
  shared::Error error;
  ASSERT_TRUE(assignments.Dispatch(parent, "write the parser", {"tests pass"}, "", record, error))
      << error.message;
  EXPECT_FALSE(record.session_id.empty());
  EXPECT_NE(record.session_id, parent);

  protocol::SessionMetadata session;
  std::string load_error;
  ASSERT_TRUE(store_->Load(record.session_id, session, load_error)) << load_error;
  EXPECT_EQ(session.session_id, record.session_id);
  EXPECT_EQ(session.parent_session_id, parent);
  EXPECT_EQ(session.kind, protocol::SessionKind::kTask);
  EXPECT_EQ(session.title, "write the parser");
}

TEST_F(AssignmentSessionTest, TwoDispatchesGetTwoDistinctReadableSessions) {
  const std::string parent = CreateParentSession();
  Server server(config_, *store_, ServerOptions{});
  AssignmentStore assignments(assignments_root(), server.AssignmentSessionFactory());

  AssignmentRecord first;
  AssignmentRecord second;
  shared::Error error;
  ASSERT_TRUE(assignments.Dispatch(parent, "first", {}, "", first, error)) << error.message;
  ASSERT_TRUE(assignments.Dispatch(parent, "second", {}, "", second, error)) << error.message;
  EXPECT_NE(first.session_id, second.session_id);

  for (const AssignmentRecord* record : {&first, &second}) {
    protocol::SessionMetadata session;
    std::string load_error;
    ASSERT_TRUE(store_->Load(record->session_id, session, load_error)) << load_error;
    EXPECT_EQ(session.parent_session_id, parent);
    EXPECT_EQ(session.kind, protocol::SessionKind::kTask);
  }
}

TEST_F(AssignmentSessionTest, ReportBackFalseIsKeptOnDiskAndAfterRestart) {
  const std::string parent = CreateParentSession();
  Server server(config_, *store_, ServerOptions{});
  AssignmentStore assignments(assignments_root(), server.AssignmentSessionFactory());

  AssignmentRecord quiet;
  AssignmentRecord loud;
  shared::Error error;
  ASSERT_TRUE(assignments.Dispatch(parent, "quiet", {}, "", quiet, error, /*report_back=*/false))
      << error.message;
  ASSERT_TRUE(assignments.Dispatch(parent, "loud", {}, "", loud, error)) << error.message;
  EXPECT_FALSE(quiet.report_back);
  EXPECT_TRUE(loud.report_back);

  AssignmentRecord got;
  ASSERT_TRUE(assignments.Get(quiet.assignment_id, got, error)) << error.message;
  EXPECT_FALSE(got.report_back);
  EXPECT_FALSE(ReadJsonFile(record_file(quiet.assignment_id)).at("report_back").get<bool>());
  EXPECT_TRUE(ReadJsonFile(record_file(loud.assignment_id)).at("report_back").get<bool>());

  // A restarted store reads the same values back; it needs no Session factory to do so.
  AssignmentStore restarted(assignments_root());
  EXPECT_TRUE(restarted.load_warnings().empty());
  AssignmentRecord after;
  ASSERT_TRUE(restarted.Get(quiet.assignment_id, after, error)) << error.message;
  EXPECT_FALSE(after.report_back);
  EXPECT_EQ(after.session_id, quiet.session_id);
  ASSERT_TRUE(restarted.Get(loud.assignment_id, after, error)) << error.message;
  EXPECT_TRUE(after.report_back);
}

TEST_F(AssignmentSessionTest, RefusedSpawnWritesNothingAndReportsTaskSpawnFailed) {
  std::string seen_parent;
  std::string seen_title;
  AssignmentStore assignments(
      assignments_root(),
      [&](const std::string& parent, const std::string& title, std::string& error) {
        seen_parent = parent;
        seen_title = title;
        error = "session store is full";
        return std::string();
      });

  AssignmentRecord out;
  shared::Error error;
  EXPECT_FALSE(assignments.Dispatch("coord", "refused goal", {}, "", out, error));
  EXPECT_EQ(error.code, "TASK_SPAWN_FAILED");
  EXPECT_NE(error.message.find("session store is full"), std::string::npos) << error.message;
  EXPECT_EQ(seen_parent, "coord");
  EXPECT_EQ(seen_title, "refused goal");

  std::vector<AssignmentRecord> listed;
  ASSERT_TRUE(assignments.ListByAssigner("coord", listed, error)) << error.message;
  EXPECT_TRUE(listed.empty());
  // Nothing under the root: no assignment directory and so no work directory.
  EXPECT_TRUE(fs::is_empty(assignments_root()));
}

TEST_F(AssignmentSessionTest, SpawnFailureWithoutMessageStillReportsTaskSpawnFailed) {
  AssignmentStore assignments(assignments_root(),
                              [](const std::string&, const std::string&, std::string&) {
                                return std::string();
                              });
  AssignmentRecord out;
  shared::Error error;
  EXPECT_FALSE(assignments.Dispatch("coord", "goal", {}, "", out, error));
  EXPECT_EQ(error.code, "TASK_SPAWN_FAILED");
  EXPECT_FALSE(error.message.empty());
  EXPECT_TRUE(fs::is_empty(assignments_root()));
}

TEST_F(AssignmentSessionTest, UnknownParentFailsTheRealFactoryWithoutThrowing) {
  Server server(config_, *store_, ServerOptions{});
  AssignmentStore assignments(assignments_root(), server.AssignmentSessionFactory());

  AssignmentRecord out;
  shared::Error error;
  EXPECT_FALSE(assignments.Dispatch(shared::NewUuid(), "orphan goal", {}, "", out, error));
  EXPECT_EQ(error.code, "TASK_SPAWN_FAILED");
  EXPECT_TRUE(fs::is_empty(assignments_root()));
}

TEST_F(AssignmentSessionTest, WithoutACallbackTheSessionIdIsAUuidAndNoSessionIsCreated) {
  AssignmentStore assignments(assignments_root());
  AssignmentRecord first;
  AssignmentRecord second;
  shared::Error error;
  ASSERT_TRUE(assignments.Dispatch("coord", "first", {}, "", first, error)) << error.message;
  ASSERT_TRUE(assignments.Dispatch("coord", "second", {}, "", second, error)) << error.message;

  EXPECT_NE(first.session_id, second.session_id);
  EXPECT_EQ(first.session_id.size(), 36u);
  EXPECT_TRUE(first.report_back);
  protocol::SessionMetadata session;
  std::string load_error;
  EXPECT_FALSE(store_->Load(first.session_id, session, load_error));
}

}  // namespace
}  // namespace mcode::acp
