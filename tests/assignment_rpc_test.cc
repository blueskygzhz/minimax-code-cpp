#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <unistd.h>

#include "acp/json_rpc.h"
#include "acp/server.h"
#include "config/config.h"
#include "config/data_dir.h"
#include "local-runtime-v2/session_store.h"
#include "protocol/local.h"
#include "shared/uuid.h"

namespace mcode::acp {
namespace fs = std::filesystem;
namespace {

nlohmann::json ReadJsonFile(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  return nlohmann::json::parse(in);
}

std::string Request(int id, const std::string& method, const nlohmann::json& params) {
  return nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}}
      .dump();
}

// Makes every directory under `root` read-only, so no Session can be created beneath it. The modes
// come back on destruction, so the tree can be removed afterwards.
class ReadOnlyTree {
 public:
  explicit ReadOnlyTree(fs::path root) {
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(root)) {
      if (entry.is_directory()) dirs_.push_back(entry.path());
    }
    dirs_.push_back(std::move(root));
    for (const fs::path& dir : dirs_) {
      fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec,
                      fs::perm_options::replace);
    }
  }

  ~ReadOnlyTree() {
    for (const fs::path& dir : dirs_) {
      std::error_code ec;
      fs::permissions(dir, fs::perms::owner_all, ec);
    }
  }

 private:
  std::vector<fs::path> dirs_;
};

// Assignments are dispatched over the ACP wire through a real Server backed by a real file
// SessionStore. Every Serve call builds a new Server, so later calls also read the records the
// earlier ones wrote.
class AssignmentRpcTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-assignment-rpc-" + std::to_string(getpid()) + "-" + shared::NewUuid());
    fs::create_directories(tmp_ / "workspace");
    config_ = config::DefaultConfig();
    config_.providers["minimax"].api_key.clear();
    config_.providers["minimax"].api_key_env = "MCODE_ASSIGNMENT_RPC_MISSING_KEY";
    store_ = std::make_unique<app::SessionStore>(config::ResolveRuntimePaths(tmp_ / "data"));
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(tmp_, ec);
  }

  // The data directory is <dataDir>, so the assignments live in <dataDir>/bunny/assignments.
  fs::path assignments_root() const { return tmp_ / "data" / "bunny" / "assignments"; }

  fs::path record_file(const std::string& assignment_id) const {
    return assignments_root() / assignment_id / "record.json";
  }

  // True when no assignment directory exists, or the assignments directory holds nothing.
  bool NothingWrittenUnderAssignments() const {
    std::error_code ec;
    return !fs::exists(assignments_root(), ec) || fs::is_empty(assignments_root(), ec);
  }

  std::vector<nlohmann::json> Serve(const std::vector<std::string>& requests) {
    std::stringstream input;
    for (const std::string& request : requests) input << request << "\n";
    std::stringstream output;
    ServerOptions options;
    Server server(config_, *store_, options);
    server.Serve(input, output, nullptr);

    std::vector<nlohmann::json> messages;
    std::string line;
    while (std::getline(output, line)) {
      if (line.empty()) continue;
      nlohmann::json value = nlohmann::json::parse(line, nullptr, false);
      if (!value.is_discarded()) messages.push_back(std::move(value));
    }
    return messages;
  }

  static nlohmann::json Response(const std::vector<nlohmann::json>& messages, int id) {
    for (const nlohmann::json& message : messages) {
      if (message.contains("id") && message["id"].is_number_integer() &&
          message["id"].get<int>() == id) {
        return message;
      }
    }
    return nlohmann::json();
  }

  // A conversation Session created over session/new, playing the coordinator.
  std::string NewSession() {
    const std::vector<nlohmann::json> messages =
        Serve({Request(1, "session/new", {{"cwd", (tmp_ / "workspace").string()}})});
    const nlohmann::json response = Response(messages, 1);
    if (!response.contains("result")) return "";
    return response["result"].value("sessionId", std::string());
  }

  fs::path tmp_;
  config::Config config_;
  std::unique_ptr<app::SessionStore> store_;
};

TEST_F(AssignmentRpcTest, DispatchReturnsATaskSessionTheStoreLoadsUnderTheAssigner) {
  const std::string parent = NewSession();
  ASSERT_FALSE(parent.empty());

  const std::vector<nlohmann::json> messages = Serve({Request(
      2, "mcode/assignment/dispatch",
      {{"sessionId", parent},
       {"goal", "write the parser"},
       {"doneWhen", nlohmann::json::array({"tests pass"})},
       {"spaceId", "space-1"}})});
  const nlohmann::json response = Response(messages, 2);
  ASSERT_TRUE(response.contains("result")) << response.dump();
  const nlohmann::json& result = response["result"];
  const std::string assignment_id = result["assignmentId"].get<std::string>();
  const std::string session_id = result["sessionId"].get<std::string>();
  EXPECT_FALSE(assignment_id.empty());
  EXPECT_NE(session_id, parent);
  // Under the default assignmentConcurrency (20) a free slot starts the task at once.
  EXPECT_EQ(result["state"], "running");

  protocol::SessionMetadata session;
  std::string load_error;
  ASSERT_TRUE(store_->Load(session_id, session, load_error)) << load_error;
  EXPECT_EQ(session.session_id, session_id);
  EXPECT_EQ(session.parent_session_id, parent);
  EXPECT_EQ(session.kind, protocol::SessionKind::kTask);
  EXPECT_EQ(session.title, "write the parser");

  // The record on disk carries the same ids and the dispatched fields.
  const nlohmann::json record = ReadJsonFile(record_file(assignment_id));
  EXPECT_EQ(record.at("session_id"), session_id);
  EXPECT_EQ(record.at("assigner_session_id"), parent);
  EXPECT_EQ(record.at("goal"), "write the parser");
  EXPECT_EQ(record.at("done_when"), nlohmann::json::array({"tests pass"}));
  EXPECT_EQ(record.at("space_id"), "space-1");
  // The run started at dispatch and ended before Serve returned: this fixture has no API key, so
  // the task's Turn fails. (The RPC response above is the state it had when dispatched.)
  EXPECT_EQ(record.at("state"), "failed");
  EXPECT_TRUE(record.at("report_back").get<bool>());
}

TEST_F(AssignmentRpcTest, TwoDispatchesGetDistinctAssignmentsAndSessions) {
  const std::string parent = NewSession();
  ASSERT_FALSE(parent.empty());

  const std::vector<nlohmann::json> messages = Serve({
      Request(2, "mcode/assignment/dispatch", {{"sessionId", parent}, {"goal", "first"}}),
      Request(3, "mcode/assignment/dispatch", {{"sessionId", parent}, {"goal", "second"}}),
  });
  const nlohmann::json first = Response(messages, 2);
  const nlohmann::json second = Response(messages, 3);
  ASSERT_TRUE(first.contains("result")) << first.dump();
  ASSERT_TRUE(second.contains("result")) << second.dump();
  EXPECT_NE(first["result"]["assignmentId"], second["result"]["assignmentId"]);
  EXPECT_NE(first["result"]["sessionId"], second["result"]["sessionId"]);

  for (const nlohmann::json* result : {&first["result"], &second["result"]}) {
    protocol::SessionMetadata session;
    std::string load_error;
    ASSERT_TRUE(store_->Load(result->at("sessionId").get<std::string>(), session, load_error))
        << load_error;
    EXPECT_EQ(session.parent_session_id, parent);
    EXPECT_EQ(session.kind, protocol::SessionKind::kTask);
  }
}

TEST_F(AssignmentRpcTest, ReportBackFalseIsKeptOnDiskAndInTheList) {
  const std::string parent = NewSession();
  ASSERT_FALSE(parent.empty());

  const std::vector<nlohmann::json> messages = Serve({
      Request(2, "mcode/assignment/dispatch",
              {{"sessionId", parent}, {"goal", "quiet"}, {"reportBack", false}}),
      Request(3, "mcode/assignment/dispatch", {{"sessionId", parent}, {"goal", "loud"}}),
  });
  const std::string quiet_id = Response(messages, 2)["result"]["assignmentId"].get<std::string>();
  const std::string loud_id = Response(messages, 3)["result"]["assignmentId"].get<std::string>();
  EXPECT_FALSE(ReadJsonFile(record_file(quiet_id)).at("report_back").get<bool>());
  EXPECT_TRUE(ReadJsonFile(record_file(loud_id)).at("report_back").get<bool>());

  // A new Server reads the records back from disk.
  const nlohmann::json listed =
      Response(Serve({Request(4, "mcode/assignment/list", {{"sessionId", parent}})}), 4);
  ASSERT_TRUE(listed.contains("result")) << listed.dump();
  const nlohmann::json& assignments = listed["result"]["assignments"];
  ASSERT_EQ(assignments.size(), 2u) << listed.dump();
  for (const nlohmann::json& item : assignments) {
    if (item["assignmentId"] == quiet_id) EXPECT_FALSE(item["reportBack"].get<bool>());
    if (item["assignmentId"] == loud_id) EXPECT_TRUE(item["reportBack"].get<bool>());
  }
}

TEST_F(AssignmentRpcTest, UnknownAssignerIsResourceNotFoundAndWritesNothing) {
  const std::string unknown = shared::NewUuid();
  const nlohmann::json response = Response(
      Serve({Request(2, "mcode/assignment/dispatch", {{"sessionId", unknown}, {"goal", "orphan"}})}),
      2);
  ASSERT_TRUE(response.contains("error")) << response.dump();
  EXPECT_EQ(response["error"]["code"], kResourceNotFound);
  EXPECT_NE(response["error"]["message"].get<std::string>().find(unknown), std::string::npos);
  EXPECT_TRUE(NothingWrittenUnderAssignments());
}

TEST_F(AssignmentRpcTest, MissingGoalIsInvalidParams) {
  const std::string parent = NewSession();
  ASSERT_FALSE(parent.empty());

  const nlohmann::json missing = Response(
      Serve({Request(2, "mcode/assignment/dispatch", {{"sessionId", parent}})}), 2);
  ASSERT_TRUE(missing.contains("error")) << missing.dump();
  EXPECT_EQ(missing["error"]["code"], kInvalidParams);
  EXPECT_TRUE(NothingWrittenUnderAssignments());
}

TEST_F(AssignmentRpcTest, OtherBadParamsAreInvalidParamsAndWriteNothing) {
  const std::string parent = NewSession();
  ASSERT_FALSE(parent.empty());

  const std::vector<nlohmann::json> bad = {
      {{"goal", "no session"}},
      {{"sessionId", parent}, {"goal", "   "}},
      {{"sessionId", parent}, {"goal", "doneWhen not array"}, {"doneWhen", "tests pass"}},
      {{"sessionId", parent}, {"goal", "blank criterion"}, {"doneWhen", nlohmann::json::array({""})}},
      {{"sessionId", parent}, {"goal", "bad flag"}, {"reportBack", "yes"}},
      {{"sessionId", parent}, {"goal", "bad space"}, {"spaceId", 7}},
      {{"sessionId", parent}, {"goal", "extra"}, {"priority", 1}},
  };
  for (std::size_t i = 0; i < bad.size(); ++i) {
    const int id = static_cast<int>(10 + i);
    const nlohmann::json response =
        Response(Serve({Request(id, "mcode/assignment/dispatch", bad[i])}), id);
    ASSERT_TRUE(response.contains("error")) << i << ": " << response.dump();
    EXPECT_EQ(response["error"]["code"], kInvalidParams) << i << ": " << response.dump();
  }
  EXPECT_TRUE(NothingWrittenUnderAssignments());
}

TEST_F(AssignmentRpcTest, SpawnFailureIsInternalWithTaskSpawnFailedAndWritesNothing) {
  if (geteuid() == 0) GTEST_SKIP() << "root ignores directory permissions";
  const std::string parent = NewSession();
  ASSERT_FALSE(parent.empty());

  nlohmann::json response;
  {
    // No Session can be written beneath the sessions root, so the child Session cannot be created.
    ReadOnlyTree frozen(store_->paths().sessions);
    response = Response(
        Serve({Request(2, "mcode/assignment/dispatch", {{"sessionId", parent}, {"goal", "refused"}})}),
        2);
  }
  ASSERT_TRUE(response.contains("error")) << response.dump();
  EXPECT_EQ(response["error"]["code"], kInternalError);
  EXPECT_EQ(response["error"]["message"].get<std::string>().find("TASK_SPAWN_FAILED"), 0u)
      << response.dump();
  EXPECT_TRUE(NothingWrittenUnderAssignments());
}

TEST_F(AssignmentRpcTest, ListReturnsOnlyTheAssignersDispatchesInCreationOrder) {
  const std::string coordinator = NewSession();
  const std::string other = NewSession();
  ASSERT_FALSE(coordinator.empty());
  ASSERT_FALSE(other.empty());

  const std::vector<nlohmann::json> dispatched = Serve({
      Request(2, "mcode/assignment/dispatch", {{"sessionId", coordinator}, {"goal", "a1"}}),
      Request(3, "mcode/assignment/dispatch", {{"sessionId", other}, {"goal", "b1"}}),
      Request(4, "mcode/assignment/dispatch", {{"sessionId", coordinator}, {"goal", "a2"}}),
  });
  const std::string a1 = Response(dispatched, 2)["result"]["assignmentId"].get<std::string>();
  const std::string a2 = Response(dispatched, 4)["result"]["assignmentId"].get<std::string>();

  const nlohmann::json listed = Response(
      Serve({Request(5, "mcode/assignment/list", {{"sessionId", coordinator}})}), 5);
  ASSERT_TRUE(listed.contains("result")) << listed.dump();
  const nlohmann::json& assignments = listed["result"]["assignments"];
  ASSERT_EQ(assignments.size(), 2u) << listed.dump();
  EXPECT_EQ(assignments[0]["assignmentId"], a1);
  EXPECT_EQ(assignments[1]["assignmentId"], a2);
  EXPECT_EQ(assignments[0]["goal"], "a1");
  // Each run ends before its Server does (no API key in this fixture), so the list reads "failed".
  EXPECT_EQ(assignments[0]["state"], "failed");
  EXPECT_EQ(assignments[0]["sessionId"], Response(dispatched, 2)["result"]["sessionId"]);

  const nlohmann::json missing_id =
      Response(Serve({Request(6, "mcode/assignment/list", nlohmann::json::object())}), 6);
  ASSERT_TRUE(missing_id.contains("error")) << missing_id.dump();
  EXPECT_EQ(missing_id["error"]["code"], kInvalidParams);
}

}  // namespace
}  // namespace mcode::acp
