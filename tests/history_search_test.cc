#include <algorithm>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "config/config.h"
#include "config/data_dir.h"
#include "local-runtime-v2/history_search.h"
#include "local-runtime-v2/session_store.h"
#include "local-runtime-v2/turn_service.h"

namespace mcode::app {
namespace fs = std::filesystem;
namespace {

using agent_runtime::AssistantMessage;
using agent_runtime::ModelConfig;
using agent_runtime::StopReason;
using agent_runtime::TextBlock;
using agent_runtime::ToolCallBlock;
using agent_runtime::ToolResultMessage;

// Lower-case ASCII only: the filler of the seeded messages is built from a..t, so a token made of
// other letters never occurs by accident.
constexpr char kTokenA[] = "zqxalpha";
constexpr char kTokenB[] = "zqxbravo";
constexpr std::size_t kLongChars = 280000;

// What one provider call received: the system prompt, the tool names and the messages.
struct Seen {
  std::string system_prompt;
  std::vector<std::string> tool_names;
  std::vector<agent_runtime::Message> messages;
};

// Serves one shared script to every provider the service creates and records each request.
class RecordingProvider : public agent_runtime::Provider {
 public:
  RecordingProvider(std::shared_ptr<std::deque<AssistantMessage>> script,
                    std::shared_ptr<std::vector<Seen>> seen)
      : script_(std::move(script)), seen_(std::move(seen)) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context& context,
                          const agent_runtime::StreamCallbacks& callbacks) override {
    Seen record;
    record.system_prompt = context.system_prompt;
    for (const agent_runtime::ToolSpec& tool : context.tools) {
      record.tool_names.push_back(tool.name);
    }
    record.messages = context.messages;
    seen_->push_back(std::move(record));
    if (script_->empty()) {
      AssistantMessage none;
      none.content.push_back(TextBlock{""});
      none.stop_reason = StopReason::kStop;
      return none;
    }
    AssistantMessage message = script_->front();
    script_->pop_front();
    if (!message.error_message && callbacks.on_text_delta) {
      const std::string text = agent_runtime::TextOf(message);
      if (!text.empty()) callbacks.on_text_delta(text);
    }
    return message;
  }

 private:
  std::shared_ptr<std::deque<AssistantMessage>> script_;
  std::shared_ptr<std::vector<Seen>> seen_;
};

AssistantMessage Text(const std::string& text) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  message.stop_reason = StopReason::kStop;
  return message;
}

AssistantMessage Call(const std::string& id, const nlohmann::json& arguments) {
  AssistantMessage message;
  message.content.push_back(ToolCallBlock{id, "history_search", arguments});
  message.stop_reason = StopReason::kToolUse;
  return message;
}

std::string ReadFile(const fs::path& path) {
  std::ifstream in(path);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The archive files of a Session: `compactions/<id>.json`, without the marker and the reports.
std::vector<fs::path> ArchiveFiles(const fs::path& archive_dir) {
  std::vector<fs::path> files;
  std::error_code ec;
  for (const fs::directory_entry& entry : fs::directory_iterator(archive_dir, ec)) {
    const std::string name = entry.path().filename().string();
    if (entry.path().extension() != ".json" || name == "generation.json" ||
        name.rfind("env-", 0) == 0) {
      continue;
    }
    files.push_back(entry.path());
  }
  std::sort(files.begin(), files.end());
  return files;
}

std::vector<ToolResultMessage> ToolResults(const std::vector<agent_runtime::Message>& messages) {
  std::vector<ToolResultMessage> results;
  for (const agent_runtime::Message& message : messages) {
    if (const auto* result = std::get_if<ToolResultMessage>(&message)) {
      if (result->tool_name == kHistorySearchToolName) results.push_back(*result);
    }
  }
  return results;
}

// A Session whose first message carries `token`, sized to make the context manager compact it.
protocol::SessionMetadata SeedCompactableSession(SessionStore& store, const fs::path& workspace,
                                                 const std::string& token) {
  protocol::SessionMetadata metadata;
  metadata.workspace_dir = workspace.string();
  metadata.model.provider_id = "minimax";
  metadata.model.model_id = "MiniMax-M3.1-Flash";
  std::string error;
  EXPECT_TRUE(store.Create(metadata, error)) << error;
  std::vector<agent_runtime::Message> history;
  for (int i = 0; i < 6; ++i) {
    std::string body(kLongChars, static_cast<char>('a' + (i % 20)));
    if (i == 0) body = token + " " + body;
    if (i % 2 == 0) {
      history.push_back(agent_runtime::UserMessage{body, 1});
    } else {
      AssistantMessage assistant;
      assistant.content.push_back(TextBlock{body});
      assistant.stop_reason = StopReason::kStop;
      history.push_back(assistant);
    }
  }
  EXPECT_TRUE(store.AppendLedger(metadata, history, error)) << error;
  return metadata;
}

class HistorySearchTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-history-search-" + std::to_string(getpid()));
    workspace_ = root_ / "workspace";
    fs::create_directories(workspace_);
    config::RuntimePaths paths = config::ResolveRuntimePaths(root_ / "data");
    store_ = std::make_unique<SessionStore>(paths);
    config_ = config::DefaultConfig();
    config_.providers["minimax"].api_key = "test-key";
  }
  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  TurnRequest Request(const std::string& prompt, const std::optional<std::string>& session = {}) {
    TurnRequest request;
    request.prompt = prompt;
    request.model = agent_runtime::ModelReference{"minimax", "MiniMax-M3.1-Flash", ""};
    request.workspace = workspace_;
    request.session_id = session;
    return request;
  }

  // Runs one Turn of `service` with the given scripted replies, recording every provider call.
  RunOutcome RunScripted(TurnService& service, const TurnRequest& request,
                         std::vector<AssistantMessage> replies,
                         std::shared_ptr<std::vector<Seen>> seen) {
    auto script = std::make_shared<std::deque<AssistantMessage>>(replies.begin(), replies.end());
    service.SetProviderFactory([script, seen](agent_runtime::Api) {
      return std::unique_ptr<agent_runtime::Provider>(new RecordingProvider(script, seen));
    });
    return service.Run(request, agent_core::TurnEvents{}, nullptr);
  }

  // Seeds a compactable Session and runs the Turn that compacts it: the summary call and the
  // answer. Returns the Session, now archived.
  protocol::SessionMetadata CompactedSession(const std::string& token) {
    protocol::SessionMetadata seeded = SeedCompactableSession(*store_, workspace_, token);
    TurnService service(config_, *store_);
    auto seen = std::make_shared<std::vector<Seen>>();
    RunOutcome outcome = RunScripted(service, Request("continue please", seeded.session_id),
                                     {Text("SUMMARY-BODY"), Text("final answer")}, seen);
    EXPECT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
    EXPECT_TRUE(store_->HasArchive(seeded));
    return seeded;
  }

  fs::path root_;
  fs::path workspace_;
  config::Config config_;
  std::unique_ptr<SessionStore> store_;
};

// --- Acceptance A: the compacted messages are archived -----------------------------------------

TEST_F(HistorySearchTest, ACompactionArchivesTheReplacedMessages) {
  protocol::SessionMetadata seeded = CompactedSession(kTokenA);
  const fs::path archive_dir = store_->PathsFor(seeded).dir / "compactions";

  std::vector<fs::path> archives = ArchiveFiles(archive_dir);
  ASSERT_EQ(archives.size(), 1u);
  const std::string archive_text = ReadFile(archives.front());
  EXPECT_NE(archive_text.find(kTokenA), std::string::npos)
      << "the archive must hold the replaced message text";
  EXPECT_NE(archive_text.find("\"compactionId\":\"" + archives.front().stem().string() + "\""),
            std::string::npos);

  // The ledger no longer carries the replaced text: only the archive does.
  EXPECT_EQ(ReadFile(store_->PathsFor(seeded).ledger).find(kTokenA), std::string::npos);

  std::vector<ArchivedCompaction> loaded;
  std::string error;
  ASSERT_TRUE(store_->LoadArchives(seeded, loaded, error)) << error;
  ASSERT_EQ(loaded.size(), 1u);
  EXPECT_EQ(loaded.front().compaction_id, archives.front().stem().string());
  EXPECT_EQ(loaded.front().generation, 0);
  // The six seeded messages plus the prompt of the Turn that compacted them.
  EXPECT_EQ(loaded.front().records.size(), 7u);
}

// --- Acceptance B: tool declared only with an archive -----------------------------------------

TEST_F(HistorySearchTest, BToolIsDeclaredOnlyForASessionWithAnArchive) {
  // A Session without an archive: no history_search in the tool list.
  {
    TurnService service(config_, *store_);
    auto seen = std::make_shared<std::vector<Seen>>();
    RunOutcome outcome =
        RunScripted(service, Request("hello"), {Text("fresh answer")}, seen);
    ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
    ASSERT_FALSE(seen->empty());
    EXPECT_EQ(std::count(seen->back().tool_names.begin(), seen->back().tool_names.end(),
                         kHistorySearchToolName),
              0);
  }

  // The Turn after a compaction: history_search is listed.
  protocol::SessionMetadata compacted = CompactedSession(kTokenA);
  TurnService service(config_, *store_);
  auto seen = std::make_shared<std::vector<Seen>>();
  RunOutcome outcome = RunScripted(service, Request("next question", compacted.session_id),
                                   {Text("second answer")}, seen);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_FALSE(seen->empty());
  EXPECT_EQ(std::count(seen->back().tool_names.begin(), seen->back().tool_names.end(),
                       kHistorySearchToolName),
            1);
}

// --- Acceptance C: a scripted call returns the excerpt, bounded ------------------------------

TEST_F(HistorySearchTest, CScriptedSearchReturnsABoundedExcerptWithItsCompactionId) {
  protocol::SessionMetadata compacted = CompactedSession(kTokenA);
  const std::string archive_id =
      ArchiveFiles(store_->PathsFor(compacted).dir / "compactions").front().stem().string();

  TurnService service(config_, *store_);
  auto seen = std::make_shared<std::vector<Seen>>();
  RunOutcome outcome = RunScripted(
      service, Request("what was the first message?", compacted.session_id),
      {Call("c1", {{"query", kTokenA}}), Text("done")}, seen);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;

  // The reply after the call carries the tool result.
  ASSERT_GE(seen->size(), 2u);
  const std::vector<ToolResultMessage> results = ToolResults(seen->back().messages);
  ASSERT_EQ(results.size(), 1u);
  EXPECT_FALSE(results.front().is_error) << results.front().text;
  const std::string& text = results.front().text;
  EXPECT_NE(text.find(kTokenA), std::string::npos) << "the excerpt must contain the word";
  EXPECT_NE(text.find("[compaction " + archive_id + " "), std::string::npos)
      << "the excerpt must name its compaction";
  // The replaced message is 280000 characters long: the excerpt is cut to the 2 KiB bound.
  EXPECT_LE(text.size(), kHistorySearchMaxSnippetBytes);
  EXPECT_LT(text.size(), kLongChars);
}

// --- Acceptance D: sessions are isolated ----------------------------------------------------

TEST_F(HistorySearchTest, DASearchNeverReturnsAnotherSessionsArchive) {
  protocol::SessionMetadata first = CompactedSession(kTokenA);
  protocol::SessionMetadata second = CompactedSession(kTokenB);

  TurnService service(config_, *store_);
  auto seen = std::make_shared<std::vector<Seen>>();
  RunOutcome outcome = RunScripted(
      service, Request("look it up", second.session_id),
      {Call("a", {{"query", kTokenA}}), Call("b", {{"query", kTokenB}}), Text("done")}, seen);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;

  const std::vector<ToolResultMessage> results = ToolResults(seen->back().messages);
  ASSERT_EQ(results.size(), 2u);
  // The other Session's word finds nothing: no excerpt, no compaction id.
  EXPECT_EQ(results[0].text.find("[compaction "), std::string::npos) << results[0].text;
  EXPECT_NE(results[0].text.find("No archived history matches"), std::string::npos);
  // The Session's own word does.
  EXPECT_NE(results[1].text.find(kTokenB), std::string::npos) << results[1].text;

  // Each Session's archive holds only its own text.
  EXPECT_NE(ReadFile(ArchiveFiles(store_->PathsFor(second).dir / "compactions").front())
                .find(kTokenB),
            std::string::npos);
  EXPECT_EQ(ReadFile(ArchiveFiles(store_->PathsFor(second).dir / "compactions").front())
                .find(kTokenA),
            std::string::npos);
  EXPECT_NE(ReadFile(ArchiveFiles(store_->PathsFor(first).dir / "compactions").front())
                .find(kTokenA),
            std::string::npos);
}

// --- Acceptance E: the prompt names the tool only with an archive --------------------------

TEST_F(HistorySearchTest, EThePromptNamesHistorySearchOnlyWithAnArchive) {
  {
    TurnService service(config_, *store_);
    auto seen = std::make_shared<std::vector<Seen>>();
    ASSERT_EQ(RunScripted(service, Request("hello"), {Text("fresh")}, seen).status,
              protocol::ExecStatus::kSucceeded);
    EXPECT_EQ(seen->back().system_prompt.find("history_search"), std::string::npos);
    EXPECT_EQ(seen->back().system_prompt.find("# Earlier history"), std::string::npos);
  }

  protocol::SessionMetadata compacted = CompactedSession(kTokenA);
  TurnService service(config_, *store_);
  auto seen = std::make_shared<std::vector<Seen>>();
  ASSERT_EQ(RunScripted(service, Request("next", compacted.session_id), {Text("ok")}, seen).status,
            protocol::ExecStatus::kSucceeded);
  EXPECT_NE(seen->back().system_prompt.find("history_search"), std::string::npos);
  // The archived text itself never enters the system prompt.
  EXPECT_EQ(seen->back().system_prompt.find(kTokenA), std::string::npos);
}

// --- Store-level archive view ---------------------------------------------------------------

TEST_F(HistorySearchTest, HasArchiveIsFalseUntilACompactionCommits) {
  protocol::SessionMetadata seeded = SeedCompactableSession(*store_, workspace_, kTokenA);
  EXPECT_FALSE(store_->HasArchive(seeded));
  std::vector<ArchivedCompaction> loaded;
  std::string error;
  ASSERT_TRUE(store_->LoadArchives(seeded, loaded, error)) << error;
  EXPECT_TRUE(loaded.empty());
}

// --- Tool-level validation and failure handling -----------------------------------------------

TEST_F(HistorySearchTest, AnUnreadableArchiveFailsClosedWithoutLeakingItsPath) {
  protocol::SessionMetadata compacted = CompactedSession(kTokenA);
  const fs::path archive_dir = store_->PathsFor(compacted).dir / "compactions";
  std::ofstream(ArchiveFiles(archive_dir).front(), std::ios::trunc) << "not json\n";

  std::unique_ptr<agent_core::Tool> tool = MakeHistorySearchTool(*store_, compacted);
  agent_core::ToolResult result = tool->Execute({{"query", kTokenA}});
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.error_code, "ARCHIVE_UNREADABLE");
  EXPECT_EQ(result.text.find(archive_dir.string()), std::string::npos) << result.text;
}

TEST_F(HistorySearchTest, ToolRefusesMalformedArguments) {
  protocol::SessionMetadata compacted = CompactedSession(kTokenA);
  std::unique_ptr<agent_core::Tool> tool = MakeHistorySearchTool(*store_, compacted);

  EXPECT_TRUE(tool->Execute({{"query", ""}}).is_error);
  EXPECT_TRUE(tool->Execute({{"query", "   "}}).is_error);
  EXPECT_TRUE(tool->Execute({{"query", 42}}).is_error);
  EXPECT_TRUE(tool->Execute({{"query", std::string(513, 'a')}}).is_error);
  EXPECT_TRUE(tool->Execute({{"query", kTokenA}, {"compaction_id", 7}}).is_error);
  EXPECT_TRUE(tool->Execute({{"query", kTokenA}, {"compaction_id", "no-such-id"}}).is_error);
  EXPECT_FALSE(tool->Execute({{"query", std::string(512, 'a')}}).is_error);

  // An empty compaction_id is not a filter.
  agent_core::ToolResult all = tool->Execute({{"query", kTokenA}, {"compaction_id", ""}});
  EXPECT_FALSE(all.is_error);
  EXPECT_NE(all.text.find(kTokenA), std::string::npos);
}

// --- Bounds and matching of the pure search ------------------------------------------------

ArchivedCompaction Archive(const std::string& id, std::int64_t generation,
                           std::vector<agent_runtime::Message> records) {
  ArchivedCompaction archive;
  archive.compaction_id = id;
  archive.generation = generation;
  archive.records = std::move(records);
  return archive;
}

TEST(HistorySearchBoundsTest, AHugeMessageYieldsOneExcerptOfAtMost2KiB) {
  // Multi-byte filler, so the cut has to land on code point boundaries.
  std::string body;
  for (int i = 0; i < 100000; ++i) body += "\xC3\xA9";  // "é"
  body += " needle ";
  for (int i = 0; i < 100000; ++i) body += "\xC3\xA9";
  const std::vector<ArchivedCompaction> archives =
      {Archive("c-1", 0, {agent_runtime::UserMessage{body, 1}})};

  const HistorySearchOutput output = SearchArchives(archives, "needle", std::nullopt);
  EXPECT_FALSE(output.is_error);
  EXPECT_NE(output.text.find("needle"), std::string::npos);
  EXPECT_LE(output.text.size(), kHistorySearchMaxSnippetBytes);
  EXPECT_NE(output.text.find("[compaction c-1 | message 1 | user]"), std::string::npos);
}

std::size_t CountEntries(const std::string& text) {
  std::size_t entries = 0;
  for (std::size_t at = text.find("[compaction "); at != std::string::npos;
       at = text.find("[compaction ", at + 1)) {
    ++entries;
  }
  return entries;
}

TEST(HistorySearchBoundsTest, ShortMatchesAreCappedAtTwentyResults) {
  std::vector<agent_runtime::Message> records;
  for (int i = 0; i < 60; ++i) {
    records.push_back(agent_runtime::UserMessage{"needle " + std::to_string(i), 1});
  }
  const HistorySearchOutput output =
      SearchArchives({Archive("c-1", 0, records)}, "needle", std::nullopt);
  EXPECT_FALSE(output.is_error);
  EXPECT_EQ(CountEntries(output.text), kHistorySearchMaxResults);
  EXPECT_LE(output.text.size(), kHistorySearchMaxOutputBytes);
  EXPECT_NE(output.text.find("[40 more matching message(s) not shown"), std::string::npos);
}

TEST(HistorySearchBoundsTest, LongMatchesStayWithin16KiBTotal) {
  std::vector<agent_runtime::Message> records;
  for (int i = 0; i < 60; ++i) {
    records.push_back(agent_runtime::UserMessage{
        "needle " + std::string(3000, static_cast<char>('a' + i % 20)), 1});
  }
  const HistorySearchOutput output =
      SearchArchives({Archive("c-1", 0, records)}, "needle", std::nullopt);
  EXPECT_FALSE(output.is_error);
  EXPECT_LE(output.text.size(), kHistorySearchMaxOutputBytes);
  // Each excerpt of 3 KB messages is near 2 KiB, so the total limit ends the list first.
  const std::size_t entries = CountEntries(output.text);
  EXPECT_GE(entries, 1u);
  EXPECT_LT(entries, kHistorySearchMaxResults);
  EXPECT_NE(output.text.find("more matching message(s) not shown"), std::string::npos);
  // Every excerpt, on its own, stays within its bound.
  std::size_t begin = 0;
  while (begin < output.text.size()) {
    const std::size_t end = output.text.find("\n\n", begin);
    const std::size_t length = (end == std::string::npos ? output.text.size() : end) - begin;
    if (output.text.compare(begin, 1, "[") == 0) {
      EXPECT_LE(length, kHistorySearchMaxSnippetBytes);
    }
    if (end == std::string::npos) break;
    begin = end + 2;
  }
}

TEST(HistorySearchBoundsTest, NewestArchiveComesFirstAndCompactionIdLimitsTheSearch) {
  const std::vector<ArchivedCompaction> archives = {
      Archive("old-id", 0, {agent_runtime::UserMessage{"Needle in the old one", 1}}),
      Archive("new-id", 1, {agent_runtime::UserMessage{"needle in the new one", 1}}),
  };
  const HistorySearchOutput both = SearchArchives(archives, "NEEDLE", std::nullopt);
  ASSERT_FALSE(both.is_error);
  EXPECT_LT(both.text.find("[compaction new-id"), both.text.find("[compaction old-id"));

  const HistorySearchOutput limited = SearchArchives(archives, "needle", std::string("old-id"));
  EXPECT_FALSE(limited.is_error);
  EXPECT_NE(limited.text.find("[compaction old-id"), std::string::npos);
  EXPECT_EQ(limited.text.find("new-id"), std::string::npos);

  EXPECT_TRUE(SearchArchives(archives, "needle", std::string("missing")).is_error);
}

TEST(HistorySearchBoundsTest, EveryTermMustOccurInTheSameMessage) {
  const std::vector<ArchivedCompaction> archives = {
      Archive("c", 0,
              {agent_runtime::UserMessage{"alpha only", 1},
               agent_runtime::UserMessage{"beta only", 1},
               agent_runtime::UserMessage{"alpha and beta", 1}})};
  const HistorySearchOutput output = SearchArchives(archives, "alpha beta", std::nullopt);
  EXPECT_FALSE(output.is_error);
  EXPECT_NE(output.text.find("message 3"), std::string::npos);
  EXPECT_EQ(output.text.find("message 1"), std::string::npos);
  EXPECT_EQ(output.text.find("message 2"), std::string::npos);
}

TEST(HistorySearchBoundsTest, QueryLengthIsCountedInCodePoints) {
  EXPECT_TRUE(HistoryQueryError("").has_value());
  EXPECT_TRUE(HistoryQueryError(" \t ").has_value());
  EXPECT_FALSE(HistoryQueryError(std::string(512, 'a')).has_value());
  EXPECT_TRUE(HistoryQueryError(std::string(513, 'a')).has_value());
  std::string cjk512;
  for (int i = 0; i < 512; ++i) cjk512 += "\xE6\x96\x87";  // 文
  EXPECT_FALSE(HistoryQueryError(cjk512).has_value());
  EXPECT_TRUE(HistoryQueryError(cjk512 + "\xE6\x96\x87").has_value());
}

}  // namespace
}  // namespace mcode::app
