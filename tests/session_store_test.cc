#include <filesystem>
#include <fstream>
#include <string>

#include <gtest/gtest.h>
#include <unistd.h>

#include "config/data_dir.h"
#include "local-runtime-v2/session_store.h"
#include "shared/uuid.h"

namespace mcode::app {
namespace fs = std::filesystem;
namespace {

class SessionStoreTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-store-" + std::to_string(getpid()));
    fs::create_directories(root_);
    paths_ = config::ResolveRuntimePaths(root_);
    store_ = std::make_unique<SessionStore>(paths_);
  }
  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  protocol::SessionMetadata MakeSession(const std::string& workspace) {
    protocol::SessionMetadata metadata;
    metadata.session_id = shared::NewUuid();
    metadata.workspace_dir = workspace;
    metadata.created_at_ms = agent_runtime::NowMillis();
    metadata.updated_at_ms = metadata.created_at_ms;
    std::string error;
    EXPECT_TRUE(store_->Create(metadata, error)) << error;
    return metadata;
  }

  fs::path root_;
  config::RuntimePaths paths_;
  std::unique_ptr<SessionStore> store_;
};

TEST_F(SessionStoreTest, CreatesTheV2ArtifactLayout) {
  protocol::SessionMetadata metadata = MakeSession("/tmp/ws");
  const SessionPaths paths = store_->PathsFor(metadata);
  EXPECT_TRUE(fs::exists(paths.manifest));
  EXPECT_TRUE(fs::exists(paths.snapshot));
  EXPECT_TRUE(fs::is_directory(paths.reports));
  EXPECT_EQ(paths.dir.filename().string(), metadata.session_id);

  const nlohmann::json manifest = [&] {
    std::ifstream in(paths.manifest);
    return nlohmann::json::parse(in);
  }();
  EXPECT_EQ(manifest["schemaVersion"], 1);
  EXPECT_EQ(manifest["sessionId"], metadata.session_id);
  EXPECT_EQ(manifest["layout"], "v2-final-dated-session");
}

TEST_F(SessionStoreTest, LoadsById) {
  protocol::SessionMetadata metadata = MakeSession("/tmp/ws");
  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(metadata.session_id, loaded, error)) << error;
  EXPECT_EQ(loaded.session_id, metadata.session_id);
  EXPECT_EQ(loaded.workspace_dir, "/tmp/ws");
  EXPECT_FALSE(store_->Load("missing", loaded, error));
}

TEST_F(SessionStoreTest, AppendsAndLoadsTheLedger) {
  protocol::SessionMetadata metadata = MakeSession("/tmp/ws");
  agent_runtime::AssistantMessage assistant;
  assistant.content.push_back(agent_runtime::ThinkingBlock{"hmm"});
  assistant.content.push_back(agent_runtime::TextBlock{"answer"});
  assistant.content.push_back(agent_runtime::ToolCallBlock{"c1", "read", {{"path", "a"}}});
  assistant.api = "openai-completions";
  assistant.model = "MiniMax-M3.1-Flash";
  assistant.usage.input = 5;
  assistant.usage.output = 6;
  assistant.stop_reason = agent_runtime::StopReason::kToolUse;
  assistant.error_message = "partial";

  std::vector<agent_runtime::Message> messages = {
      agent_runtime::UserMessage{"question", 1000},
      assistant,
      agent_runtime::ToolResultMessage{"c1", "read", "contents", true, 1002},
  };
  std::string error;
  ASSERT_TRUE(store_->AppendLedger(metadata, messages, error)) << error;

  std::vector<agent_runtime::Message> loaded = store_->LoadLedger(metadata, error);
  ASSERT_EQ(loaded.size(), 3u);
  EXPECT_EQ(std::get<agent_runtime::UserMessage>(loaded[0]).text, "question");
  const auto& parsed_assistant = std::get<agent_runtime::AssistantMessage>(loaded[1]);
  ASSERT_EQ(parsed_assistant.content.size(), 3u);
  EXPECT_EQ(parsed_assistant.usage.input, 5);
  EXPECT_EQ(parsed_assistant.stop_reason, agent_runtime::StopReason::kToolUse);
  EXPECT_EQ(parsed_assistant.error_message.value_or(""), "partial");
  EXPECT_TRUE(std::get<agent_runtime::ToolResultMessage>(loaded[2]).is_error);
}

TEST_F(SessionStoreTest, FindsTheLatestSessionInAWorkspace) {
  protocol::SessionMetadata first = MakeSession("/tmp/ws");
  first.updated_at_ms = 1000;
  std::string error;
  ASSERT_TRUE(store_->SaveMetadata(first, error)) << error;

  protocol::SessionMetadata second = MakeSession("/tmp/ws");
  second.updated_at_ms = 5000;
  ASSERT_TRUE(store_->SaveMetadata(second, error)) << error;

  protocol::SessionMetadata other = MakeSession("/tmp/other");
  other.updated_at_ms = 9000;
  ASSERT_TRUE(store_->SaveMetadata(other, error)) << error;

  std::optional<protocol::SessionMetadata> latest = store_->FindLatest("/tmp/ws", error);
  ASSERT_TRUE(latest.has_value());
  EXPECT_EQ(latest->session_id, second.session_id);
}

TEST(SessionStoreDisplayTest, DisplayTranscriptAppends) {
  config::RuntimePaths paths = config::ResolveRuntimePaths(fs::temp_directory_path() /
                                                           ("mcode-store-display-" +
                                                            std::to_string(getpid())));
  SessionStore store(paths);
  protocol::SessionMetadata metadata;
  metadata.session_id = shared::NewUuid();
  metadata.created_at_ms = agent_runtime::NowMillis();
  metadata.updated_at_ms = metadata.created_at_ms;
  std::string error;
  ASSERT_TRUE(store.Create(metadata, error)) << error;
  ASSERT_TRUE(store.AppendDisplay(metadata, "user", "hi", error)) << error;
  ASSERT_TRUE(store.AppendDisplay(metadata, "assistant", "hello", error)) << error;
  const SessionPaths session_paths = store.PathsFor(metadata);
  std::ifstream in(session_paths.display);
  std::string first;
  std::getline(in, first);
  EXPECT_FALSE(first.empty());
  std::error_code ec;
  fs::remove_all(paths.sessions, ec);
}

}  // namespace
}  // namespace mcode::app
