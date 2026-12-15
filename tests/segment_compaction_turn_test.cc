#include <atomic>
#include <deque>
#include <filesystem>
#include <memory>
#include <string>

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

// Replays one script of answers; every provider the service creates shares it.
class ReplayProvider : public agent_runtime::Provider {
 public:
  explicit ReplayProvider(std::shared_ptr<std::deque<AssistantMessage>> script)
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

class SegmentTurnServiceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-segment-" + std::to_string(getpid()));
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

TEST_F(SegmentTurnServiceTest, ASegmentProfileRunCompletesAndPersistsLikeTheDefault) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::deque<AssistantMessage>>();
  script->push_back(Text("first answer"));
  script->push_back(Text("second answer"));
  std::atomic<int> providers_created{0};
  service.SetProviderFactory([script, &providers_created](agent_runtime::Api) {
    ++providers_created;
    return std::unique_ptr<agent_runtime::Provider>(new ReplayProvider(script));
  });

  TurnRequest first = Request("hello");
  first.segment_profile = true;
  const RunOutcome one = service.Run(first, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(one.status, protocol::ExecStatus::kSucceeded);
  EXPECT_EQ(one.answer, "first answer");
  // The main provider and the segment profile's own provider.
  EXPECT_EQ(providers_created.load(), 2);

  TurnRequest second = Request("again");
  second.session_id = one.ids.session_id;
  second.segment_profile = true;
  const RunOutcome two = service.Run(second, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(two.status, protocol::ExecStatus::kSucceeded);
  EXPECT_EQ(two.answer, "second answer");

  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(one.ids.session_id, loaded, error)) << error;
  EXPECT_EQ(store_->LoadLedger(loaded, error).size(), 4u);
}

TEST_F(SegmentTurnServiceTest, WithoutTheProfileOnlyTheMainProviderIsCreated) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::deque<AssistantMessage>>();
  script->push_back(Text("plain"));
  std::atomic<int> providers_created{0};
  service.SetProviderFactory([script, &providers_created](agent_runtime::Api) {
    ++providers_created;
    return std::unique_ptr<agent_runtime::Provider>(new ReplayProvider(script));
  });
  const RunOutcome outcome = service.Run(Request("hello"), agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kSucceeded);
  EXPECT_EQ(providers_created.load(), 1);
}

TEST_F(SegmentTurnServiceTest, ATooLongRequestIsRebuiltWithoutAModelCallAndSentAgain) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::deque<AssistantMessage>>();
  AssistantMessage too_long;
  too_long.stop_reason = StopReason::kError;
  too_long.error_message = "prompt is too long: 250000 tokens > 200000 maximum";
  too_long.http_status = 400;
  script->push_back(too_long);
  script->push_back(Text("answer"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ReplayProvider(script));
  });

  TurnRequest request = Request("hello");
  request.segment_profile = true;
  const RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kSucceeded);
  EXPECT_EQ(outcome.answer, "answer");
  // The rebuild made no model call: the only remaining script entry was the repeated request.
  EXPECT_TRUE(script->empty());

  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(outcome.ids.session_id, loaded, error)) << error;
  // The rebuilt segment header, the prompt and the answer.
  EXPECT_EQ(store_->LoadLedger(loaded, error).size(), 3u);
}

}  // namespace
}  // namespace mcode::app
