// Delegation cases of the ACP server: `task` spawns a child Agent whose Turn
// runs through the same server, and `mcode/session/delegation/*` reports, steers
// and stops it (packages/tui/src/acp/extensions.ts).

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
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
using agent_runtime::ToolCallBlock;

AssistantMessage Reply(const std::string& text) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  message.stop_reason = StopReason::kStop;
  return message;
}

// The `task` call a parent Turn makes to spawn one child.
AssistantMessage TaskCall(const std::string& description, const std::string& prompt,
                          const std::string& agent_name, const std::string& model = "") {
  nlohmann::json arguments{{"description", description},
                           {"prompt", prompt},
                           {"agent_name", agent_name}};
  if (!model.empty()) arguments["model"] = model;
  AssistantMessage message;
  message.content.push_back(ToolCallBlock{"t1", "task", arguments});
  message.stop_reason = StopReason::kToolUse;
  return message;
}

// Holds a model call open until the test releases it, so a child can be caught
// while its Turn is still running.
class Gate {
 public:
  void Open() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      open_ = true;
    }
    changed_.notify_all();
  }
  void Wait() {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait_for(lock, std::chrono::seconds(20), [this] { return open_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool open_ = false;
};

// One model call the scripted provider served: the Turn's latest user text and the model
// it was called with ("provider/id").
struct ModelCall {
  std::string prompt;
  std::string model;
};

// A reply that reports `input` + `output` tokens, the total the Turn accounts for.
AssistantMessage WithUsage(AssistantMessage message, std::int64_t input, std::int64_t output) {
  message.usage.input = input;
  message.usage.output = output;
  message.usage.total_tokens = input + output;
  return message;
}

class ScriptedProvider : public agent_runtime::Provider {
 public:
  ScriptedProvider(std::shared_ptr<std::deque<AssistantMessage>> script,
                   std::shared_ptr<std::atomic<bool>> child_started, std::shared_ptr<Gate> gate,
                   std::shared_ptr<std::mutex> script_mutex, std::string gate_prefix,
                   std::shared_ptr<std::vector<ModelCall>> calls)
      : script_(std::move(script)),
        child_started_(std::move(child_started)),
        gate_(std::move(gate)),
        script_mutex_(std::move(script_mutex)),
        gate_prefix_(std::move(gate_prefix)),
        calls_(std::move(calls)) {}

  AssistantMessage Stream(const agent_runtime::ModelConfig& model,
                          const agent_runtime::Context& context,
                          const agent_runtime::StreamCallbacks& callbacks) override {
    std::string last_user;
    for (const agent_runtime::Message& message : context.messages) {
      if (const auto* user = std::get_if<agent_runtime::UserMessage>(&message)) {
        last_user = user->text;
      }
    }
    {
      std::lock_guard<std::mutex> lock(*script_mutex_);
      calls_->push_back(ModelCall{last_user, model.provider_id + "/" + model.id});
    }
    // Only the child the test names is held open, so the tree is live when the
    // test reads it. The prefix also matches "grandchild work", so the nested
    // test names the deeper marker itself.
    if (gate_ && last_user.rfind(gate_prefix_, 0) == 0) {
      child_started_->store(true);
      gate_->Wait();
    }
    AssistantMessage reply;
    {
      std::lock_guard<std::mutex> lock(*script_mutex_);
      reply = script_->empty() ? Reply("") : script_->front();
      if (!script_->empty()) script_->pop_front();
    }
    if (callbacks.on_text_delta) {
      const std::string text = agent_runtime::TextOf(reply);
      if (!text.empty()) callbacks.on_text_delta(text);
    }
    return reply;
  }

 private:
  std::shared_ptr<std::deque<AssistantMessage>> script_;
  std::shared_ptr<std::atomic<bool>> child_started_;
  std::shared_ptr<Gate> gate_;
  std::shared_ptr<std::mutex> script_mutex_;
  std::string gate_prefix_;
  std::shared_ptr<std::vector<ModelCall>> calls_;
};

// An input stream a test writes to: a request can arrive while an earlier
// prompt Turn is still running.
class BlockingInput : public std::streambuf {
 public:
  void Push(const std::string& line) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pending_ += line + "\n";
    }
    ready_.notify_all();
  }
  void Close() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      closed_ = true;
    }
    ready_.notify_all();
  }

 protected:
  int_type underflow() override {
    std::unique_lock<std::mutex> lock(mutex_);
    ready_.wait(lock, [this] { return !pending_.empty() || closed_; });
    if (pending_.empty()) return traits_type::eof();
    current_ = pending_.front();
    pending_.erase(pending_.begin());
    text_ = std::string(1, current_);
    setg(&text_[0], &text_[0], &text_[0] + 1);
    return traits_type::to_int_type(current_);
  }

 private:
  std::mutex mutex_;
  std::condition_variable ready_;
  std::string pending_;
  std::string text_;
  char current_ = '\0';
  bool closed_ = false;
};

// Collects the server's output as parsed JSON lines.
class MessageSink : public std::streambuf {
 public:
  bool WaitForId(int id, nlohmann::json& out, int timeout_ms = 20000) {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
      for (const nlohmann::json& message : messages_) {
        if (message.contains("id") && message["id"].is_number_integer() &&
            message["id"].get<int>() == id) {
          return true;
        }
      }
      return false;
    });
    for (const nlohmann::json& message : messages_) {
      if (message.contains("id") && message["id"].is_number_integer() &&
          message["id"].get<int>() == id) {
        out = message;
        return true;
      }
    }
    return false;
  }

  std::vector<nlohmann::json> Notifications(const std::string& method) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<nlohmann::json> out;
    for (const nlohmann::json& message : messages_) {
      if (message.value("method", std::string()) == method) out.push_back(message);
    }
    return out;
  }

 protected:
  int_type overflow(int_type ch) override {
    if (ch == traits_type::eof()) return traits_type::not_eof(ch);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (ch != '\n') {
        line_.push_back(static_cast<char>(ch));
        return ch;
      }
      nlohmann::json value = nlohmann::json::parse(line_, nullptr, false);
      line_.clear();
      if (value.is_discarded()) return ch;
      messages_.push_back(std::move(value));
    }
    changed_.notify_all();
    return ch;
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<nlohmann::json> messages_;
  std::string line_;
};

// Runs one Server on its own thread and always joins it, so an early test return
// cannot destroy a joinable std::thread.
class ServeThread {
 public:
  ServeThread(Server& server, std::istream& in, std::ostream& out, BlockingInput& input)
      : input_(input), thread_([&server, &in, &out] {
          std::atomic<bool> stop{false};
          server.Serve(in, out, &stop);
        }) {}
  ~ServeThread() {
    input_.Close();
    if (thread_.joinable()) thread_.join();
  }
  void Join() {
    input_.Close();
    if (thread_.joinable()) thread_.join();
  }

 private:
  BlockingInput& input_;
  std::thread thread_;
};

class DelegationAcpTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-acp-delegation-" + std::to_string(getpid()));
    fs::remove_all(root_);
    fs::create_directories(root_ / "workspace");
    config_ = config::DefaultConfig();
    config_.providers["minimax"].api_key = "test-key";
    store_ = std::make_unique<app::SessionStore>(config::ResolveRuntimePaths(root_ / "data"));
    script_mutex_ = std::make_shared<std::mutex>();
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  void UseScriptedReplies(const std::vector<AssistantMessage>& replies, bool gate = false) {
    script_ = std::make_shared<std::deque<AssistantMessage>>(replies.begin(), replies.end());
    child_started_ = std::make_shared<std::atomic<bool>>(false);
    gate_ = gate ? std::make_shared<Gate>() : nullptr;
    calls_ = std::make_shared<std::vector<ModelCall>>();
  }

  ServerOptions Options() const {
    ServerOptions options;
    options.version = "1.2.3";
    const auto script = script_;
    const auto started = child_started_;
    const auto gate = gate_;
    const auto script_mutex = script_mutex_;
    const std::string prefix = gate_prefix_;
    const auto calls = calls_;
    options.provider_factory = [script, started, gate, script_mutex, prefix, calls](
                                   agent_runtime::Api) {
      return std::unique_ptr<agent_runtime::Provider>(
          new ScriptedProvider(script, started, gate, script_mutex, prefix, calls));
    };
    return options;
  }

  // The model each call of `prompt_prefix` was served with, in call order.
  std::vector<std::string> ModelsFor(const std::string& prompt_prefix) {
    std::lock_guard<std::mutex> lock(*script_mutex_);
    std::vector<std::string> models;
    for (const ModelCall& call : *calls_) {
      if (call.prompt.rfind(prompt_prefix, 0) == 0) models.push_back(call.model);
    }
    return models;
  }

  std::vector<nlohmann::json> Serve(const std::vector<std::string>& requests) {
    std::stringstream input;
    for (const std::string& request : requests) input << request << "\n";
    std::stringstream output;
    Server server(config_, *store_, Options());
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

  std::string StartSession() {
    const std::string cwd = (root_ / "workspace").string();
    const std::vector<nlohmann::json> messages =
        Serve({R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")" + cwd + R"("}})"});
    return Response(messages, 1)["result"]["sessionId"].get<std::string>();
  }

  static std::string NewSessionLine(const std::string& cwd, int id) {
    return R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
           R"(,"method":"session/new","params":{"cwd":")" + cwd + R"("}})";
  }

  static std::string DelegationLine(const std::string& method, const std::string& session_id,
                                    const std::string& extra, int id) {
    return R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":"mcode/session/)" +
           method + R"(","params":{"sessionId":")" + session_id + R"(")" + extra + "}}";
  }

  fs::path root_;
  config::Config config_;
  std::unique_ptr<app::SessionStore> store_;
  std::shared_ptr<std::deque<AssistantMessage>> script_;
  std::shared_ptr<std::atomic<bool>> child_started_;
  std::shared_ptr<Gate> gate_;
  std::shared_ptr<std::mutex> script_mutex_;
  std::shared_ptr<std::vector<ModelCall>> calls_ = std::make_shared<std::vector<ModelCall>>();
  // Which child Turn the gate holds open: the parent's own child by default.
  std::string gate_prefix_ = "child work";
};

TEST_F(DelegationAcpTest, ASpawnedChildIsAMemberWithItsTranscript) {
  UseScriptedReplies({TaskCall("find the tests", "child work: find the tests", "explore"),
                      Reply("found 12 test files"), Reply("parent done")});
  const std::string session_id = StartSession();
  ASSERT_FALSE(session_id.empty());

  // One prompt Turn delegates: the `task` tool spawns the child and waits for it.
  const std::string prompt =
      R"({"jsonrpc":"2.0","id":3,"method":"session/prompt","params":{"sessionId":")" + session_id +
      R"(","prompt":[{"type":"text","text":"delegate this"}]}})";
  const nlohmann::json done = Response(Serve({prompt}), 3);
  ASSERT_TRUE(done.contains("result")) << done.dump();
  EXPECT_EQ(done["result"]["stopReason"], "end_turn");

  // A later read finds the child under the root, as the reference lists every
  // Session of the tree.
  const nlohmann::json snapshot =
      Response(Serve({DelegationLine("delegation/get", session_id, "", 4)}), 4)["result"]["snapshot"];
  ASSERT_EQ(snapshot["members"].size(), 1u) << snapshot.dump();
  const nlohmann::json& member = snapshot["members"][0];
  EXPECT_EQ(snapshot["schemaVersion"], 1);
  EXPECT_EQ(snapshot["rootSessionId"], session_id);
  EXPECT_EQ(member["parentSessionId"], session_id);
  EXPECT_EQ(member["status"], "completed");
  EXPECT_EQ(member["task"], "find the tests");
  EXPECT_EQ(member["agentName"], "explore");
  EXPECT_FALSE(member.contains("waitingReason"));
  EXPECT_FALSE(member.contains("errorMessage"));
  const std::string child = member["sessionId"].get<std::string>();

  const std::string full = DelegationLine(
      "delegation/transcript", session_id,
      R"(,"targetSessionId":")" + child + R"(")", 5);
  const nlohmann::json page = Response(Serve({full}), 5)["result"];
  EXPECT_EQ(page["targetSessionId"], child);
  EXPECT_FALSE(page["hasMore"].get<bool>());
  ASSERT_EQ(page["updates"].size(), 2u) << page.dump();
  EXPECT_EQ(page["updates"][0]["sessionUpdate"], "user_message_chunk");
  EXPECT_EQ(page["updates"][0]["content"]["text"], "child work: find the tests");
  EXPECT_EQ(page["updates"][1]["sessionUpdate"], "agent_message_chunk");
  EXPECT_EQ(page["updates"][1]["content"]["text"], "found 12 test files");

  // One message per page walks back from the newest message.
  const nlohmann::json first_page =
      Response(Serve({DelegationLine("delegation/transcript", session_id,
                                     R"(,"targetSessionId":")" + child + R"(","limit":1)", 6)}),
               6)["result"];
  EXPECT_TRUE(first_page["hasMore"].get<bool>());
  ASSERT_TRUE(first_page.contains("nextCursor")) << first_page.dump();
  const std::string cursor = first_page["nextCursor"].get<std::string>();
  EXPECT_FALSE(cursor.empty());
  // The cursor names a stored message id, not a position.
  EXPECT_NE(cursor.rfind("m", 0) == 0 && cursor.size() <= 3, true);
  ASSERT_EQ(first_page["updates"].size(), 1u);
  EXPECT_EQ(first_page["updates"][0]["content"]["text"], "found 12 test files");

  const nlohmann::json second_page =
      Response(Serve({DelegationLine("delegation/transcript", session_id,
                                     R"(,"targetSessionId":")" + child + R"(","limit":1,"before":")" +
                                         cursor + R"(")", 7)}),
               7)["result"];
  EXPECT_FALSE(second_page["hasMore"].get<bool>());
  EXPECT_FALSE(second_page.contains("nextCursor"));
  ASSERT_EQ(second_page["updates"].size(), 1u);
  EXPECT_EQ(second_page["updates"][0]["content"]["text"], "child work: find the tests");

  // A cursor that names no message reads nothing, like a missing query anchor.
  const nlohmann::json empty =
      Response(Serve({DelegationLine("delegation/transcript", session_id,
                                     R"(,"targetSessionId":")" + child + R"(","before":"nope")", 8)}),
               8)["result"];
  EXPECT_TRUE(empty["updates"].empty());
  EXPECT_FALSE(empty["hasMore"].get<bool>());

  // The limit bounds are the reference's.
  for (const std::string& bad : {std::string("0"), std::string("101"), std::string("1.5")}) {
    const nlohmann::json rejected =
        Response(Serve({DelegationLine("delegation/transcript", session_id,
                                       R"(,"targetSessionId":")" + child + R"(","limit":)" + bad,
                                       9)}),
                 9);
    ASSERT_TRUE(rejected.contains("error")) << rejected.dump();
    EXPECT_EQ(rejected["error"]["code"], kInvalidParams);
    EXPECT_EQ(rejected["error"]["message"],
              "limit must be an integer from 1 to 100.");
  }
}

TEST_F(DelegationAcpTest, StopOfAFinishedChildReportsNeitherStoppedNorActive) {
  UseScriptedReplies({TaskCall("find the tests", "child work: find the tests", "explore"),
                      Reply("found 12 test files"), Reply("parent done")});
  const std::string session_id = StartSession();
  ASSERT_FALSE(session_id.empty());

  const std::string prompt =
      R"({"jsonrpc":"2.0","id":2,"method":"session/prompt","params":{"sessionId":")" + session_id +
      R"(","prompt":[{"type":"text","text":"delegate this"}]}})";
  ASSERT_TRUE(Response(Serve({prompt}), 2).contains("result"));

  const nlohmann::json snapshot =
      Response(Serve({DelegationLine("delegation/get", session_id, "", 3)}), 3)["result"]["snapshot"];
  ASSERT_EQ(snapshot["members"].size(), 1u) << snapshot.dump();
  const std::string child = snapshot["members"][0]["sessionId"].get<std::string>();

  // A member with no running Turn is neither stopped nor active, but the
  // receipt still names the target and the root.
  const nlohmann::json receipt =
      Response(Serve({DelegationLine("delegation/stop", session_id,
                                     R"(,"targetSessionId":")" + child + R"(")", 4)}),
               4)["result"]["receipt"];
  EXPECT_EQ(receipt["schemaVersion"], 1);
  EXPECT_EQ(receipt["rootSessionId"], session_id);
  EXPECT_EQ(receipt["targetSessionId"], child);
  EXPECT_FALSE(receipt["rootStopped"].get<bool>());
  EXPECT_TRUE(receipt["stoppedSessionIds"].empty()) << receipt.dump();
  EXPECT_TRUE(receipt["activeSessionIds"].empty()) << receipt.dump();
  EXPECT_TRUE(receipt["failedSessionIds"].empty()) << receipt.dump();

  // Stopping the whole tree from an idle root leaves the root running.
  const nlohmann::json whole =
      Response(Serve({DelegationLine("delegation/stop", session_id, "", 5)}), 5)["result"]["receipt"];
  EXPECT_EQ(whole["rootSessionId"], session_id);
  EXPECT_FALSE(whole.contains("targetSessionId"));
  // The Runtime accepts the abort of an idle root, so the reference reports it stopped.
  EXPECT_TRUE(whole["rootStopped"].get<bool>());
  EXPECT_TRUE(whole["stoppedSessionIds"].empty());
}

TEST_F(DelegationAcpTest, DelegationUpdatesReachOnlyOptingInClients) {
  UseScriptedReplies({TaskCall("find the tests", "child work: find the tests", "explore"),
                      Reply("found 12 test files"), Reply("parent done")});
  const std::string cwd = (root_ / "workspace").string();
  const std::string init =
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"clientCapabilities":{"_meta":{"minimax-code/extensions":{"version":1,"notifications":true}}}}})";

  const std::vector<nlohmann::json> created = Serve({NewSessionLine(cwd, 2)});
  const std::string session_id = Response(created, 2)["result"]["sessionId"].get<std::string>();
  ASSERT_FALSE(session_id.empty());
  const std::string prompt =
      R"({"jsonrpc":"2.0","id":4,"method":"session/prompt","params":{"sessionId":")" + session_id +
      R"(","prompt":[{"type":"text","text":"delegate this"}]}})";

  // The client opts in before the prompt, so the spawn reaches it.
  const std::vector<nlohmann::json> opting_in = Serve({init, prompt});
  const std::vector<nlohmann::json> updates =
      Notifications(opting_in, "mcode/session/delegation_update");
  ASSERT_FALSE(updates.empty()) << "no delegation_update was sent";
  // Every attached Session of the tree hears about the change, the root and the
  // child alike; the payload is the snapshot of the whole tree.
  std::optional<nlohmann::json> root_update;
  std::string child_session;
  for (const nlohmann::json& update : updates) {
    const std::string notified = update["params"]["sessionId"].get<std::string>();
    if (notified == session_id) root_update = update;
    const nlohmann::json& members = update["params"]["snapshot"]["members"];
    if (members.size() == 1u) child_session = members[0]["sessionId"].get<std::string>();
  }
  ASSERT_TRUE(root_update.has_value()) << "the root Session was never notified";
  const nlohmann::json& members = (*root_update)["params"]["snapshot"]["members"];
  ASSERT_EQ(members.size(), 1u) << root_update->dump();
  EXPECT_EQ(members[0]["parentSessionId"], session_id);
  EXPECT_EQ(members[0]["sessionId"], child_session);
  EXPECT_EQ((*root_update)["params"]["snapshot"]["rootSessionId"], session_id);
  EXPECT_EQ((*root_update)["params"]["snapshot"]["schemaVersion"], 1);

  // A client that did not opt in hears nothing, although the spawn happened.
  const std::vector<nlohmann::json> plain = Serve({prompt});
  EXPECT_TRUE(Notifications(plain, "mcode/session/delegation_update").empty());
}

TEST_F(DelegationAcpTest, ANonMemberTargetIsRejectedWithTheReferenceText) {
  UseScriptedReplies({Reply("unused")});
  const std::string cwd = (root_ / "workspace").string();
  const std::string session_id = StartSession();
  ASSERT_FALSE(session_id.empty());

  const std::string target = R"(,"targetSessionId":"other")";
  const std::vector<std::pair<std::string, std::string>> cases{
      {"delegation/stop", target},
      {"delegation/message", target + R"(,"text":"go")"},
      {"delegation/transcript", target + R"(,"limit":5)"},
  };
  for (const auto& [method, extra] : cases) {
    const nlohmann::json rejected =
        Response(Serve({DelegationLine(method, session_id, extra, 2)}), 2);
    ASSERT_TRUE(rejected.contains("error")) << method << " " << rejected.dump();
    EXPECT_EQ(rejected["error"]["code"], kInvalidParams);
    EXPECT_EQ(rejected["error"]["message"], "targetSessionId other is not a delegated agent of "
                                           "root Session " + session_id + ".");
  }
}

TEST_F(DelegationAcpTest, MessageJoinsARunningChildAndIsRefusedWhenItIsIdle) {
  UseScriptedReplies({TaskCall("find the tests", "child work: find the tests", "explore"),
                      Reply("found 12 test files"), Reply("parent done")},
                     /*gate=*/true);
  const std::string cwd = (root_ / "workspace").string();

  BlockingInput input_buffer;
  MessageSink output_buffer;
  std::iostream stream(&input_buffer);
  std::ostream out(&output_buffer);
  Server server(config_, *store_, Options());
  ServeThread serving(server, stream, out, input_buffer);

  input_buffer.Push(NewSessionLine(cwd, 1));
  nlohmann::json created;
  ASSERT_TRUE(output_buffer.WaitForId(1, created)) << "session/new never answered";
  const std::string session_id = created["result"]["sessionId"].get<std::string>();

  input_buffer.Push(R"({"jsonrpc":"2.0","id":2,"method":"session/prompt","params":{"sessionId":")" +
                    session_id +
                    R"(","prompt":[{"type":"text","text":"delegate this"}]}})");
  for (int i = 0; i < 600 && !child_started_->load(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_TRUE(child_started_->load()) << "the child Turn never started";

  // The child is inside its Turn, so the member is running and a message joins it.
  input_buffer.Push(DelegationLine("delegation/get", session_id, "", 3));
  nlohmann::json snapshot;
  ASSERT_TRUE(output_buffer.WaitForId(3, snapshot)) << "delegation/get never answered";
  ASSERT_EQ(snapshot["result"]["snapshot"]["members"].size(), 1u) << snapshot.dump();
  const nlohmann::json& running_member = snapshot["result"]["snapshot"]["members"][0];
  EXPECT_EQ(running_member["status"], "running");
  EXPECT_FALSE(running_member.contains("waitingReason"));
  const std::string child = running_member["sessionId"].get<std::string>();

  input_buffer.Push(DelegationLine("delegation/message", session_id,
                                   R"(,"targetSessionId":")" + child +
                                       R"(","text":"keep going","clientRequestId":"r1")",
                                   4));
  nlohmann::json steered;
  ASSERT_TRUE(output_buffer.WaitForId(4, steered)) << "delegation/message never answered";
  ASSERT_TRUE(steered.contains("result")) << steered.dump();
  EXPECT_EQ(steered["result"]["targetSessionId"], child);
  EXPECT_EQ(steered["result"]["mode"], "steered");
  EXPECT_FALSE(steered["result"]["turnId"].get<std::string>().empty());

  gate_->Open();
  nlohmann::json done;
  ASSERT_TRUE(output_buffer.WaitForId(2, done)) << "the parent Turn never finished";
  EXPECT_EQ(done["result"]["stopReason"], "end_turn");

  // The child settled: nothing can receive a message any more.
  input_buffer.Push(DelegationLine("delegation/message", session_id,
                                   R"(,"targetSessionId":")" + child + R"(","text":"again")", 5));
  nlohmann::json refused;
  ASSERT_TRUE(output_buffer.WaitForId(5, refused)) << "delegation/message never answered";
  ASSERT_TRUE(refused.contains("error")) << refused.dump();
  EXPECT_EQ(refused["error"]["code"], kInvalidParams);
  EXPECT_EQ(refused["error"]["message"],
            "The delegated agent has no running Turn to receive this message.");

  serving.Join();
}


TEST_F(DelegationAcpTest, StopCascadesThroughALiveNestedTree) {
  gate_prefix_ = "grandchild work";
  UseScriptedReplies({TaskCall("delegate the search", "child work: search the tests", "explore"),
                      TaskCall("delegate the sweep", "grandchild work: sweep the files", "worker"),
                      Reply("grandchild answer"), Reply("child answer"), Reply("parent done")},
                     /*gate=*/true);
  const std::string cwd = (root_ / "workspace").string();

  BlockingInput input_buffer;
  MessageSink output_buffer;
  std::iostream stream(&input_buffer);
  std::ostream out(&output_buffer);
  Server server(config_, *store_, Options());
  ServeThread serving(server, stream, out, input_buffer);

  input_buffer.Push(NewSessionLine(cwd, 1));
  nlohmann::json created;
  ASSERT_TRUE(output_buffer.WaitForId(1, created)) << "session/new never answered";
  const std::string session_id = created["result"]["sessionId"].get<std::string>();

  input_buffer.Push(R"({"jsonrpc":"2.0","id":2,"method":"session/prompt","params":{"sessionId":")" +
                    session_id +
                    R"(","prompt":[{"type":"text","text":"delegate this"}]}})");
  for (int i = 0; i < 600 && !child_started_->load(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_TRUE(child_started_->load()) << "the grandchild Turn never started";

  // Two live members: the parent's child and the child's own child.
  input_buffer.Push(DelegationLine("delegation/get", session_id, "", 3));
  nlohmann::json snapshot;
  ASSERT_TRUE(output_buffer.WaitForId(3, snapshot)) << "delegation/get never answered";
  const nlohmann::json& members = snapshot["result"]["snapshot"]["members"];
  ASSERT_EQ(members.size(), 2u) << snapshot.dump();
  std::string child;
  std::string grandchild;
  for (const nlohmann::json& member : members) {
    if (member["parentSessionId"] == session_id) {
      child = member["sessionId"];
      EXPECT_EQ(member["status"], "running");
      EXPECT_EQ(member["agentName"], "explore");
    } else {
      grandchild = member["sessionId"];
      EXPECT_EQ(member["parentSessionId"], child);
      EXPECT_EQ(member["status"], "running");
      EXPECT_EQ(member["agentName"], "worker");
    }
  }
  ASSERT_FALSE(child.empty());
  ASSERT_FALSE(grandchild.empty());

  // Stopping the child requests an abort for its whole subtree, not the root.
  input_buffer.Push(DelegationLine("delegation/stop", session_id,
                                   R"(,"targetSessionId":")" + child + R"(")", 4));
  nlohmann::json stopped;
  ASSERT_TRUE(output_buffer.WaitForId(4, stopped)) << "delegation/stop never answered";
  const nlohmann::json receipt = stopped["result"]["receipt"];
  EXPECT_EQ(receipt["schemaVersion"], 1);
  EXPECT_EQ(receipt["rootSessionId"], session_id);
  EXPECT_EQ(receipt["targetSessionId"], child);
  EXPECT_FALSE(receipt["rootStopped"].get<bool>());
  EXPECT_EQ(receipt["stoppedSessionIds"], nlohmann::json::array({child, grandchild}));
  EXPECT_TRUE(receipt["activeSessionIds"].empty()) << receipt.dump();
  EXPECT_TRUE(receipt["failedSessionIds"].empty()) << receipt.dump();

  // The stopped members stay stopped and the parent Turn settles.
  gate_->Open();
  nlohmann::json done;
  ASSERT_TRUE(output_buffer.WaitForId(2, done)) << "the parent Turn never finished";
  EXPECT_EQ(done["result"]["stopReason"], "end_turn");

  // The receipt reflects accepted abort requests. The provider may still be
  // returning from its gated call, so wait for both Turns to settle before
  // checking the final snapshot instead of relying on a fixed delay.
  const auto settle_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  bool all_stopped = false;
  int request_id = 5;
  while (!all_stopped && std::chrono::steady_clock::now() < settle_deadline) {
    input_buffer.Push(DelegationLine("delegation/get", session_id, "", request_id));
    nlohmann::json after;
    ASSERT_TRUE(output_buffer.WaitForId(request_id, after)) << "delegation/get never answered";
    ++request_id;
    all_stopped = true;
    for (const nlohmann::json& member : after["result"]["snapshot"]["members"]) {
      if (member["status"] != "stopped") all_stopped = false;
    }
    if (!all_stopped) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_TRUE(all_stopped) << "a stopped member never reported its outcome";

  serving.Join();
}

// --- subagent model resolution (task model > subagentModel > parent) and token accounting ---

TEST_F(DelegationAcpTest, AWorkerChildRunsTheConfiguredSubagentModel) {
  config_.model = "minimax/MiniMax-M4";
  config_.subagent_model = "minimax/MiniMax-M3.1-Flash";
  UseScriptedReplies({TaskCall("find the tests", "child work: find the tests", "worker"),
                      Reply("found 12 test files"), Reply("parent done")});
  const std::string session_id = StartSession();
  ASSERT_FALSE(session_id.empty());

  const nlohmann::json done =
      Response(Serve({R"({"jsonrpc":"2.0","id":3,"method":"session/prompt","params":{"sessionId":")" +
                      session_id + R"(","prompt":[{"type":"text","text":"delegate this"}]}})"}),
               3);
  ASSERT_TRUE(done.contains("result")) << done.dump();

  // The child's Turn called the subagentModel; the parent kept its own model.
  EXPECT_EQ(ModelsFor("child work"), std::vector<std::string>{"minimax/MiniMax-M3.1-Flash"});
  EXPECT_EQ(ModelsFor("delegate this"), std::vector<std::string>({"minimax/MiniMax-M4",
                                                                  "minimax/MiniMax-M4"}));

  // The choice is written into the child's Session metadata.
  const nlohmann::json snapshot =
      Response(Serve({DelegationLine("delegation/get", session_id, "", 4)}), 4)["result"]["snapshot"];
  ASSERT_EQ(snapshot["members"].size(), 1u) << snapshot.dump();
  const std::string child = snapshot["members"][0]["sessionId"].get<std::string>();
  protocol::SessionMetadata metadata;
  std::string error;
  ASSERT_TRUE(store_->Load(child, metadata, error)) << error;
  EXPECT_EQ(metadata.model.provider_id, "minimax");
  EXPECT_EQ(metadata.model.model_id, "MiniMax-M3.1-Flash");
  EXPECT_EQ(metadata.model_source, "subagentModel");
  EXPECT_EQ(metadata.subagent_role, "worker");
}

TEST_F(DelegationAcpTest, ATaskModelOverridesTheSubagentModel) {
  config_.model = "minimax/MiniMax-M4";
  config_.subagent_model = "minimax/MiniMax-M3.1-Flash";
  UseScriptedReplies({TaskCall("find the tests", "child work: find the tests", "worker",
                               "minimax/MiniMax-M3"),
                      Reply("found 12 test files"), Reply("parent done")});
  const std::string session_id = StartSession();
  ASSERT_FALSE(session_id.empty());

  const nlohmann::json done =
      Response(Serve({R"({"jsonrpc":"2.0","id":3,"method":"session/prompt","params":{"sessionId":")" +
                      session_id + R"(","prompt":[{"type":"text","text":"delegate this"}]}})"}),
               3);
  ASSERT_TRUE(done.contains("result")) << done.dump();
  EXPECT_EQ(ModelsFor("child work"), std::vector<std::string>{"minimax/MiniMax-M3"});

  const nlohmann::json snapshot =
      Response(Serve({DelegationLine("delegation/get", session_id, "", 4)}), 4)["result"]["snapshot"];
  ASSERT_EQ(snapshot["members"].size(), 1u) << snapshot.dump();
  protocol::SessionMetadata metadata;
  std::string error;
  ASSERT_TRUE(store_->Load(snapshot["members"][0]["sessionId"].get<std::string>(), metadata, error))
      << error;
  EXPECT_EQ(metadata.model.model_id, "MiniMax-M3");
  EXPECT_EQ(metadata.model_source, "task");
}

TEST_F(DelegationAcpTest, WithoutASubagentModelTheChildInheritsTheParentModel) {
  config_.model = "minimax/MiniMax-M4";
  UseScriptedReplies({TaskCall("find the tests", "child work: find the tests", "worker"),
                      Reply("found 12 test files"), Reply("parent done")});
  const std::string session_id = StartSession();
  ASSERT_FALSE(session_id.empty());

  const nlohmann::json done =
      Response(Serve({R"({"jsonrpc":"2.0","id":3,"method":"session/prompt","params":{"sessionId":")" +
                      session_id + R"(","prompt":[{"type":"text","text":"delegate this"}]}})"}),
               3);
  ASSERT_TRUE(done.contains("result")) << done.dump();
  EXPECT_EQ(ModelsFor("child work"), std::vector<std::string>{"minimax/MiniMax-M4"});

  const nlohmann::json snapshot =
      Response(Serve({DelegationLine("delegation/get", session_id, "", 4)}), 4)["result"]["snapshot"];
  ASSERT_EQ(snapshot["members"].size(), 1u) << snapshot.dump();
  protocol::SessionMetadata metadata;
  std::string error;
  ASSERT_TRUE(store_->Load(snapshot["members"][0]["sessionId"].get<std::string>(), metadata, error))
      << error;
  EXPECT_EQ(metadata.model_source, "parent");
  EXPECT_EQ(metadata.subagent_role, "worker");
}

TEST_F(DelegationAcpTest, ATreeReportsCoordinatorAndWorkerTokens) {
  // The parent's two model calls total 100 tokens; the child's one call totals 300.
  UseScriptedReplies({WithUsage(TaskCall("find the tests", "child work: find the tests", "worker"),
                                30, 10),
                      WithUsage(Reply("found 12 test files"), 250, 50),
                      WithUsage(Reply("parent done"), 50, 10)});
  const std::string session_id = StartSession();
  ASSERT_FALSE(session_id.empty());

  const nlohmann::json done =
      Response(Serve({R"({"jsonrpc":"2.0","id":3,"method":"session/prompt","params":{"sessionId":")" +
                      session_id + R"(","prompt":[{"type":"text","text":"delegate this"}]}})"}),
               3);
  ASSERT_TRUE(done.contains("result")) << done.dump();

  const nlohmann::json snapshot =
      Response(Serve({DelegationLine("delegation/get", session_id, "", 4)}), 4)["result"]["snapshot"];
  ASSERT_TRUE(snapshot.contains("tokens")) << snapshot.dump();
  EXPECT_EQ(snapshot["tokens"]["coordinatorTokens"], 100);
  EXPECT_EQ(snapshot["tokens"]["workerTokens"], 300);
  EXPECT_NEAR(snapshot["tokens"]["workerShare"].get<double>(), 0.75, 0.005);

  // Each Session keeps its own usage record with its role.
  protocol::SessionMetadata root;
  std::string error;
  ASSERT_TRUE(store_->Load(session_id, root, error)) << error;
  std::vector<app::TurnUsageRecord> root_turns;
  ASSERT_TRUE(store_->LoadUsage(root, root_turns, error)) << error;
  ASSERT_EQ(root_turns.size(), 1u);
  EXPECT_EQ(root_turns[0].role, "coordinator");
  EXPECT_EQ(root_turns[0].usage.total_tokens, 100);

  const std::string child = snapshot["members"][0]["sessionId"].get<std::string>();
  protocol::SessionMetadata child_metadata;
  ASSERT_TRUE(store_->Load(child, child_metadata, error)) << error;
  std::vector<app::TurnUsageRecord> child_turns;
  ASSERT_TRUE(store_->LoadUsage(child_metadata, child_turns, error)) << error;
  ASSERT_EQ(child_turns.size(), 1u);
  EXPECT_EQ(child_turns[0].role, "worker");
  EXPECT_EQ(child_turns[0].usage.input, 250);
  EXPECT_EQ(child_turns[0].usage.output, 50);
  EXPECT_EQ(child_turns[0].usage.total_tokens, 300);
}

}  // namespace
}  // namespace mcode::acp
