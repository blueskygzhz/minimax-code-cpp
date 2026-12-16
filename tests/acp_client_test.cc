#include <atomic>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <poll.h>
#include <unistd.h>

#include "acp/client.h"
#include "acp/fd_stream.h"
#include "acp/protocol.h"
#include "acp/server.h"
#include "agent-runtime/provider.h"
#include "agent-runtime/types.h"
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

// Answers each model call with the next scripted reply.
class ScriptedProvider : public agent_runtime::Provider {
 public:
  explicit ScriptedProvider(std::shared_ptr<std::deque<AssistantMessage>> script)
      : script_(std::move(script)) {}

  AssistantMessage Stream(const agent_runtime::ModelConfig&, const agent_runtime::Context&,
                          const agent_runtime::StreamCallbacks& callbacks) override {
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
};

// Runs an ACP Server on its own thread. `in_fd` carries what the client writes and `out_fd` what
// the server writes; the thread closes both once Serve returns, which happens when the client
// closes its end.
class InProcessAgent {
 public:
  InProcessAgent(config::Config config, app::SessionStore& store, ServerOptions options, int in_fd,
                 int out_fd)
      : server_(std::move(config), store, std::move(options)), in_fd_(in_fd), out_fd_(out_fd) {}

  void Start() {
    thread_ = std::thread([this]() {
      {
        FdInBuf in_buf(in_fd_, never_stop_);
        FdOutBuf out_buf(out_fd_);
        std::istream in(&in_buf);
        std::ostream out(&out_buf);
        server_.Serve(in, out, nullptr);
        out_buf.Close();
      }
      close(in_fd_);
    });
  }

  ~InProcessAgent() {
    if (thread_.joinable()) thread_.join();
  }

 private:
  Server server_;
  int in_fd_;
  int out_fd_;
  std::atomic<bool> never_stop_{false};
  std::thread thread_;
};

// Records what the agent sent and answers permission requests with allow-once.
class RecordingClient : public Client {
 public:
  void SessionUpdate(const nlohmann::json& params) override {
    std::lock_guard<std::mutex> lock(mutex_);
    updates_.push_back(params);
  }

  nlohmann::json RequestPermission(const nlohmann::json& params) override {
    std::lock_guard<std::mutex> lock(mutex_);
    permission_requests_.push_back(params);
    return nlohmann::json{{"outcome", {{"outcome", "selected"}, {"optionId", "allow-once"}}}};
  }

  std::vector<nlohmann::json> Updates() {
    std::lock_guard<std::mutex> lock(mutex_);
    return updates_;
  }

  std::vector<nlohmann::json> PermissionRequests() {
    std::lock_guard<std::mutex> lock(mutex_);
    return permission_requests_;
  }

 private:
  std::mutex mutex_;
  std::vector<nlohmann::json> updates_;
  std::vector<nlohmann::json> permission_requests_;
};

// Reads one line from `fd`, giving up after `timeout_ms` of silence.
std::string ReadLineWithin(int fd, int timeout_ms) {
  std::string line;
  char c = 0;
  for (;;) {
    pollfd entry{fd, POLLIN, 0};
    if (poll(&entry, 1, timeout_ms) <= 0) return line;
    const ssize_t n = read(fd, &c, 1);
    if (n <= 0 || c == '\n') return line;
    line.push_back(c);
  }
}

class AcpClientTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-acp-client-" + std::to_string(getpid()));
    fs::remove_all(root_);
    fs::create_directories(root_ / "workspace");
    config_ = config::DefaultConfig();
    config_.providers["minimax"].api_key = "test-key";
    store_ = std::make_unique<app::SessionStore>(config::ResolveRuntimePaths(root_ / "data"));
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  // Starts an in-process agent whose model answers `replies` in order, and connects a client to it.
  void ConnectInProcess(const std::vector<std::string>& replies, Client& handler,
                        std::unique_ptr<InProcessAgent>& agent,
                        std::unique_ptr<ClientConnection>& client) {
    int to_agent[2] = {-1, -1};
    int to_client[2] = {-1, -1};
    ASSERT_EQ(pipe(to_agent), 0);
    ASSERT_EQ(pipe(to_client), 0);
    auto script = std::make_shared<std::deque<AssistantMessage>>();
    for (const std::string& text : replies) script->push_back(Reply(text));
    ServerOptions options;
    options.version = "1.2.3";
    options.provider_factory = [script](agent_runtime::Api) {
      return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(script));
    };
    agent = std::make_unique<InProcessAgent>(config_, *store_, options, to_agent[0], to_client[1]);
    agent->Start();
    client = std::make_unique<ClientConnection>(to_client[0], to_agent[1], handler);
  }

  fs::path root_;
  config::Config config_;
  std::unique_ptr<app::SessionStore> store_;
};

TEST_F(AcpClientTest, InitializeNewSessionAndPromptRoundTrip) {
  RecordingClient handler;
  std::unique_ptr<InProcessAgent> agent;
  std::unique_ptr<ClientConnection> client;
  ConnectInProcess({"hi there"}, handler, agent, client);

  const nlohmann::json init = client->Initialize(nlohmann::json{
      {"protocolVersion", 1}, {"clientCapabilities", nlohmann::json::object()}});
  EXPECT_EQ(init["protocolVersion"], 1);

  const nlohmann::json created = client->NewSession(
      nlohmann::json{{"cwd", (root_ / "workspace").string()}});
  const std::string session_id = created["sessionId"].get<std::string>();
  ASSERT_FALSE(session_id.empty());

  const nlohmann::json done = client->Prompt(nlohmann::json{
      {"sessionId", session_id},
      {"prompt", nlohmann::json::array({nlohmann::json{{"type", "text"}, {"text", "hello"}}})}});
  EXPECT_EQ(done["stopReason"], "end_turn");

  // Notifications are handled in order on the reader thread, so the chunk is recorded before the
  // prompt response returns.
  bool saw_reply = false;
  for (const nlohmann::json& params : handler.Updates()) {
    EXPECT_EQ(params["sessionId"], session_id);
    const nlohmann::json& update = params["update"];
    if (update["sessionUpdate"] == "agent_message_chunk" &&
        update["content"]["text"] == "hi there") {
      saw_reply = true;
    }
  }
  EXPECT_TRUE(saw_reply);
}

TEST_F(AcpClientTest, AnAgentErrorReachesTheCallerAsRemoteError) {
  RecordingClient handler;
  std::unique_ptr<InProcessAgent> agent;
  std::unique_ptr<ClientConnection> client;
  ConnectInProcess({}, handler, agent, client);

  try {
    client->Call("session/bogus");
    FAIL() << "the agent should have refused the method";
  } catch (const RemoteError& error) {
    EXPECT_EQ(error.error().code, kMethodNotFound);
  }
}

TEST_F(AcpClientTest, SpawnedAgentAnswersInitialize) {
  RecordingClient handler;
  // A stand-in agent: it reads the initialize request and answers it with the same id.
  std::unique_ptr<ClientConnection> client = ClientConnection::Spawn(
      {"/bin/sh", "-c",
       R"SH(read line; echo '{"jsonrpc":"2.0","id":1,"result":{"protocolVersion":1}}')SH"},
      handler);
  const nlohmann::json init = client->Initialize(nlohmann::json::object());
  EXPECT_EQ(init["protocolVersion"], 1);
  client->Close();
  EXPECT_TRUE(client->closed());
}

TEST_F(AcpClientTest, AnAgentThatExitsFailsTheRequestInsteadOfEndingTheHost) {
  RecordingClient handler;
  // The agent exits without reading. The write of the request must fail as an error, not raise
  // SIGPIPE, and the waiting request must fail as a remote error.
  std::unique_ptr<ClientConnection> client =
      ClientConnection::Spawn({"/bin/sh", "-c", "exit 0"}, handler);
  EXPECT_THROW(client->Initialize(nlohmann::json::object()), RemoteError);
  client->Close();
}

TEST_F(AcpClientTest, AgentPermissionRequestIsAnsweredByTheHandler) {
  int to_agent[2] = {-1, -1};
  int to_client[2] = {-1, -1};
  ASSERT_EQ(pipe(to_agent), 0);
  ASSERT_EQ(pipe(to_client), 0);
  RecordingClient handler;
  std::unique_ptr<ClientConnection> client =
      std::make_unique<ClientConnection>(to_client[0], to_agent[1], handler);

  // The fake agent asks for permission, then reads the client's answer from its input.
  const std::string request =
      R"({"jsonrpc":"2.0","id":7,"method":"session/request_permission","params":{"sessionId":"s1","toolCall":{"toolCallId":"t1"},"options":[]}})"
      "\n";
  ASSERT_EQ(write(to_client[1], request.data(), request.size()),
            static_cast<ssize_t>(request.size()));
  const nlohmann::json response =
      nlohmann::json::parse(ReadLineWithin(to_agent[0], 5000), nullptr, false);
  ASSERT_TRUE(response.is_object());
  EXPECT_EQ(response["id"], 7);
  EXPECT_EQ(response["result"]["outcome"]["outcome"], "selected");
  EXPECT_EQ(response["result"]["outcome"]["optionId"], "allow-once");
  EXPECT_EQ(handler.PermissionRequests().size(), 1u);

  // Ending the agent's output lets the reader stop; the client closes the rest.
  close(to_client[1]);
  client.reset();
  close(to_agent[0]);
}

}  // namespace
}  // namespace mcode::acp
