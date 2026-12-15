#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "acp/server.h"
#include "config/config.h"
#include "config/data_dir.h"
#include "local-runtime-v2/session_store.h"

namespace mcode::acp {
namespace fs = std::filesystem;

namespace {

using agent_runtime::AssistantMessage;
using agent_runtime::StopReason;
using agent_runtime::TextBlock;

AssistantMessage Reply(const std::string& text) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  message.stop_reason = StopReason::kStop;
  return message;
}

// Model replies from one shared script. Each call records the last user
// message it was given, and can be made slow to keep a Turn running.
class ScriptedAcpProvider : public agent_runtime::Provider {
 public:
  ScriptedAcpProvider(std::shared_ptr<std::deque<AssistantMessage>> script,
                      std::shared_ptr<std::vector<std::string>> user_texts,
                      std::chrono::milliseconds delay)
      : script_(std::move(script)), user_texts_(std::move(user_texts)), delay_(delay) {}

  AssistantMessage Stream(const agent_runtime::ModelConfig&,
                          const agent_runtime::Context& context,
                          const agent_runtime::StreamCallbacks& callbacks) override {
    std::string last_user;
    for (const agent_runtime::Message& message : context.messages) {
      if (const auto* user = std::get_if<agent_runtime::UserMessage>(&message)) {
        last_user = user->text;
      }
    }
    user_texts_->push_back(last_user);
    if (delay_.count() > 0) std::this_thread::sleep_for(delay_);
    AssistantMessage reply = script_->empty() ? Reply("") : script_->front();
    if (!script_->empty()) script_->pop_front();
    if (callbacks.on_text_delta) {
      const std::string text = agent_runtime::TextOf(reply);
      if (!text.empty()) callbacks.on_text_delta(text);
    }
    return reply;
  }

 private:
  std::shared_ptr<std::deque<AssistantMessage>> script_;
  std::shared_ptr<std::vector<std::string>> user_texts_;
  std::chrono::milliseconds delay_;
};

class AcpServerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-acp-" + std::to_string(getpid()));
    fs::remove_all(root_);
    fs::create_directories(root_ / "workspace");
    config_ = config::DefaultConfig();
    config_.providers["minimax"].api_key.clear();
    config_.providers["minimax"].api_key_env = "MCODE_ACP_MISSING_KEY";
    store_ = std::make_unique<app::SessionStore>(config::ResolveRuntimePaths(root_ / "data"));
    unsetenv("MCODE_ACP_MISSING_KEY");
  }

  // Makes every Turn of the Servers in this test answer from `texts`, in order.
  void UseScriptedReplies(const std::vector<std::string>& texts,
                          std::chrono::milliseconds delay = std::chrono::milliseconds(0)) {
    replies_ = std::make_shared<std::deque<AssistantMessage>>();
    for (const std::string& text : texts) replies_->push_back(Reply(text));
    user_texts_ = std::make_shared<std::vector<std::string>>();
    reply_delay_ = delay;
    config_.providers["minimax"].api_key = "test-key";
  }

  void ApplyScriptedReplies(ServerOptions& options) const {
    if (!replies_) return;
    auto script = replies_;
    auto texts = user_texts_;
    const std::chrono::milliseconds delay = reply_delay_;
    options.provider_factory = [script, texts, delay](agent_runtime::Api) {
      return std::unique_ptr<agent_runtime::Provider>(
          new ScriptedAcpProvider(script, texts, delay));
    };
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  // Feeds `requests` (JSON strings, one per line) and returns the parsed output.
  std::vector<nlohmann::json> Serve(const std::vector<std::string>& requests,
                                    bool goals_enabled = true,
                                    const std::string& explicit_profile = "") {
    std::stringstream input;
    for (const std::string& request : requests) input << request << "\n";
    std::stringstream output;
    std::stringstream err;
    ServerOptions options;
    options.version = "1.2.3";
    options.goals_enabled = goals_enabled;
    options.explicit_profile = explicit_profile;
    if (!explicit_profile.empty()) options.profile_label = explicit_profile;
    ApplyScriptedReplies(options);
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

  static std::vector<nlohmann::json> Notifications(const std::vector<nlohmann::json>& messages,
                                                   const std::string& method) {
    std::vector<nlohmann::json> out;
    for (const nlohmann::json& message : messages) {
      if (message.value("method", std::string()) == method) out.push_back(message);
    }
    return out;
  }

  // Extracts the sessionId of `session/new` (request id `request_id`).
  std::string NewSession(const std::string& cwd, int request_id = 1) {
    const std::vector<nlohmann::json> messages = Serve(
        {"{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(request_id) +
         ",\"method\":\"session/new\",\"params\":{\"cwd\":\"" + cwd + "\"}}"});
    const nlohmann::json response = Response(messages, request_id);
    if (!response.contains("result")) return "";
    return response["result"].value("sessionId", std::string());
  }

  fs::path root_;
  config::Config config_;
  std::unique_ptr<app::SessionStore> store_;
  std::shared_ptr<std::deque<AssistantMessage>> replies_;
  std::shared_ptr<std::vector<std::string>> user_texts_;
  std::chrono::milliseconds reply_delay_{0};
};

TEST_F(AcpServerTest, ParseErrorRespondsWithNullIdAndNotificationGetsNoReply) {
  const std::vector<nlohmann::json> messages =
      Serve({"not-json", R"({"jsonrpc":"2.0","method":"notifications/initialized","params":{}})"});

  ASSERT_EQ(messages.size(), 1u) << nlohmann::json(messages).dump();
  ASSERT_TRUE(messages[0].contains("id"));
  EXPECT_TRUE(messages[0]["id"].is_null());
  ASSERT_TRUE(messages[0].contains("error"));
  EXPECT_EQ(messages[0]["error"]["code"], kParseError);
}

TEST_F(AcpServerTest, InitializeAdvertisesTheAgentInfoAndCapabilities) {
  const std::vector<nlohmann::json> messages =
      Serve({R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1,"clientCapabilities":{"auth":{"terminal":true}}}})"});
  const nlohmann::json response = Response(messages, 1);
  ASSERT_FALSE(response.is_null());
  ASSERT_TRUE(response.contains("result")) << response.dump();
  const nlohmann::json& result = response["result"];
  EXPECT_EQ(result["protocolVersion"], 1);
  EXPECT_TRUE(result["agentCapabilities"]["loadSession"].get<bool>());
  EXPECT_EQ(result["agentInfo"]["name"], "minimax-code");
  EXPECT_EQ(result["agentInfo"]["version"], "1.2.3");
  EXPECT_EQ(result["_meta"]["minimax-code/profile"], "default");
  ASSERT_TRUE(result.contains("authMethods"));
  EXPECT_EQ(result["authMethods"][0]["id"], "minimax-code-login");
}

TEST_F(AcpServerTest, SessionNewCreatesASessionOnDisk) {
  const std::string cwd = (root_ / "workspace").string();
  const std::vector<nlohmann::json> messages = Serve(
      {R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})",
       R"({"jsonrpc":"2.0","id":2,"method":"session/new","params":{"cwd":")" + cwd + R"("}})"});
  const nlohmann::json response = Response(messages, 2);
  ASSERT_TRUE(response.contains("result")) << response.dump();
  const nlohmann::json& result = response["result"];
  const std::string session_id = result["sessionId"].get<std::string>();
  EXPECT_FALSE(session_id.empty());
  EXPECT_EQ(result["modes"]["currentModeId"], "default");
  // Plan Mode is not offered headless: only the default mode is listed.
  EXPECT_EQ(result["modes"]["availableModes"].size(), 1u);
  EXPECT_EQ(result["configOptions"][0]["id"], "permission-mode");

  protocol::SessionMetadata metadata;
  std::string error;
  ASSERT_TRUE(store_->Load(session_id, metadata, error)) << error;
  EXPECT_EQ(metadata.workspace_dir, cwd);
}

TEST_F(AcpServerTest, SessionListReportsTheCreatedSession) {
  const std::string cwd = (root_ / "workspace").string();
  const std::vector<nlohmann::json> messages = Serve(
      {R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")" + cwd + R"("}})",
       R"({"jsonrpc":"2.0","id":2,"method":"session/list","params":{}})"});
  const nlohmann::json response = Response(messages, 2);
  ASSERT_TRUE(response.contains("result")) << response.dump();
  ASSERT_EQ(response["result"]["sessions"].size(), 1u);
  EXPECT_EQ(response["result"]["sessions"][0]["cwd"], cwd);
}

TEST_F(AcpServerTest, SessionCloseReportsResourceNotFoundAfterAttachmentIsClosed) {
  const std::string cwd = (root_ / "workspace").string();
  ServerOptions options;
  options.version = "1.2.3";
  Server server(config_, *store_, options);
  auto run = [&server](const std::string& request) {
    std::stringstream input(request + "\n");
    std::stringstream output;
    server.Serve(input, output, nullptr);
    std::vector<nlohmann::json> messages;
    std::string line;
    while (std::getline(output, line)) {
      nlohmann::json value = nlohmann::json::parse(line, nullptr, false);
      if (!value.is_discarded()) messages.push_back(std::move(value));
    }
    return messages;
  };

  const nlohmann::json created = Response(
      run(R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")" +
          cwd + R"("}})"),
      1);
  ASSERT_TRUE(created.contains("result")) << created.dump();
  const std::string session_id = created["result"]["sessionId"].get<std::string>();
  const std::string close =
      R"({"jsonrpc":"2.0","id":2,"method":"session/close","params":{"sessionId":")" +
      session_id + R"("}})";
  const nlohmann::json closed = Response(run(close), 2);
  ASSERT_TRUE(closed.contains("result")) << closed.dump();

  const std::string close_again =
      R"({"jsonrpc":"2.0","id":3,"method":"session/close","params":{"sessionId":")" +
      session_id + R"("}})";
  const nlohmann::json missing = Response(run(close_again), 3);
  ASSERT_TRUE(missing.contains("error")) << missing.dump();
  EXPECT_EQ(missing["error"]["code"], kResourceNotFound);
}

TEST_F(AcpServerTest, SetModeOnlyAcceptsTheDefaultModeHeadless) {
  const std::string session_id = NewSession((root_ / "workspace").string());
  ASSERT_FALSE(session_id.empty());

  // Plan Mode is not offered headless, so selecting it is refused.
  const std::string plan =
      R"({"jsonrpc":"2.0","id":2,"method":"session/set_mode","params":{"sessionId":")" +
      session_id + R"(","modeId":"plan"}})";
  const nlohmann::json refused = Response(Serve({plan}), 2);
  ASSERT_TRUE(refused.contains("error")) << refused.dump();
  EXPECT_EQ(refused["error"]["code"], kInvalidParams);

  // Re-selecting the default mode is accepted and announced to the client.
  const std::string fallback =
      R"({"jsonrpc":"2.0","id":3,"method":"session/set_mode","params":{"sessionId":")" +
      session_id + R"(","modeId":"default"}})";
  const std::vector<nlohmann::json> replay = Serve({fallback});
  const nlohmann::json response = Response(replay, 3);
  ASSERT_TRUE(response.contains("result")) << response.dump();
  EXPECT_EQ(response["result"]["modes"]["currentModeId"], "default");
  const std::vector<nlohmann::json> updates = Notifications(replay, "session/update");
  ASSERT_FALSE(updates.empty());
  EXPECT_EQ(updates.back()["params"]["update"]["currentModeId"], "default");
}

TEST_F(AcpServerTest, UnknownMethodIsMethodNotFound) {
  const std::vector<nlohmann::json> messages =
      Serve({R"({"jsonrpc":"2.0","id":1,"method":"session/bogus","params":{}})"});
  const nlohmann::json response = Response(messages, 1);
  ASSERT_TRUE(response.contains("error")) << response.dump();
  EXPECT_EQ(response["error"]["code"], kMethodNotFound);
}

TEST_F(AcpServerTest, PromptRuntimeFailureRespondsWithInternalError) {
  const std::string cwd = (root_ / "workspace").string();
  const std::vector<nlohmann::json> messages = Serve(
      {R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")" + cwd + R"("}})"});
  const nlohmann::json created = Response(messages, 1);
  ASSERT_TRUE(created.contains("result")) << created.dump();
  const std::string session_id = created["result"]["sessionId"].get<std::string>();

  const std::vector<nlohmann::json> replay = Serve(
      {R"({"jsonrpc":"2.0","id":1,"method":"session/load","params":{"sessionId":")" +
       session_id + R"("}})",
       R"({"jsonrpc":"2.0","id":2,"method":"session/prompt","params":{"sessionId":")" +
       session_id + R"(","prompt":[{"type":"text","text":"hi"}]}})"});
  const nlohmann::json response = Response(replay, 2);
  ASSERT_TRUE(response.contains("error")) << response.dump();
  EXPECT_EQ(response["error"]["code"], kInternalError);
  EXPECT_NE(response["error"]["message"].get<std::string>().find(
                "MiniMax Code Runtime failed"),
            std::string::npos);
  EXPECT_FALSE(response.contains("result"));
}

TEST_F(AcpServerTest, InitializeAdvertisesTheExtensionSurface) {
  const std::string init =
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1}})";
  const nlohmann::json enabled = Response(Serve({init}), 1)["result"]["_meta"]["minimax-code/extensions"];
  EXPECT_EQ(enabled["version"], 1);
  const std::vector<std::string> methods =
      enabled["methods"].get<std::vector<std::string>>();
  EXPECT_EQ(methods.size(), 17u);
  EXPECT_EQ(methods.front(), "session/activate");
  // Goal methods sit between queue/steer and delegation/get, as in code-acp.
  EXPECT_EQ(methods[9], "mcode/session/goal/get");
  EXPECT_EQ(methods[13], "mcode/session/delegation/get");
  const std::vector<std::string> notifications =
      enabled["notifications"].get<std::vector<std::string>>();
  EXPECT_EQ(notifications[2], "mcode/session/goal_update");

  const nlohmann::json disabled =
      Response(Serve({init}, false), 1)["result"]["_meta"]["minimax-code/extensions"];
  EXPECT_EQ(disabled["methods"].get<std::vector<std::string>>().size(), 13u);
  EXPECT_EQ(disabled["notifications"].get<std::vector<std::string>>().size(), 3u);
}

TEST_F(AcpServerTest, ActivateNotifiesOnlyWhenTheClientOptedIn) {
  const std::string cwd = (root_ / "workspace").string();
  const std::string session_id = NewSession(cwd);
  ASSERT_FALSE(session_id.empty());

  const std::string activate = R"({"jsonrpc":"2.0","id":2,"method":"mcode/session/activate","params":{"sessionId":")" + session_id + R"("}})";
  const std::vector<nlohmann::json> plain = Serve({activate});
  EXPECT_TRUE(Response(plain, 2).contains("result"));
  EXPECT_TRUE(Notifications(plain, "mcode/session/current_session_update").empty());

  const std::string init =
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"clientCapabilities":{"_meta":{"minimax-code/extensions":{"version":1,"notifications":true}}}}})";
  const std::vector<nlohmann::json> opted_in = Serve({init, activate});
  const std::vector<nlohmann::json> updates =
      Notifications(opted_in, "mcode/session/current_session_update");
  ASSERT_EQ(updates.size(), 1u);
  EXPECT_EQ(updates[0]["params"]["sessionId"], session_id);
}

TEST_F(AcpServerTest, QueueRoundTripsAndNotifies) {
  const std::string cwd = (root_ / "workspace").string();
  const std::string session_id = NewSession(cwd);
  ASSERT_FALSE(session_id.empty());

  const std::string init =
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"clientCapabilities":{"_meta":{"minimax-code/extensions":true}}}})";
  const std::string enqueue =
      R"({"jsonrpc":"2.0","id":2,"method":"mcode/session/queue/enqueue","params":{"sessionId":")" +
      session_id + R"(","text":"first"}})";
  const std::vector<nlohmann::json> enqueued = Serve({init, enqueue});
  const nlohmann::json item = Response(enqueued, 2);
  ASSERT_TRUE(item.contains("result")) << item.dump();
  const std::string item_id = item["result"]["itemId"].get<std::string>();
  EXPECT_EQ(item["result"]["content"], "first");
  EXPECT_EQ(item["result"]["status"], "queued");
  EXPECT_EQ(Notifications(enqueued, "mcode/session/queue_update").size(), 1u);

  const std::string list =
      R"({"jsonrpc":"2.0","id":3,"method":"mcode/session/queue/list","params":{"sessionId":")" +
      session_id + R"("}})";
  const std::string update =
      R"({"jsonrpc":"2.0","id":4,"method":"mcode/session/queue/update","params":{"sessionId":")" +
      session_id + R"(","itemId":")" + item_id + R"(","text":"second"}})";
  const std::string remove =
      R"({"jsonrpc":"2.0","id":5,"method":"mcode/session/queue/delete","params":{"sessionId":")" +
      session_id + R"(","itemId":")" + item_id + R"("}})";
  const std::vector<nlohmann::json> round = Serve({list, update, remove});
  EXPECT_EQ(Response(round, 3)["result"]["items"].size(), 1u);
  EXPECT_EQ(Response(round, 4)["result"]["item"]["content"], "second");
  EXPECT_EQ(Response(round, 5)["result"]["item"]["itemId"], item_id);

  const std::vector<nlohmann::json> after = Serve({list});
  EXPECT_TRUE(Response(after, 3)["result"]["items"].empty());

  // An unknown item answers with a null item, not an error.
  const std::string missing =
      R"({"jsonrpc":"2.0","id":7,"method":"mcode/session/queue/delete","params":{"sessionId":")" +
      session_id + R"(","itemId":"nope"}})";
  const nlohmann::json response = Response(Serve({missing}), 7);
  ASSERT_TRUE(response.contains("result")) << response.dump();
  EXPECT_TRUE(response["result"]["item"].is_null());
}

TEST_F(AcpServerTest, SteerRequiresAnActivePromptTurn) {
  const std::string cwd = (root_ / "workspace").string();
  const std::string session_id = NewSession(cwd);
  ASSERT_FALSE(session_id.empty());
  const std::string steer =
      R"({"jsonrpc":"2.0","id":2,"method":"mcode/session/steer","params":{"sessionId":")" +
      session_id + R"(","text":"go left"}})";
  const nlohmann::json response = Response(Serve({steer}), 2);
  ASSERT_TRUE(response.contains("error")) << response.dump();
  EXPECT_EQ(response["error"]["code"], kInvalidParams);
  EXPECT_NE(response["error"]["message"].get<std::string>().find(
                "Steering requires an admitted, active ACP prompt Turn"),
            std::string::npos);
}

TEST_F(AcpServerTest, GoalExtensionsFollowTheStatusMachine) {
  const std::string cwd = (root_ / "workspace").string();
  const std::string session_id = NewSession(cwd);
  ASSERT_FALSE(session_id.empty());

  const std::string create =
      R"({"jsonrpc":"2.0","id":2,"method":"mcode/session/goal/create","params":{"sessionId":")" +
      session_id + R"(","objective":"ship the port","tokenBudget":100}})";
  const nlohmann::json created = Response(Serve({create}), 2);
  ASSERT_TRUE(created.contains("result")) << created.dump();
  EXPECT_EQ(created["result"]["goal"]["status"], "active");
  EXPECT_EQ(created["result"]["goal"]["tokenBudget"], 100);

  const std::string pause =
      R"({"jsonrpc":"2.0","id":3,"method":"mcode/session/goal/patch","params":{"sessionId":")" +
      session_id + R"(","status":"paused"}})";
  EXPECT_EQ(Response(Serve({pause}), 3)["result"]["goal"]["status"], "paused");

  const std::string resume =
      R"({"jsonrpc":"2.0","id":4,"method":"mcode/session/goal/patch","params":{"sessionId":")" +
      session_id + R"(","status":"active"}})";
  EXPECT_EQ(Response(Serve({resume}), 4)["result"]["goal"]["status"], "active");

  const std::string empty_patch =
      R"({"jsonrpc":"2.0","id":5,"method":"mcode/session/goal/patch","params":{"sessionId":")" +
      session_id + R"("}})";
  const nlohmann::json rejected = Response(Serve({empty_patch}), 5);
  ASSERT_TRUE(rejected.contains("error"));
  EXPECT_EQ(rejected["error"]["code"], kInvalidParams);

  const std::string budget_status =
      R"({"jsonrpc":"2.0","id":6,"method":"mcode/session/goal/patch","params":{"sessionId":")" +
      session_id + R"(","status":"budget_limited"}})";
  EXPECT_EQ(Response(Serve({budget_status}), 6)["error"]["code"], kInvalidParams);

  const std::string clear =
      R"({"jsonrpc":"2.0","id":7,"method":"mcode/session/goal/clear","params":{"sessionId":")" +
      session_id + R"("}})";
  EXPECT_TRUE(Response(Serve({clear}), 7)["result"]["cleared"].get<bool>());

  const std::string get =
      R"({"jsonrpc":"2.0","id":8,"method":"mcode/session/goal/get","params":{"sessionId":")" +
      session_id + R"("}})";
  EXPECT_TRUE(Response(Serve({get}), 8)["result"]["goal"].is_null());
}

TEST_F(AcpServerTest, GoalExtensionsAreRejectedWhenDisabled) {
  const std::string cwd = (root_ / "workspace").string();
  const std::string session_id = NewSession(cwd);
  const std::string get =
      R"({"jsonrpc":"2.0","id":2,"method":"mcode/session/goal/get","params":{"sessionId":")" +
      session_id + R"("}})";
  const nlohmann::json response = Response(Serve({get}, false), 2);
  ASSERT_TRUE(response.contains("error")) << response.dump();
  EXPECT_NE(response["error"]["message"].get<std::string>().find("disabled"), std::string::npos);
}

TEST_F(AcpServerTest, DelegationReportsNoMembersForALocalSession) {
  const std::string cwd = (root_ / "workspace").string();
  const std::string session_id = NewSession(cwd);
  const std::string get =
      R"({"jsonrpc":"2.0","id":2,"method":"mcode/session/delegation/get","params":{"sessionId":")" +
      session_id + R"("}})";
  const nlohmann::json response = Response(Serve({get}), 2);
  ASSERT_TRUE(response.contains("result")) << response.dump();
  EXPECT_EQ(response["result"]["snapshot"]["rootSessionId"], session_id);
  EXPECT_TRUE(response["result"]["snapshot"]["members"].empty());

  // A field the method does not read fails instead of being ignored.
  const std::string extra =
      R"({"jsonrpc":"2.0","id":3,"method":"mcode/session/delegation/get","params":{"sessionId":")" +
      session_id + R"(","targetSessionId":"x"}})";
  EXPECT_EQ(Response(Serve({extra}), 3)["error"]["code"], kInvalidParams);

  const std::string transcript =
      R"({"jsonrpc":"2.0","id":4,"method":"mcode/session/delegation/transcript","params":{"sessionId":")" +
      session_id + R"(","targetSessionId":"other"}})";
  const nlohmann::json missing = Response(Serve({transcript}), 4);
  ASSERT_TRUE(missing.contains("error")) << missing.dump();
  EXPECT_EQ(missing["error"]["code"], kInvalidParams);
}

TEST_F(AcpServerTest, ForkCopiesTheLedgerIntoABranch) {
  const std::string cwd = (root_ / "workspace").string();
  const std::string session_id = NewSession(cwd);
  ASSERT_FALSE(session_id.empty());

  protocol::SessionMetadata source;
  std::string error;
  ASSERT_TRUE(store_->Load(session_id, source, error)) << error;
  std::vector<agent_runtime::Message> history{
      agent_runtime::UserMessage{"hello", 1},
      agent_runtime::AssistantMessage{}};
  std::get<1>(history[1]).content.push_back(agent_runtime::TextBlock{"hi"});
  ASSERT_TRUE(store_->AppendLedger(source, history, error)) << error;

  const std::string fork =
      R"({"jsonrpc":"2.0","id":2,"method":"session/fork","params":{"sessionId":")" + session_id +
      R"("}})";
  const nlohmann::json response = Response(Serve({fork}), 2);
  ASSERT_TRUE(response.contains("result")) << response.dump();
  const std::string fork_id = response["result"]["sessionId"].get<std::string>();
  EXPECT_NE(fork_id, session_id);

  protocol::SessionMetadata forked;
  ASSERT_TRUE(store_->Load(fork_id, forked, error)) << error;
  EXPECT_EQ(forked.type, protocol::SessionTypeView::kBranch);
  EXPECT_EQ(forked.parent_session_id, std::string());
  const std::vector<agent_runtime::Message> copied = store_->LoadLedger(forked, error);
  EXPECT_EQ(copied.size(), 2u);

  // additionalDirectories is rejected, not ignored.
  const std::string extra =
      R"({"jsonrpc":"2.0","id":3,"method":"session/fork","params":{"sessionId":")" + session_id +
      R"(","additionalDirectories":["/tmp"]}})";
  EXPECT_EQ(Response(Serve({extra}), 3)["error"]["code"], kInvalidParams);
}

TEST_F(AcpServerTest, HistoryReadFailuresReturnRpcErrorsAcrossSessionEndpoints) {
  const std::string cwd = (root_ / "workspace").string();
  protocol::SessionMetadata source;
  source.session_id = "history-error-root";
  source.workspace_dir = cwd;
  source.kind = protocol::SessionKind::kConversation;
  source.created_at_ms = agent_runtime::NowMillis();
  source.updated_at_ms = source.created_at_ms;
  std::string error;
  ASSERT_TRUE(store_->Create(source, error)) << error;
  agent_runtime::AssistantMessage reply;
  reply.content.push_back(agent_runtime::TextBlock{"settled reply"});
  ASSERT_TRUE(store_->AppendLedger(
      source, {agent_runtime::UserMessage{"question", 1}, reply}, error)) << error;
  {
    std::ofstream out(store_->PathsFor(source).ledger, std::ios::app | std::ios::binary);
    ASSERT_TRUE(out);
    out << "not JSON\n";
  }

  protocol::SessionMetadata child = source;
  child.session_id = "history-error-child";
  child.parent_session_id = source.session_id;
  child.type = protocol::SessionTypeView::kBranch;
  child.created_at_ms += 1;
  child.updated_at_ms = child.created_at_ms;
  ASSERT_TRUE(store_->Create(child, error)) << error;
  ASSERT_TRUE(store_->AppendLedger(child, {agent_runtime::UserMessage{"child message", 2}}, error))
      << error;
  {
    std::ofstream out(store_->PathsFor(child).ledger, std::ios::app | std::ios::binary);
    ASSERT_TRUE(out);
    out << "not JSON\n";
  }

  auto expect_history_error = [this](const std::string& request, int id) {
    const nlohmann::json response = Response(Serve({request}), id);
    ASSERT_TRUE(response.contains("error")) << response.dump();
    EXPECT_EQ(response["error"]["code"], kInternalError) << response.dump();
    EXPECT_NE(response["error"]["message"].get<std::string>().find("malformed JSON"),
              std::string::npos)
        << response.dump();
  };
  expect_history_error(
      R"({"jsonrpc":"2.0","id":1,"method":"session/load","params":{"sessionId":"history-error-root"}})",
      1);
  expect_history_error(
      R"({"jsonrpc":"2.0","id":2,"method":"session/fork","params":{"sessionId":"history-error-root"}})",
      2);
  expect_history_error(
      R"({"jsonrpc":"2.0","id":3,"method":"mcode/session/btw","params":{"sessionId":"history-error-root","question":"follow up"}})",
      3);
  expect_history_error(
      R"({"jsonrpc":"2.0","id":4,"method":"mcode/session/delegation/transcript","params":{"sessionId":"history-error-root","targetSessionId":"history-error-child"}})",
      4);
}

TEST_F(AcpServerTest, SideQuestionNeedsASettledReply) {
  const std::string cwd = (root_ / "workspace").string();
  const std::string session_id = NewSession(cwd);
  const std::string btw =
      R"({"jsonrpc":"2.0","id":2,"method":"mcode/session/btw","params":{"sessionId":")" +
      session_id + R"(","question":"what changed?"}})";
  const nlohmann::json response = Response(Serve({btw}), 2);
  ASSERT_TRUE(response.contains("error")) << response.dump();
  EXPECT_EQ(response["error"]["code"], kInvalidParams);
  EXPECT_NE(response["error"]["message"].get<std::string>().find("no settled reply"),
            std::string::npos);
}

TEST_F(AcpServerTest, ThreadGoalConfigDisablesTheExtensions) {
  {
    std::ofstream out(root_ / "config.yaml");
    out << "model: minimax/MiniMax-M3\nthreadGoal: false  # off\n";
  }
  EXPECT_FALSE(ReadThreadGoalEnabled(root_));
  {
    std::ofstream out(root_ / "config.yaml");
    out << "threadGoal: true\n";
  }
  EXPECT_TRUE(ReadThreadGoalEnabled(root_));
  { std::ofstream out(root_ / "config.yaml"); }
  EXPECT_TRUE(ReadThreadGoalEnabled(root_));
}

// Mirrors `^\s*threadGoal\s*:\s*false\s*(?:#.*)?$` (multiline) from code-acp.
TEST_F(AcpServerTest, ThreadGoalMatchesOnlyAnUncommentedKeyAtLineStart) {
  auto enabled_for = [this](const std::string& text) {
    {
      std::ofstream out(root_ / "config.yaml", std::ios::binary);
      out << text;
    }
    return ReadThreadGoalEnabled(root_);
  };

  // A commented-out key is not a setting.
  EXPECT_TRUE(enabled_for("# threadGoal: false\n"));
  EXPECT_TRUE(enabled_for("  # threadGoal: false\n"));
  // The key must start its line: a substring elsewhere does not count.
  EXPECT_TRUE(enabled_for("note: threadGoal: false\n"));
  EXPECT_TRUE(enabled_for("myThreadGoal: false\n"));
  // The value must be exactly false.
  EXPECT_TRUE(enabled_for("threadGoal: falsey\n"));
  EXPECT_TRUE(enabled_for("threadGoal: false_x\n"));

  // An active line disables the goal extensions, indented or not.
  EXPECT_FALSE(enabled_for("threadGoal: false\n"));
  EXPECT_FALSE(enabled_for("features:\n  threadGoal:false\n"));
  EXPECT_FALSE(enabled_for("threadGoal:   false   \n"));
  // A trailing comment still leaves the setting active.
  EXPECT_FALSE(enabled_for("threadGoal: false # off\n"));
  EXPECT_FALSE(enabled_for("threadGoal: false#off\n"));
  // CRLF line endings.
  EXPECT_FALSE(enabled_for("model: x\r\nthreadGoal: false\r\n"));
  // A commented line does not hide an active one further down.
  EXPECT_FALSE(enabled_for("# threadGoal: true\nthreadGoal: false\n"));
}

// Terminal auth carries `--profile <name>` only for an explicit profile
// (packages/code-acp `buildBootstrapInitializeResponse`).
TEST_F(AcpServerTest, InitializeAddsTheExplicitProfileToTerminalAuth) {
  const std::string init =
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"clientCapabilities":{"auth":{"terminal":true}}}})";
  const nlohmann::json plain = Response(Serve({init}), 1)["result"];
  ASSERT_TRUE(plain.contains("authMethods")) << plain.dump();
  EXPECT_EQ(plain["authMethods"][0]["args"], nlohmann::json({"login", "--region", "cn"}));
  EXPECT_EQ(plain["authMethods"][1]["args"], nlohmann::json({"login", "--region", "global"}));
  EXPECT_EQ(plain["authMethods"][2]["name"], "Use a MiniMax API key (Mainland China)");
  EXPECT_EQ(plain["authMethods"][3]["name"], "Use a MiniMax API key (Global)");
  EXPECT_EQ(plain["authMethods"][2]["vars"][0]["secret"], true);

  const nlohmann::json work = Response(Serve({init}, true, "work"), 1)["result"];
  EXPECT_EQ(work["authMethods"][0]["args"],
            nlohmann::json({"login", "--region", "cn", "--profile", "work"}));
  EXPECT_EQ(work["authMethods"][1]["args"],
            nlohmann::json({"login", "--region", "global", "--profile", "work"}));
  // env_var methods never take the profile argument.
  EXPECT_EQ(work["authMethods"][2]["vars"], plain["authMethods"][2]["vars"]);
  EXPECT_EQ(work["_meta"]["minimax-code/profile"], "work");
}

TEST_F(AcpServerTest, InitializeAdvertisesPromptQueueingAndSideQuestions) {
  const nlohmann::json result =
      Response(Serve({R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})"}), 1)["result"];
  EXPECT_EQ(result["_meta"]["promptQueueing"]["supported"], true);
  EXPECT_EQ(result["_meta"]["sideQuestion"]["supported"], true);
  // No terminal auth unless the client asks for it.
  EXPECT_FALSE(result.contains("authMethods"));
}

TEST_F(AcpServerTest, SessionNewRejectsBadMcpServersAndCreatesNothing) {
  const std::string cwd = (root_ / "workspace").string();
  const std::string unsupported =
      R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")" + cwd +
      R"(","mcpServers":[{"name":"a","type":"ws","url":"ws://x"}]}})";
  const nlohmann::json refused = Response(Serve({unsupported}), 1);
  ASSERT_TRUE(refused.contains("error")) << refused.dump();
  EXPECT_EQ(refused["error"]["code"], kInvalidParams);
  EXPECT_NE(refused["error"]["message"].get<std::string>().find("Unsupported client MCP transport: ws"),
            std::string::npos);

  const std::string duplicate =
      R"({"jsonrpc":"2.0","id":2,"method":"session/new","params":{"cwd":")" + cwd +
      R"(","mcpServers":[{"name":"a","command":"x"},{"name":"a","command":"y"}]}})";
  const nlohmann::json repeated = Response(Serve({duplicate}), 2);
  ASSERT_TRUE(repeated.contains("error")) << repeated.dump();
  EXPECT_EQ(repeated["error"]["code"], kInvalidParams);

  // A refused session/new leaves no Session on disk.
  std::string error;
  EXPECT_TRUE(store_->List(0, error).empty());
}

// A stdio server that cannot start is reported on the Turn; an HTTP server is
// refused as a transport this build does not run. Both reach the Turn only
// because the Session was created with them in this process.
TEST_F(AcpServerTest, SessionMcpServersReachTheTurnOfTheirSession) {
  UseScriptedReplies({"ok"});
  const std::string cwd = (root_ / "workspace").string();
  const std::string create =
      R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")" + cwd +
      R"(","mcpServers":[{"name":"fake","command":"/nonexistent/mcp-server-binary","args":[]},{"name":"remote","type":"http","url":"http://127.0.0.1:9/mcp","headers":[]}]}})";

  // One Server for both calls: the Session's client servers live in memory.
  ServerOptions options;
  options.version = "1.2.3";
  ApplyScriptedReplies(options);
  Server server(config_, *store_, options);
  auto run = [&server](const std::string& request) {
    std::stringstream input(request + "\n");
    std::stringstream output;
    server.Serve(input, output, nullptr);
    std::vector<nlohmann::json> messages;
    std::string line;
    while (std::getline(output, line)) {
      nlohmann::json value = nlohmann::json::parse(line, nullptr, false);
      if (!value.is_discarded()) messages.push_back(std::move(value));
    }
    return messages;
  };
  const std::string session_id =
      Response(run(create), 1)["result"]["sessionId"].get<std::string>();
  const std::vector<nlohmann::json> replay = run(
      R"({"jsonrpc":"2.0","id":2,"method":"session/prompt","params":{"sessionId":")" + session_id +
      R"(","prompt":[{"type":"text","text":"hi"}]}})");
  ASSERT_TRUE(Response(replay, 2).contains("result")) << Response(replay, 2).dump();
  std::string warnings;
  for (const nlohmann::json& note : Notifications(replay, "session/update")) {
    const nlohmann::json& update = note["params"]["update"];
    if (update.value("sessionUpdate", std::string()) == "agent_message_chunk") {
      warnings += update["content"].value("text", std::string()) + "\n";
    }
  }
  EXPECT_NE(warnings.find("MCP server \"fake\" failed"), std::string::npos) << warnings;
  EXPECT_NE(warnings.find("MCP server \"remote\" failed: only stdio"), std::string::npos)
      << warnings;
}

// `queue/steer` on an idle Session starts a Turn whose user message is the
// item's content, and the item leaves the queue.
TEST_F(AcpServerTest, QueueSteerOnAnIdleSessionStartsATurn) {
  UseScriptedReplies({"done"});
  const std::string session_id = NewSession((root_ / "workspace").string());
  ASSERT_FALSE(session_id.empty());
  const std::string enqueue =
      R"({"jsonrpc":"2.0","id":2,"method":"mcode/session/queue/enqueue","params":{"sessionId":")" +
      session_id + R"(","text":"do the thing"}})";
  const std::string item_id = Response(Serve({enqueue}), 2)["result"]["itemId"].get<std::string>();

  const std::string steer =
      R"({"jsonrpc":"2.0","id":3,"method":"mcode/session/queue/steer","params":{"sessionId":")" +
      session_id + R"(","itemId":")" + item_id + R"("}})";
  const std::vector<nlohmann::json> steered = Serve({steer});
  const nlohmann::json result = Response(steered, 3);
  ASSERT_TRUE(result.contains("result")) << result.dump();
  EXPECT_EQ(result["result"]["queueItemId"], item_id);
  EXPECT_FALSE(result["result"]["turnId"].get<std::string>().empty());
  // The Turn ran with the queued text as its user message.
  ASSERT_FALSE(user_texts_->empty());
  EXPECT_EQ(user_texts_->back(), "do the thing");
  // The item left the queue once its Turn started.
  EXPECT_TRUE(Response(Serve({R"({"jsonrpc":"2.0","id":4,"method":"mcode/session/queue/list","params":{"sessionId":")" +
                              session_id + R"("}})"}),
                       4)["result"]["items"]
                  .empty());
}

// The request worker is not held by a running prompt: a request sent after
// `session/prompt` is answered while the Turn is still streaming.
TEST_F(AcpServerTest, RequestsAreServedWhileAPromptRuns) {
  UseScriptedReplies({"slow reply"}, std::chrono::milliseconds(400));
  const std::string session_id = NewSession((root_ / "workspace").string());
  ASSERT_FALSE(session_id.empty());
  const std::vector<nlohmann::json> messages = Serve(
      {R"({"jsonrpc":"2.0","id":2,"method":"session/prompt","params":{"sessionId":")" + session_id +
           R"(","prompt":[{"type":"text","text":"hi"}]}})",
       R"({"jsonrpc":"2.0","id":3,"method":"session/list","params":{}})"});
  std::size_t prompt_at = messages.size();
  std::size_t list_at = messages.size();
  for (std::size_t i = 0; i < messages.size(); ++i) {
    if (messages[i].contains("id") && messages[i]["id"] == 2) prompt_at = i;
    if (messages[i].contains("id") && messages[i]["id"] == 3) list_at = i;
  }
  ASSERT_LT(list_at, messages.size());
  ASSERT_LT(prompt_at, messages.size());
  EXPECT_LT(list_at, prompt_at);
  EXPECT_EQ(Response(messages, 2)["result"]["stopReason"], "end_turn");
}

TEST_F(AcpServerTest, QueueSteerNamesAnUnknownItem) {
  const std::string session_id = NewSession((root_ / "workspace").string());
  const std::string steer =
      R"({"jsonrpc":"2.0","id":2,"method":"mcode/session/queue/steer","params":{"sessionId":")" +
      session_id + R"(","itemId":"nope"}})";
  const nlohmann::json response = Response(Serve({steer}), 2);
  ASSERT_TRUE(response.contains("error")) << response.dump();
  EXPECT_EQ(response["error"]["code"], kInvalidParams);
  EXPECT_NE(response["error"]["message"].get<std::string>().find("Unknown queue item"),
            std::string::npos);
}

}  // namespace
}  // namespace mcode::acp
