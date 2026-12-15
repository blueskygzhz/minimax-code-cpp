#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include <gtest/gtest.h>
#include <unistd.h>

#include "config/data_dir.h"
#include "local-runtime-v2/session_store.h"
#include "shared/jsonl.h"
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

  nlohmann::json legacy_line;
  {
    std::ifstream in(store_->PathsFor(metadata).ledger);
    ASSERT_TRUE(in);
    in >> legacy_line;
  }
  EXPECT_FALSE(legacy_line["content"][0].contains("thinkingSignature"));

  std::vector<agent_runtime::Message> loaded = store_->LoadLedger(metadata, error);
  ASSERT_EQ(loaded.size(), 3u);
  EXPECT_EQ(std::get<agent_runtime::UserMessage>(loaded[0]).text, "question");
  const auto& parsed_assistant = std::get<agent_runtime::AssistantMessage>(loaded[1]);
  ASSERT_EQ(parsed_assistant.content.size(), 3u);
  EXPECT_EQ(parsed_assistant.usage.input, 5);
  EXPECT_EQ(parsed_assistant.stop_reason, agent_runtime::StopReason::kToolUse);
  EXPECT_EQ(parsed_assistant.error_message.value_or(""), "partial");
  const auto& legacy_thinking =
      std::get<agent_runtime::ThinkingBlock>(parsed_assistant.content.front());
  EXPECT_EQ(legacy_thinking.thinking, "hmm");
  EXPECT_FALSE(legacy_thinking.thinking_signature);
  EXPECT_FALSE(legacy_thinking.redacted);
  EXPECT_TRUE(std::get<agent_runtime::ToolResultMessage>(loaded[2]).is_error);
}

TEST_F(SessionStoreTest, ThinkingSignaturesAndRedactedPayloadRoundTripInLedgerAndArchive) {
  protocol::SessionMetadata metadata = MakeSession("/tmp/ws");
  agent_runtime::AssistantMessage assistant;
  assistant.content.push_back(
      agent_runtime::ThinkingBlock{"reason", std::optional<std::string>{"signature"}, false});
  assistant.content.push_back(agent_runtime::ThinkingBlock{
      "[Reasoning redacted]", std::optional<std::string>{"opaque-payload"}, true});
  assistant.api = "anthropic-messages";
  assistant.model = "claude-test";

  std::string error;
  ASSERT_TRUE(store_->AppendLedger(metadata, {assistant}, error)) << error;
  const SessionPaths paths = store_->PathsFor(metadata);
  nlohmann::json ledger_line;
  {
    std::ifstream in(paths.ledger);
    ASSERT_TRUE(in);
    in >> ledger_line;
  }
  ASSERT_EQ(ledger_line["content"].size(), 2u);
  EXPECT_EQ(ledger_line["content"][0]["thinkingSignature"], "signature");
  EXPECT_EQ(ledger_line["content"][1]["redacted"], true);
  EXPECT_EQ(ledger_line["content"][1]["thinkingSignature"], "opaque-payload");

  std::vector<agent_runtime::Message> loaded = store_->LoadLedger(metadata, error);
  ASSERT_EQ(loaded.size(), 1u) << error;
  const auto& parsed = std::get<agent_runtime::AssistantMessage>(loaded.front());
  ASSERT_EQ(parsed.content.size(), 2u);
  const auto& thinking = std::get<agent_runtime::ThinkingBlock>(parsed.content[0]);
  ASSERT_TRUE(thinking.thinking_signature);
  EXPECT_EQ(*thinking.thinking_signature, "signature");
  EXPECT_FALSE(thinking.redacted);
  const auto& redacted = std::get<agent_runtime::ThinkingBlock>(parsed.content[1]);
  ASSERT_TRUE(redacted.redacted);
  ASSERT_TRUE(redacted.thinking_signature);
  EXPECT_EQ(*redacted.thinking_signature, "opaque-payload");

  CompactionReplacement replacement;
  replacement.replacement_id = "thinking-redacted";
  replacement.pre_image = {assistant};
  ASSERT_TRUE(store_->ReplaceLedger(
      metadata, {agent_runtime::UserMessage{"after archive", 1001}}, {replacement}, error))
      << error;
  const fs::path archive_path = paths.dir / "compactions" / "thinking-redacted.json";
  nlohmann::json archive;
  {
    std::ifstream in(archive_path);
    ASSERT_TRUE(in);
    in >> archive;
  }
  ASSERT_EQ(archive["records"][0]["content"].size(), 2u);
  EXPECT_EQ(archive["records"][0]["content"][0]["thinkingSignature"], "signature");
  EXPECT_EQ(archive["records"][0]["content"][1]["thinkingSignature"], "opaque-payload");
  EXPECT_TRUE(store_->VerifyLineage(metadata, error)) << error;
}

TEST_F(SessionStoreTest, MalformedCanonicalLedgerLineFailsLoadAndLineageChecks) {
  protocol::SessionMetadata metadata = MakeSession("/tmp/ws");
  std::string error;
  ASSERT_TRUE(store_->AppendLedger(metadata, {agent_runtime::UserMessage{"first", 1000}}, error))
      << error;
  const SessionPaths paths = store_->PathsFor(metadata);
  {
    std::ofstream out(paths.ledger, std::ios::app | std::ios::binary);
    ASSERT_TRUE(out);
    out << "not JSON\n";
  }

  EXPECT_TRUE(store_->LoadLedgerEntries(metadata, error).empty());
  EXPECT_NE(error.find("malformed JSON"), std::string::npos) << error;
  EXPECT_NE(error.find("line 2"), std::string::npos) << error;

  error.clear();
  EXPECT_TRUE(store_->LoadLedger(metadata, error).empty());
  EXPECT_NE(error.find("malformed JSON"), std::string::npos) << error;
  EXPECT_NE(error.find("line 2"), std::string::npos) << error;

  error.clear();
  EXPECT_FALSE(store_->VerifyLineage(metadata, error));
  EXPECT_NE(error.find("malformed JSON"), std::string::npos) << error;
  EXPECT_NE(error.find("line 2"), std::string::npos) << error;
}

TEST_F(SessionStoreTest, CompactedLineageRejectsMalformedActiveLedger) {
  protocol::SessionMetadata metadata = MakeSession("/tmp/ws");
  CompactionReplacement replacement;
  replacement.replacement_id = "compact-1";
  replacement.pre_image = {agent_runtime::UserMessage{"before compaction", 1000}};
  std::string error;
  ASSERT_TRUE(store_->ReplaceLedger(metadata, {agent_runtime::UserMessage{"after compaction", 1001}},
                                   {replacement}, error))
      << error;
  ASSERT_EQ(store_->ActiveGeneration(metadata), 1);

  const SessionPaths paths = store_->PathsFor(metadata);
  {
    std::ofstream out(paths.ledger, std::ios::app | std::ios::binary);
    ASSERT_TRUE(out);
    out << "not JSON\n";
  }

  error.clear();
  EXPECT_FALSE(store_->VerifyLineage(metadata, error));
  EXPECT_NE(error.find("malformed JSON"), std::string::npos) << error;
  EXPECT_NE(error.find("line 2"), std::string::npos) << error;
}

TEST_F(SessionStoreTest, MalformedGenerationMarkerFailsInsteadOfBecomingGenerationZero) {
  protocol::SessionMetadata metadata = MakeSession("/tmp/ws");
  CompactionReplacement replacement;
  replacement.replacement_id = "compact-marker";
  replacement.pre_image = {agent_runtime::UserMessage{"before compaction", 1000}};
  std::string error;
  ASSERT_TRUE(store_->ReplaceLedger(metadata, {agent_runtime::UserMessage{"after compaction", 1001}},
                                   {replacement}, error))
      << error;

  const fs::path marker = store_->PathsFor(metadata).dir / "compactions" / "generation.json";
  {
    std::ofstream out(marker, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out);
    out << "not JSON\n";
  }
  error.clear();
  EXPECT_FALSE(store_->VerifyLineage(metadata, error));
  EXPECT_NE(error.find("malformed JSON"), std::string::npos) << error;
  EXPECT_THROW(store_->ActiveGeneration(metadata), std::runtime_error);

  error.clear();
  EXPECT_FALSE(store_->ReplaceLedger(metadata, {agent_runtime::UserMessage{"replacement", 1002}},
                                     {replacement}, error));
  EXPECT_NE(error.find("malformed JSON"), std::string::npos) << error;
}

TEST_F(SessionStoreTest, InvalidGenerationMarkerFailsInsteadOfBecomingGenerationZero) {
  protocol::SessionMetadata metadata = MakeSession("/tmp/ws");
  CompactionReplacement replacement;
  replacement.replacement_id = "compact-marker";
  replacement.pre_image = {agent_runtime::UserMessage{"before compaction", 1000}};
  std::string error;
  ASSERT_TRUE(store_->ReplaceLedger(metadata, {agent_runtime::UserMessage{"after compaction", 1001}},
                                   {replacement}, error))
      << error;

  const fs::path marker = store_->PathsFor(metadata).dir / "compactions" / "generation.json";
  nlohmann::json value;
  {
    std::ifstream in(marker);
    ASSERT_TRUE(in);
    in >> value;
  }
  value["parentSnapshot"]["generation"] = 8;
  {
    std::ofstream out(marker, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out);
    out << value.dump() << '\n';
  }

  error.clear();
  EXPECT_FALSE(store_->VerifyLineage(metadata, error));
  EXPECT_NE(error.find("invalid generation marker"), std::string::npos) << error;
  EXPECT_THROW(store_->ActiveGeneration(metadata), std::runtime_error);
}

TEST_F(SessionStoreTest, MalformedArchiveJsonLineFailsLineageVerification) {
  protocol::SessionMetadata metadata = MakeSession("/tmp/ws");
  CompactionReplacement replacement;
  replacement.replacement_id = "compact-archive";
  replacement.pre_image = {agent_runtime::UserMessage{"before compaction", 1000}};
  std::string error;
  ASSERT_TRUE(store_->ReplaceLedger(metadata, {agent_runtime::UserMessage{"after compaction", 1001}},
                                   {replacement}, error))
      << error;

  const fs::path archive = store_->PathsFor(metadata).dir / "compactions" / "compact-archive.json";
  {
    std::ofstream out(archive, std::ios::app | std::ios::binary);
    ASSERT_TRUE(out);
    out << "not JSON\n";
  }
  error.clear();
  EXPECT_FALSE(store_->VerifyLineage(metadata, error));
  EXPECT_NE(error.find("malformed JSON"), std::string::npos) << error;
}

TEST_F(SessionStoreTest, InvalidArchiveRecordFailsInsteadOfBeingSkipped) {
  protocol::SessionMetadata metadata = MakeSession("/tmp/ws");
  CompactionReplacement replacement;
  replacement.replacement_id = "compact-archive";
  replacement.pre_image = {agent_runtime::UserMessage{"before compaction", 1000}};
  std::string error;
  ASSERT_TRUE(store_->ReplaceLedger(metadata, {agent_runtime::UserMessage{"after compaction", 1001}},
                                   {replacement}, error))
      << error;

  const fs::path archive_path =
      store_->PathsFor(metadata).dir / "compactions" / "compact-archive.json";
  nlohmann::json archive;
  {
    std::ifstream in(archive_path);
    ASSERT_TRUE(in);
    in >> archive;
  }
  archive["records"].push_back(nlohmann::json{{"role", "not-a-message"}});
  {
    std::ofstream out(archive_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out);
    out << archive.dump() << '\n';
  }

  error.clear();
  EXPECT_FALSE(store_->VerifyLineage(metadata, error));
  EXPECT_NE(error.find("invalid canonical archive record"), std::string::npos) << error;
}

TEST_F(SessionStoreTest, InvalidCanonicalLedgerRecordFailsInsteadOfBeingSkipped) {
  protocol::SessionMetadata metadata = MakeSession("/tmp/ws");
  const SessionPaths paths = store_->PathsFor(metadata);
  {
    std::ofstream out(paths.ledger, std::ios::binary);
    ASSERT_TRUE(out);
    out << R"({"role":"not-a-message"})" << '\n';
  }

  std::string error;
  EXPECT_TRUE(store_->LoadLedger(metadata, error).empty());
  EXPECT_NE(error.find("invalid canonical ledger record"), std::string::npos) << error;
  EXPECT_NE(error.find("line 1"), std::string::npos) << error;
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
  {
    std::ofstream out(session_paths.display, std::ios::app | std::ios::binary);
    ASSERT_TRUE(out);
    out << "damaged auxiliary line\n";
  }
  std::string read_error;
  EXPECT_EQ(shared::ReadJsonLines(session_paths.display, read_error).size(), 2u);
  EXPECT_NE(read_error.find("skipped malformed JSON"), std::string::npos);
  std::error_code ec;
  fs::remove_all(paths.sessions, ec);
}

}  // namespace
}  // namespace mcode::app
