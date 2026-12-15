#include <deque>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "config/config.h"
#include "config/data_dir.h"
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

class ScriptedProvider : public agent_runtime::Provider {
 public:
  explicit ScriptedProvider(std::vector<AssistantMessage> script)
      : script_(script.begin(), script.end()) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context& context,
                          const agent_runtime::StreamCallbacks& callbacks) override {
    counts.push_back(context.messages.size());
    if (external) external->push_back(context.messages.size());
    AssistantMessage message = script_.front();
    script_.pop_front();
    if (!message.error_message && callbacks.on_text_delta) {
      const std::string text = agent_runtime::TextOf(message);
      if (!text.empty()) callbacks.on_text_delta(text);
    }
    return message;
  }
  std::vector<std::size_t> counts;
  std::shared_ptr<std::vector<std::size_t>> external;

 private:
  std::deque<AssistantMessage> script_;
};

// Consumes one shared script across every provider the service creates, so the
// summarizer call and the turn's own call see the entries in order.
class SharedScriptProvider : public agent_runtime::Provider {
 public:
  explicit SharedScriptProvider(std::shared_ptr<std::deque<AssistantMessage>> script)
      : script_(std::move(script)) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context&,
                          const agent_runtime::StreamCallbacks& callbacks) override {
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
};

AssistantMessage Text(const std::string& text) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  message.stop_reason = StopReason::kStop;
  return message;
}

class TurnServiceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-service-" + std::to_string(getpid()));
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

  TurnRequest Request(const std::string& prompt) {
    TurnRequest request;
    request.prompt = prompt;
    request.model = agent_runtime::ModelReference{"minimax", "MiniMax-M3.1-Flash", ""};
    request.workspace = workspace_;
    return request;
  }

  fs::path root_;
  fs::path workspace_;
  config::Config config_;
  std::unique_ptr<SessionStore> store_;
};

TEST_F(TurnServiceTest, RunsATurnAndPersistsTheSession) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  script->push_back(Text("hello there"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });

  TurnRequest request = Request("say hello");
  RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kSucceeded);
  EXPECT_EQ(outcome.answer, "hello there");
  EXPECT_FALSE(outcome.ids.session_id.empty());
  EXPECT_EQ(outcome.session.status, protocol::SessionStatusView::kIdle);

  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(outcome.ids.session_id, loaded, error)) << error;
  EXPECT_EQ(loaded.workspace_dir, workspace_.string());

  std::vector<agent_runtime::Message> ledger = store_->LoadLedger(loaded, error);
  ASSERT_EQ(ledger.size(), 2u);
  EXPECT_EQ(std::get<agent_runtime::UserMessage>(ledger[0]).text, "say hello");
}

TEST_F(TurnServiceTest, ResumesASessionAndKeepsHistory) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  script->push_back(Text("first"));
  script->push_back(Text("second"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });

  RunOutcome first = service.Run(Request("one"), agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(first.status, protocol::ExecStatus::kSucceeded);

  TurnRequest second_request = Request("two");
  second_request.session_id = first.ids.session_id;
  RunOutcome second = service.Run(second_request, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(second.status, protocol::ExecStatus::kSucceeded);
  EXPECT_TRUE(second.resumed);
  EXPECT_EQ(second.ids.session_id, first.ids.session_id);

  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(second.ids.session_id, loaded, error)) << error;
  std::vector<agent_runtime::Message> ledger = store_->LoadLedger(loaded, error);
  EXPECT_EQ(ledger.size(), 4u);
}

TEST_F(TurnServiceTest, ContinuesTheLatestSessionInTheWorkspace) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  script->push_back(Text("first"));
  script->push_back(Text("second"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });

  RunOutcome first = service.Run(Request("one"), agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(first.status, protocol::ExecStatus::kSucceeded);
  TurnRequest request = Request("two");
  request.continue_session = true;
  RunOutcome second = service.Run(request, agent_core::TurnEvents{}, nullptr);
  EXPECT_TRUE(second.resumed);
  EXPECT_EQ(second.ids.session_id, first.ids.session_id);
}

TEST_F(TurnServiceTest, FailsWithoutAnApiKey) {
  config_.providers["minimax"].api_key.clear();
  config_.providers["minimax"].api_key_env = "MCODE_MISSING_KEY";
  TurnService service(config_, *store_);
  RunOutcome outcome = service.Run(Request("hi"), agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kFailed);
  EXPECT_EQ(outcome.error.code, "NO_API_KEY");
  EXPECT_EQ(outcome.error.category, shared::ErrorCategory::kConfig);
}

TEST_F(TurnServiceTest, ValidatesEffortBeforeCallingTheModel) {
  TurnService service(config_, *store_);
  service.SetProviderFactory([](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider({Text("x")}));
  });
  TurnRequest request = Request("hi");
  request.effort = "ultra";
  RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kFailed);
  EXPECT_EQ(outcome.error.code, "INVALID_EFFORT");
}

TEST_F(TurnServiceTest, InjectsAFirstTurnReminderWithoutPersistingIt) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  script->push_back(Text("ok"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });

  auto counts = std::make_shared<std::vector<std::size_t>>();
  service.SetProviderFactory([counts](agent_runtime::Api) {
    auto provider = std::make_unique<ScriptedProvider>(std::vector<AssistantMessage>{Text("ok")});
    provider->external = counts;
    return std::unique_ptr<agent_runtime::Provider>(std::move(provider));
  });

  RunOutcome outcome = service.Run(Request("hi"), agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded);
  ASSERT_EQ(counts->size(), 1u);
  EXPECT_EQ((*counts)[0], 2u);  // reminder + user prompt

  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(outcome.ids.session_id, loaded, error)) << error;
  std::vector<agent_runtime::Message> ledger = store_->LoadLedger(loaded, error);
  ASSERT_EQ(ledger.size(), 2u);
  EXPECT_EQ(std::get<agent_runtime::UserMessage>(ledger[0]).text, "hi");
}

TEST_F(TurnServiceTest, PermissionRulesFromDiskDenyTheToolCall) {
  {
    fs::create_directories(root_ / "data");
    std::ofstream out(root_ / "data" / "permission.json");
    out << R"({"version":2,"deny":[{"tool_name":"bash","matcher":{"kind":"command",)"
           R"("pattern":"rm:*"},"rule_content":"rm:*"}]})";
  }
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  AssistantMessage call;
  call.content.push_back(ToolCallBlock{"c1", "bash", {{"command", "rm -rf build"}}});
  call.stop_reason = StopReason::kToolUse;
  script->push_back(call);
  script->push_back(Text("denied"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });

  RunOutcome outcome = service.Run(Request("clean"), agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded);
  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(outcome.ids.session_id, loaded, error)) << error;
  std::vector<agent_runtime::Message> ledger = store_->LoadLedger(loaded, error);
  ASSERT_EQ(ledger.size(), 4u);
  const auto& result = std::get<agent_runtime::ToolResultMessage>(ledger[2]);
  EXPECT_TRUE(result.is_error);
  EXPECT_NE(result.text.find("Denied by global permission rule"), std::string::npos);
}

TEST_F(TurnServiceTest, BashRunInBackgroundStartsWithTheTaskManager) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  AssistantMessage call;
  call.content.push_back(ToolCallBlock{
      "c1", "bash", {{"command", "echo bg"}, {"run_in_background", true}, {"description", "bg"}}});
  call.stop_reason = StopReason::kToolUse;
  script->push_back(call);
  script->push_back(Text("started"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });

  RunOutcome outcome = service.Run(Request("bg"), agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded);
  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(outcome.ids.session_id, loaded, error)) << error;
  std::vector<agent_runtime::Message> ledger = store_->LoadLedger(loaded, error);
  ASSERT_EQ(ledger.size(), 4u);
  const auto& result = std::get<agent_runtime::ToolResultMessage>(ledger[2]);
  EXPECT_FALSE(result.is_error);
  EXPECT_NE(result.text.find("Started background task bg_"), std::string::npos);
}

TEST_F(TurnServiceTest, ExecutesCoreToolsInsideTheWorkspace) {
  {
    std::ofstream out(workspace_ / "note.txt");
    out << "hello\n";
  }
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  AssistantMessage call;
  call.content.push_back(ToolCallBlock{"c1", "read", {{"path", "note.txt"}}});
  call.stop_reason = StopReason::kToolUse;
  script->push_back(call);
  script->push_back(Text("read it"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });
  RunOutcome outcome = service.Run(Request("read note"), agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kSucceeded);
  EXPECT_EQ(outcome.answer, "read it");
  EXPECT_EQ(outcome.steps, 2);
}

}  // namespace
}  // namespace mcode::app

namespace mcode::app {
namespace {

// A Session whose ledger holds `messages` alternating user/assistant texts of
// `chars` characters each. Used to drive the context manager to compaction.
protocol::SessionMetadata SeedLongSession(SessionStore& store, const fs::path& workspace,
                                          int messages, std::size_t chars) {
  protocol::SessionMetadata metadata;
  metadata.workspace_dir = workspace.string();
  metadata.model.provider_id = "minimax";
  metadata.model.model_id = "MiniMax-M3.1-Flash";
  std::string error;
  EXPECT_TRUE(store.Create(metadata, error)) << error;
  std::vector<agent_runtime::Message> history;
  for (int i = 0; i < messages; ++i) {
    const std::string body(chars, static_cast<char>('a' + (i % 20)));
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

}  // namespace

// Between the compaction trigger and the provider limit (~382k..486k tokens for
// MiniMax-M3.1-Flash), the turn must compact and then persist its own answer.
// Before the fix the post-compaction index math dropped the prompt and answer.
TEST_F(TurnServiceTest, CompactionPersistsTheReplacedHistoryAndTheAnswer) {
  protocol::SessionMetadata seeded = SeedLongSession(*store_, workspace_, 6, 280000);
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::deque<AssistantMessage>>();
  script->push_back(Text("SUMMARY-BODY"));  // the summarizer call
  script->push_back(Text("final answer"));  // the turn's answer
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new SharedScriptProvider(script));
  });

  TurnRequest request = Request("continue please");
  request.session_id = seeded.session_id;
  RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;

  std::string error;
  std::vector<agent_runtime::Message> ledger = store_->LoadLedger(seeded, error);
  EXPECT_TRUE(script->empty()) << "summary and answer calls should both have run";
  bool has_summary = false;
  for (const agent_runtime::Message& message : ledger) {
    if (const auto* user = std::get_if<agent_runtime::UserMessage>(&message)) {
      // The body is followed by the precedence note (the session has user queries)
      // and the compaction-state appendix (checkpoint-format.ts).
      if (user->text.find("<summary>\nSUMMARY-BODY\n\n") != std::string::npos &&
          user->text.find("<mavis-context-appendix version=\"6\">") != std::string::npos) {
        has_summary = true;
      }
    }
  }
  EXPECT_TRUE(has_summary);
  // The replaced ledger is archived, not discarded.
  // The pre-image is archived as compactions/<id>.json with its records, semantic
  // revision and marker; compactions/generation.json is the marker of generation 1.
  int archive_files = 0;
  std::error_code ec;
  for (const auto& entry : fs::recursive_directory_iterator(root_ / "data", ec)) {
    if (entry.path().parent_path().filename() != "compactions") continue;
    if (entry.path().filename() == "generation.json") {
      std::ifstream in(entry.path());
      const std::string text((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
      EXPECT_NE(text.find("\"generation\":1"), std::string::npos);
      EXPECT_NE(text.find("\"parentSnapshot\":{"), std::string::npos);
      continue;
    }
    if (entry.path().extension() != ".json") continue;
    ++archive_files;
    std::ifstream in(entry.path());
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    EXPECT_NE(text.find("\"strategyVersion\":\"agent-modules-context-manager-v1\""),
              std::string::npos);
    EXPECT_NE(text.find("\"compactedMessages\":"), std::string::npos);
    EXPECT_NE(text.find("\"revision\":\"sha256:"), std::string::npos);
  }
  EXPECT_EQ(archive_files, 1);
  EXPECT_EQ(store_->ActiveGeneration(seeded), 1);
  std::string lineage_error;
  EXPECT_TRUE(store_->VerifyLineage(seeded, lineage_error)) << lineage_error;
  // A changed archived record no longer matches the revision its successor names.
  for (const auto& entry : fs::recursive_directory_iterator(root_ / "data", ec)) {
    if (entry.path().parent_path().filename() != "compactions" || entry.path().extension() != ".json" ||
        entry.path().filename() == "generation.json") {
      continue;
    }
    std::string text;
    {
      std::ifstream in(entry.path());
      text.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    const std::size_t at = text.find("\"text\":\"");
    ASSERT_NE(at, std::string::npos);
    text.insert(at + 8, "TAMPERED ");
    std::ofstream(entry.path(), std::ios::trunc) << text;
  }
  EXPECT_FALSE(store_->VerifyLineage(seeded, lineage_error));
  EXPECT_NE(lineage_error.find("revision does not verify"), std::string::npos) << lineage_error;
  ASSERT_FALSE(ledger.empty());
  const auto* last = std::get_if<AssistantMessage>(&ledger.back());
  ASSERT_NE(last, nullptr);
  EXPECT_EQ(agent_runtime::TextOf(*last), "final answer");
}

// Above the provider input limit, compaction is the remedy: admission must not
// refuse the Session before the context manager has had a chance to compact.
TEST_F(TurnServiceTest, OversizedSessionIsCompactedNotRejectedAtAdmission) {
  protocol::SessionMetadata seeded = SeedLongSession(*store_, workspace_, 6, 400000);
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::deque<AssistantMessage>>();
  script->push_back(Text("SUMMARY-BODY"));
  script->push_back(Text("final answer"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new SharedScriptProvider(script));
  });

  TurnRequest request = Request("continue please");
  request.session_id = seeded.session_id;
  RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);
  EXPECT_NE(outcome.error.code, "CONTEXT_WINDOW_EXCEEDED");
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
}

}  // namespace mcode::app
