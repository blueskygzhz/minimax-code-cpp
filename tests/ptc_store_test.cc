#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "agent-core/tools.h"
#include "agent-tools/ptc_store.h"
#include "agent-tools/ptc_tool.h"

namespace mcode::agent_tools {
namespace fs = std::filesystem;
namespace {

using json = nlohmann::json;

constexpr std::size_t kMiB = 1024 * 1024;

class ScopedEnv {
 public:
  explicit ScopedEnv(std::string name) : name_(std::move(name)) {
    if (const char* value = std::getenv(name_.c_str()); value != nullptr) {
      had_previous_ = true;
      previous_ = value;
    }
  }
  ~ScopedEnv() {
    if (had_previous_) {
      setenv(name_.c_str(), previous_.c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
  }
  void Set(const std::string& value) { setenv(name_.c_str(), value.c_str(), 1); }

 private:
  std::string name_;
  std::string previous_;
  bool had_previous_ = false;
};

// A scratch directory per test. Sessions live under it as <root>/<name>/ptc-store, the layout the
// local runtime gives a Session's store.
class ScratchTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static int counter = 0;
    root_ = fs::temp_directory_path() /
            ("mcode-ptc-store-" + std::to_string(getpid()) + "-" + std::to_string(++counter));
    fs::create_directories(root_);
  }
  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  fs::path SessionStoreDir(const std::string& session) const {
    return root_ / session / "ptc-store";
  }

  // A worker script run through /bin/sh in place of node, so the host protocol is exercised
  // without Node.js.
  void WriteWorker(const std::string& name, const std::string& body) {
    std::ofstream out(root_ / name, std::ios::binary);
    out << "#!/bin/sh\n" << body;
  }

  fs::path root_;
};

class PtcStore : public ScratchTest {};
class PtcStoreHost : public ScratchTest {};
class PtcStoreRunCode : public ScratchTest {};

std::vector<fs::path> FilesUnder(const fs::path& dir) {
  std::vector<fs::path> files;
  std::error_code ec;
  for (const auto& entry : fs::recursive_directory_iterator(dir, ec)) {
    if (entry.is_regular_file()) files.push_back(entry.path());
  }
  return files;
}

PtcStoreWrite Write(const std::string& key, const std::string& value_json,
                    std::optional<std::string> desc = std::nullopt) {
  return PtcStoreWrite{key, value_json, std::move(desc)};
}

// --- Store class (A, B, D, E, F and the count bookkeeping) --------------------------------------

TEST_F(PtcStore, WritesReadBackTheSameJsonAndKeepTheDescription) {
  PtcSessionStore store(SessionStoreDir("s1"));
  EXPECT_FALSE(store.Commit({Write("k", R"({"a":1})", "a note")}).has_value());

  EXPECT_EQ(store.Read("k"), std::optional<std::string>(R"({"a":1})"));
  const std::vector<PtcStoreIndexEntry> index = store.Index();
  ASSERT_EQ(index.size(), 1u);
  EXPECT_EQ(index[0].key, "k");
  EXPECT_EQ(index[0].bytes, std::string(R"({"a":1})").size());
  EXPECT_EQ(index[0].desc, std::optional<std::string>("a note"));
  EXPECT_FALSE(store.Read("missing").has_value());
}

TEST_F(PtcStore, OverwriteReplacesTheOldValueAndKeepsTheDescription) {
  PtcSessionStore store(SessionStoreDir("s1"));
  ASSERT_FALSE(store.Commit({Write("k", "1", "first")}).has_value());
  ASSERT_FALSE(store.Commit({Write("k", "[2]")}).has_value());  // no desc: the key keeps "first"

  EXPECT_EQ(store.Read("k"), std::optional<std::string>("[2]"));
  const std::vector<PtcStoreIndexEntry> index = store.Index();
  ASSERT_EQ(index.size(), 1u);
  EXPECT_EQ(index[0].bytes, 3u);
  EXPECT_EQ(index[0].desc, std::optional<std::string>("first"));

  // Only the value the index names survives: the replaced file is removed.
  std::size_t value_files = 0;
  for (const fs::path& file : FilesUnder(SessionStoreDir("s1"))) {
    if (file.filename() != "index.json") ++value_files;
  }
  EXPECT_EQ(value_files, 1u);
}

TEST_F(PtcStore, KeysNeverNameAFileOutsideTheStoreDirectory) {
  const fs::path dir = SessionStoreDir("s1");
  PtcSessionStore store(dir);
  const std::vector<std::string> keys = {"../escape",         "/absolute/path",
                                         "../../../escape2", "a/b/../../c",
                                         "..",                ".",
                                         "nested/dir/key",    "..\\win\\escape",
                                         "sub/../../../../../tmp/x"};
  std::vector<PtcStoreWrite> writes;
  for (const std::string& key : keys) writes.push_back(Write(key, "\"v\""));
  ASSERT_FALSE(store.Commit(writes).has_value());

  for (const std::string& key : keys) {
    EXPECT_EQ(store.Read(key), std::optional<std::string>("\"v\"")) << key;
  }
  // Every file is inside the store directory and named by the store: a digest, a generation, or
  // the index. Nothing was created next to the store or anywhere else under the scratch root.
  const std::regex value_name(R"([0-9a-f]{64}\.[0-9]+\.json)");
  const std::vector<fs::path> files = FilesUnder(root_);
  ASSERT_EQ(files.size(), keys.size() + 1);
  for (const fs::path& file : files) {
    EXPECT_EQ(file.parent_path(), dir) << file;
    const std::string name = file.filename().string();
    EXPECT_TRUE(name == "index.json" || std::regex_match(name, value_name)) << name;
  }
  // The session directory holds only the store.
  std::set<std::string> session_entries;
  for (const auto& entry : fs::directory_iterator(root_ / "s1")) {
    session_entries.insert(entry.path().filename().string());
  }
  EXPECT_EQ(session_entries, std::set<std::string>{"ptc-store"});
  EXPECT_FALSE(fs::exists(root_ / "escape"));
  EXPECT_FALSE(fs::exists(root_ / "s1" / "escape"));
}

TEST_F(PtcStore, SessionsHaveSeparateStores) {
  PtcSessionStore first(SessionStoreDir("s1"));
  PtcSessionStore second(SessionStoreDir("s2"));
  ASSERT_FALSE(first.Commit({Write("k", R"({"owner":"s1"})")}).has_value());

  EXPECT_EQ(first.Read("k"), std::optional<std::string>(R"({"owner":"s1"})"));
  EXPECT_FALSE(second.Read("k").has_value());
  EXPECT_TRUE(second.Index().empty());
}

TEST_F(PtcStore, RefusesAValueOverOneMebibyteAndKeepsTheOldOne) {
  PtcSessionStore store(SessionStoreDir("s1"));
  ASSERT_FALSE(store.Commit({Write("k", "1")}).has_value());

  const std::string too_big(kMiB + 1, '1');
  const auto refusal = store.Commit({Write("k", too_big)});
  ASSERT_TRUE(refusal.has_value());
  EXPECT_NE(refusal->find("over the 1048576-byte limit"), std::string::npos) << *refusal;
  EXPECT_EQ(store.Read("k"), std::optional<std::string>("1"));

  // Exactly one MiB is allowed.
  const std::string at_limit(kMiB, '1');
  EXPECT_FALSE(store.Commit({Write("big", at_limit)}).has_value());
  EXPECT_EQ(store.Read("big")->size(), kMiB);
}

TEST_F(PtcStore, RefusesEmptyAndOverlongKeysAndCountsUtf16Units) {
  PtcSessionStore store(SessionStoreDir("s1"));
  EXPECT_TRUE(store.Commit({Write("", "1")}).has_value());
  EXPECT_TRUE(store.Commit({Write(std::string(257, 'k'), "1")}).has_value());
  EXPECT_FALSE(store.Commit({Write(std::string(256, 'k'), "1")}).has_value());

  // A key's length is counted in UTF-16 units, as the guest's key.length counts it: 256 CJK
  // characters (one unit each, three bytes each) pass, 257 do not.
  std::string cjk256;
  for (int i = 0; i < 256; ++i) cjk256 += "\xE4\xB8\x80";
  EXPECT_FALSE(store.Commit({Write(cjk256, "1")}).has_value());
  std::string cjk257 = cjk256 + "\xE4\xB8\x80";
  EXPECT_TRUE(store.Commit({Write(cjk257, "1")}).has_value());

  // Astral characters take two units each: 128 of them are 256 units, 129 are 258.
  std::string emoji128;
  std::string emoji129;
  for (int i = 0; i < 128; ++i) emoji128 += "\xF0\x9F\x98\x80";
  emoji129 = emoji128 + "\xF0\x9F\x98\x80";
  EXPECT_FALSE(store.Commit({Write(emoji128, "1")}).has_value());
  EXPECT_TRUE(store.Commit({Write(emoji129, "1")}).has_value());

  // Accepted: the 256-byte key, the 256-character CJK key and the 128-emoji key.
  EXPECT_EQ(store.Index().size(), 3u);
}

TEST_F(PtcStore, RefusesTheTwoHundredFirstKeyAndAWriteOverSixteenMebibytes) {
  PtcSessionStore store(SessionStoreDir("s1"));
  std::vector<PtcStoreWrite> keys;
  for (int i = 0; i < 200; ++i) keys.push_back(Write("k" + std::to_string(i), "1"));
  ASSERT_FALSE(store.Commit(keys).has_value());
  EXPECT_TRUE(store.Commit({Write("k200", "1")}).has_value());
  // An existing key is still writable at the key limit.
  EXPECT_FALSE(store.Commit({Write("k7", "2")}).has_value());
  EXPECT_EQ(store.Index().size(), 200u);

  // Sixteen one-MiB values fill the total exactly; a seventeenth byte is refused.
  PtcSessionStore full(SessionStoreDir("s2"));
  const std::string one_mib(kMiB, '1');
  for (int i = 0; i < 16; ++i) {
    ASSERT_FALSE(full.Commit({Write("v" + std::to_string(i), one_mib)}).has_value()) << i;
  }
  const auto refusal = full.Commit({Write("extra", "1")});
  ASSERT_TRUE(refusal.has_value());
  EXPECT_NE(refusal->find("16777216 bytes"), std::string::npos) << *refusal;
  // Overwriting a key with a value of the same size stays within the total.
  EXPECT_FALSE(full.Commit({Write("v0", one_mib)}).has_value());
  // A batch is all or nothing: the valid write in front of a refused one is not stored.
  EXPECT_TRUE(full.Commit({Write("v1", "2"), Write("extra", std::string(kMiB + 1, '1'))}).has_value());
  EXPECT_EQ(full.Read("v1"), std::optional<std::string>(one_mib));
  EXPECT_EQ(full.Index().size(), 16u);
}

TEST_F(PtcStore, UnreadableIndexRefusesCommitsInsteadOfReplacingValues) {
  const fs::path dir = SessionStoreDir("s1");
  PtcSessionStore store(dir);
  ASSERT_FALSE(store.Commit({Write("k", "1")}).has_value());
  {
    std::ofstream out(dir / "index.json", std::ios::binary | std::ios::trunc);
    out << "not an index";
  }
  EXPECT_TRUE(store.Index().empty());
  EXPECT_FALSE(store.Read("k").has_value());
  EXPECT_TRUE(store.Commit({Write("k", "2")}).has_value());
  std::ifstream in(dir / "index.json", std::ios::binary);
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  EXPECT_EQ(text, "not an index");
}

TEST_F(PtcStore, DescriptionIsCutToOneThousandTwentyFourCodePoints) {
  PtcSessionStore store(SessionStoreDir("s1"));
  std::string desc;
  for (int i = 0; i < 1100; ++i) desc += "\xC3\xA9";  // é, two bytes each
  ASSERT_FALSE(store.Commit({Write("k", "1", desc)}).has_value());
  const std::vector<PtcStoreIndexEntry> index = store.Index();
  ASSERT_EQ(index.size(), 1u);
  ASSERT_TRUE(index[0].desc.has_value());
  EXPECT_EQ(index[0].desc->size(), 1024u * 2u);
}

TEST_F(PtcStore, CountsAccumulateLoadsAndRejections) {
  PtcSessionStore store(SessionStoreDir("s1"));
  EXPECT_EQ(store.Counts().loads, 0u);
  store.AddCounts(2, 1);
  store.AddCounts(1, 3);
  EXPECT_EQ(store.Counts().loads, 3u);
  EXPECT_EQ(store.Counts().rejected, 4u);
}

// --- Host protocol with a scripted worker (no Node.js needed) ----------------------------------

// The start message carries the Session's keys and limits only when the program has a store.
TEST_F(PtcStoreHost, StartMessageCarriesTheStoreIndexOnlyWhenThereIsAStore) {
  ScopedEnv node("MINIMAX_NODE");
  ScopedEnv script("MINIMAX_PTC_WORKER_SCRIPT");
  node.Set("/bin/sh");
  // The script reports what it saw in the start line as the program's return value: 1 when the
  // start carries the key and the limits, 3 when it carries an index of another shape, else 2.
  WriteWorker("start-echo.sh",
              "IFS= read -r start\n"
              "printf '%s\\n' '{\"type\":\"ready\"}'\n"
              "case \"$start\" in *'\"storeIndex\":[{\"bytes\":1,\"key\":\"k\"}]'*"
              "'\"storeLimits\":{\"maxKeyLength\":256'*) v=1 ;; "
              "*storeIndex*) v=3 ;; *) v=2 ;; esac\n"
              "printf '{\"type\":\"completed\",\"valueJson\":\"%s\"}\\n' \"$v\"\n");
  script.Set((root_ / "start-echo.sh").string());

  PtcStoreHandle store = std::make_shared<PtcSessionStore>(SessionStoreDir("s1"));
  ASSERT_FALSE(store->Commit({Write("k", "1")}).has_value());
  auto with_store = MakeRunCodeTool(root_, {"read"}, nullptr, nullptr, nullptr, nullptr, store);
  auto* nested = dynamic_cast<agent_core::NestedTool*>(with_store.get());
  ASSERT_NE(nested, nullptr);
  nested->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });
  const agent_core::ToolResult with = with_store->Execute(
      json{{"code", "return 1;"}, {"description", "start with store"}});
  EXPECT_EQ(with.text, "1");

  auto without_store = MakeRunCodeTool(root_, {"read"});
  nested = dynamic_cast<agent_core::NestedTool*>(without_store.get());
  ASSERT_NE(nested, nullptr);
  nested->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });
  const agent_core::ToolResult without = without_store->Execute(
      json{{"code", "return 1;"}, {"description", "start without store"}});
  EXPECT_EQ(without.text, "2");
}

// The host answers a store_load from the Session's store, and commits what a completed program
// wrote. The first program stores a value; the second loads it through the host.
TEST_F(PtcStoreHost, HostAnswersLoadsAndCommitsCompletedPrograms) {
  ScopedEnv node("MINIMAX_NODE");
  ScopedEnv script("MINIMAX_PTC_WORKER_SCRIPT");
  node.Set("/bin/sh");
  WriteWorker("store-write.sh",
              "IFS= read -r start\n"
              "printf '%s\\n' '{\"type\":\"ready\"}'\n"
              "printf '%s\\n' '{\"type\":\"store_write\",\"key\":\"k\",\"valueJson\":\"{\\\"a\\\":1}\","
              "\"desc\":\"note\"}'\n"
              "printf '%s\\n' '{\"type\":\"completed\",\"valueJson\":\"1\"}'\n");
  WriteWorker("store-load.sh",
              "IFS= read -r start\n"
              "printf '%s\\n' '{\"type\":\"ready\"}'\n"
              "printf '%s\\n' '{\"type\":\"store_load\",\"requestId\":\"store-1\",\"key\":\"k\"}'\n"
              "IFS= read -r answer\n"
              "case \"$answer\" in *'\"found\":true'*'\\\"a\\\":1'*) "
              "printf '%s\\n' '{\"type\":\"completed\",\"valueJson\":\"\\\"loaded\\\"\"}' ;; "
              "*) printf '%s\\n' '{\"type\":\"completed\",\"valueJson\":\"\\\"wrong\\\"\"}' ;; esac\n");
  PtcStoreHandle store = std::make_shared<PtcSessionStore>(SessionStoreDir("s1"));

  script.Set((root_ / "store-write.sh").string());
  auto writer = MakeRunCodeTool(root_, {"read"}, nullptr, nullptr, nullptr, nullptr, store);
  dynamic_cast<agent_core::NestedTool*>(writer.get())
      ->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });
  EXPECT_EQ(writer->Execute(json{{"code", "return 1;"}, {"description", "write"}}).text, "1");
  EXPECT_EQ(store->Read("k"), std::optional<std::string>("{\"a\":1}"));
  ASSERT_EQ(store->Index().size(), 1u);
  EXPECT_EQ(store->Index()[0].desc, std::optional<std::string>("note"));

  script.Set((root_ / "store-load.sh").string());
  auto reader = MakeRunCodeTool(root_, {"read"}, nullptr, nullptr, nullptr, nullptr, store);
  dynamic_cast<agent_core::NestedTool*>(reader.get())
      ->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });
  const agent_core::ToolResult loaded =
      reader->Execute(json{{"code", "load"}, {"description", "read"}});
  EXPECT_FALSE(loaded.is_error);
  EXPECT_EQ(loaded.text, "\"loaded\"");
}

// A program that was stopped, or refused its own call, keeps nothing: only a program that
// returned or threw (guest_error) commits.
TEST_F(PtcStoreHost, StoppedProgramsDiscardTheirWritesAndThrownOnesKeepThem) {
  ScopedEnv node("MINIMAX_NODE");
  ScopedEnv script("MINIMAX_PTC_WORKER_SCRIPT");
  node.Set("/bin/sh");
  const std::string write_lost =
      "printf '%s\\n' '{\"type\":\"store_write\",\"key\":\"lost\",\"valueJson\":\"2\"}'\n";
  WriteWorker("stopped.sh",
              "IFS= read -r start\n"
              "printf '%s\\n' '{\"type\":\"ready\"}'\n" +
                  write_lost +
                  "printf '%s\\n' '{\"type\":\"failed\",\"error\":{\"code\":\"cancelled\","
                  "\"message\":\"PTC execution was cancelled.\"}}'\n");
  WriteWorker("thrown.sh",
              "IFS= read -r start\n"
              "printf '%s\\n' '{\"type\":\"ready\"}'\n"
              "printf '%s\\n' '{\"type\":\"store_write\",\"key\":\"kept\",\"valueJson\":\"2\"}'\n"
              "printf '%s\\n' '{\"type\":\"failed\",\"error\":{\"code\":\"guest_error\","
              "\"message\":\"boom\"}}'\n");
  PtcStoreHandle store = std::make_shared<PtcSessionStore>(SessionStoreDir("s1"));

  script.Set((root_ / "stopped.sh").string());
  auto stopped = MakeRunCodeTool(root_, {"read"}, nullptr, nullptr, nullptr, nullptr, store);
  dynamic_cast<agent_core::NestedTool*>(stopped.get())
      ->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });
  EXPECT_TRUE(stopped->Execute(json{{"code", "x"}, {"description", "stopped"}}).is_error);
  EXPECT_FALSE(store->Read("lost").has_value());

  script.Set((root_ / "thrown.sh").string());
  auto thrown = MakeRunCodeTool(root_, {"read"}, nullptr, nullptr, nullptr, nullptr, store);
  dynamic_cast<agent_core::NestedTool*>(thrown.get())
      ->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });
  EXPECT_TRUE(thrown->Execute(json{{"code", "x"}, {"description", "thrown"}}).is_error);
  EXPECT_EQ(store->Read("kept"), std::optional<std::string>("2"));
}

// A load the host has not answered parks the worker. Cancelling the run must still end it promptly:
// the host kills the worker instead of waiting for an answer.
TEST_F(PtcStoreHost, CancellingARunWhileALoadIsParkedEndsIt) {
  ScopedEnv node("MINIMAX_NODE");
  ScopedEnv script("MINIMAX_PTC_WORKER_SCRIPT");
  node.Set("/bin/sh");
  WriteWorker("parked-load.sh",
              "IFS= read -r start\n"
              "printf '%s\\n' '{\"type\":\"ready\"}'\n"
              "printf '%s\\n' '{\"type\":\"store_load\",\"requestId\":\"store-1\",\"key\":\"k\"}'\n"
              "sleep 30\n");
  script.Set((root_ / "parked-load.sh").string());
  PtcStoreHandle store = std::make_shared<PtcSessionStore>(SessionStoreDir("s1"));
  ASSERT_FALSE(store->Commit({Write("k", "1")}).has_value());

  std::atomic<bool> cancelled{false};
  auto tool = MakeRunCodeTool(root_, {"read"}, &cancelled, nullptr, nullptr, nullptr, store);
  dynamic_cast<agent_core::NestedTool*>(tool.get())
      ->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });
  std::thread canceller([&cancelled] {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    cancelled.store(true);
  });
  const auto started = std::chrono::steady_clock::now();
  const agent_core::ToolResult result =
      tool->Execute(json{{"code", "return load('k');"}, {"description", "parked load"}});
  canceller.join();
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.error_code, "cancelled");
  EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(5));
  EXPECT_EQ(store->Read("k"), std::optional<std::string>("1"));
}

TEST_F(PtcStoreHost, RunCodeDescriptionMentionsStoreOnlyWhenThereIsAStore) {
  auto without = MakeRunCodeTool(root_, {"read"});
  EXPECT_EQ(without->Definition().description.find("store(key"), std::string::npos);
  auto with = MakeRunCodeTool(root_, {"read"}, nullptr, nullptr, nullptr, nullptr,
                              std::make_shared<PtcSessionStore>(SessionStoreDir("s1")));
  EXPECT_NE(with->Definition().description.find("store(key, value, desc)"), std::string::npos);
  EXPECT_NE(with->Definition().description.find("load(key)"), std::string::npos);
}

// --- Real worker end to end (MCODE_PTC_E2E_NODE) -----------------------------------------------

// Runs the real worker under a Node.js >=16 binary. Set MCODE_PTC_E2E_NODE to that binary
// (dependencies installed with `npm ci`); without it these tests are skipped, not passed.
std::unique_ptr<agent_core::Tool> MakeToolWithStore(const fs::path& root, PtcStoreHandle store) {
  auto tool = MakeRunCodeTool(root, {"read"}, nullptr, nullptr, nullptr, nullptr,
                              std::move(store));
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  if (nested != nullptr) {
    nested->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });
  }
  return tool;
}

agent_core::ToolResult RunProgram(agent_core::Tool& tool, const std::string& code,
                                  std::optional<std::int64_t> timeout_ms = std::nullopt) {
  json arguments{{"code", code}, {"description", "store test"}};
  if (timeout_ms) arguments["timeout_ms"] = *timeout_ms;
  return tool.Execute(arguments);
}

#define REQUIRE_PTC_E2E_NODE()                                                  \
  const char* e2e_node = std::getenv("MCODE_PTC_E2E_NODE");                     \
  if (e2e_node == nullptr || *e2e_node == '\0') {                               \
    GTEST_SKIP() << "MCODE_PTC_E2E_NODE not set: the real worker was not run";  \
  }                                                                             \
  ScopedEnv node_env("MINIMAX_NODE");                                           \
  node_env.Set(e2e_node)

TEST_F(PtcStoreRunCode, ValueStoredByOneRunIsLoadedByTheNextRun) {
  REQUIRE_PTC_E2E_NODE();
  PtcStoreHandle first_turn = std::make_shared<PtcSessionStore>(SessionStoreDir("s1"));
  auto writer = MakeToolWithStore(root_, first_turn);
  const agent_core::ToolResult stored =
      RunProgram(*writer, "store('k', { a: 1 }, 'probe value'); return 'stored';");
  EXPECT_FALSE(stored.is_error) << stored.text;
  EXPECT_EQ(stored.text, "\"stored\"");

  // A later Turn of the same Session holds a store of its own, read from the same directory.
  PtcStoreHandle second_turn = std::make_shared<PtcSessionStore>(SessionStoreDir("s1"));
  auto reader = MakeToolWithStore(root_, second_turn);
  const agent_core::ToolResult loaded = RunProgram(*reader, "return load('k');");
  EXPECT_FALSE(loaded.is_error) << loaded.text;
  EXPECT_EQ(loaded.text, "{\"a\":1}");
  ASSERT_EQ(second_turn->Index().size(), 1u);
  EXPECT_EQ(second_turn->Index()[0].desc, std::optional<std::string>("probe value"));
}

TEST_F(PtcStoreRunCode, OtherSessionsCannotLoadTheValue) {
  REQUIRE_PTC_E2E_NODE();
  auto writer = MakeToolWithStore(root_, std::make_shared<PtcSessionStore>(SessionStoreDir("s1")));
  ASSERT_FALSE(RunProgram(*writer, "store('k', 42); return 'stored';").is_error);

  auto other = MakeToolWithStore(root_, std::make_shared<PtcSessionStore>(SessionStoreDir("s2")));
  const agent_core::ToolResult result =
      RunProgram(*other, "return load('k') === undefined ? 'missing' : 'found';");
  EXPECT_FALSE(result.is_error) << result.text;
  EXPECT_EQ(result.text, "\"missing\"");
}

TEST_F(PtcStoreRunCode, OversizedValueIsCaughtByTheProgramAndCountedAsRejected) {
  REQUIRE_PTC_E2E_NODE();
  PtcStoreHandle store = std::make_shared<PtcSessionStore>(SessionStoreDir("s1"));
  auto tool = MakeToolWithStore(root_, store);
  const agent_core::ToolResult result = RunProgram(
      *tool,
      "let caught = ''; try { store('big', 'x'.repeat(1024 * 1024)); } "
      "catch (error) { caught = error.message; } store('small', 1); return caught;");
  EXPECT_FALSE(result.is_error) << result.text;
  EXPECT_NE(result.text.find("over the 1048576-byte limit"), std::string::npos) << result.text;

  EXPECT_EQ(store->Counts().rejected, 1u);
  const std::vector<PtcStoreIndexEntry> index = store->Index();
  ASSERT_EQ(index.size(), 1u);
  EXPECT_EQ(index[0].key, "small");
  EXPECT_FALSE(store->Read("big").has_value());
}

TEST_F(PtcStoreRunCode, UndefinedAndInvalidKeysAreRefusedAndCounted) {
  REQUIRE_PTC_E2E_NODE();
  PtcStoreHandle store = std::make_shared<PtcSessionStore>(SessionStoreDir("s1"));
  auto tool = MakeToolWithStore(root_, store);
  const agent_core::ToolResult result = RunProgram(
      *tool,
      "const refused = [];"
      "try { store('u', undefined); } catch (e) { refused.push('undefined'); }"
      "try { store('', 1); } catch (e) { refused.push('empty'); }"
      "try { store('k'.repeat(257), 1); } catch (e) { refused.push('long'); }"
      "try { load('k'.repeat(257)); } catch (e) { refused.push('load-long'); }"
      "store('ok'.repeat(128), 1);"  // 256 units: the longest accepted key
      "return refused;");
  EXPECT_FALSE(result.is_error) << result.text;
  EXPECT_EQ(result.text, "[\"undefined\",\"empty\",\"long\",\"load-long\"]");
  EXPECT_EQ(store->Counts().rejected, 4u);
  EXPECT_EQ(store->Counts().loads, 1u);
  const std::vector<PtcStoreIndexEntry> index = store->Index();
  ASSERT_EQ(index.size(), 1u);
  std::string expected_key;
  for (int i = 0; i < 128; ++i) expected_key += "ok";
  EXPECT_EQ(index[0].key, expected_key);
}

TEST_F(PtcStoreRunCode, LoadReadsWhatTheSameProgramStored) {
  REQUIRE_PTC_E2E_NODE();
  auto tool = MakeToolWithStore(root_, std::make_shared<PtcSessionStore>(SessionStoreDir("s1")));
  const agent_core::ToolResult result = RunProgram(*tool, "store('s', 5); return load('s');");
  EXPECT_FALSE(result.is_error) << result.text;
  EXPECT_EQ(result.text, "5");
}

TEST_F(PtcStoreRunCode, NoStoreMeansNoStoreOrLoadGlobal) {
  REQUIRE_PTC_E2E_NODE();
  auto tool = MakeRunCodeTool(root_, {"read"});
  dynamic_cast<agent_core::NestedTool*>(tool.get())
      ->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });
  const agent_core::ToolResult result = RunProgram(*tool, "return [typeof store, typeof load];");
  EXPECT_FALSE(result.is_error) << result.text;
  EXPECT_EQ(result.text, "[\"undefined\",\"undefined\"]");
}

TEST_F(PtcStoreRunCode, StoresOfAProgramThatTimesOutAreDiscarded) {
  REQUIRE_PTC_E2E_NODE();
  PtcStoreHandle store = std::make_shared<PtcSessionStore>(SessionStoreDir("s1"));
  auto tool = MakeToolWithStore(root_, store);
  const agent_core::ToolResult result =
      RunProgram(*tool, "store('gone', 1); while (true) {}", 1000);
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.error_code, "wall_clock_exceeded");
  EXPECT_TRUE(store->Index().empty());
}

}  // namespace
}  // namespace mcode::agent_tools
