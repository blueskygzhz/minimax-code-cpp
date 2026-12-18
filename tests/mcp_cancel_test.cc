#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "agent-modules/mcp/client.h"
#include "agent-modules/mcp/tool.h"
#include "agent-modules/mcp/tool_name.h"
#include "config/config.h"
#include "config/data_dir.h"
#include "local-runtime-v2/session_store.h"
#include "local-runtime-v2/turn_service.h"

namespace mcode::app {
namespace fs = std::filesystem;
namespace mcp = agent_modules::mcp;
namespace {

using agent_runtime::AssistantMessage;
using agent_runtime::ModelConfig;
using agent_runtime::StopReason;
using agent_runtime::TextBlock;
using agent_runtime::ToolCallBlock;

// A stdio MCP server. `slow` sleeps for arguments.seconds (default 30) before replying; each
// call is served on its own thread, so a reply to an earlier call can arrive while a later call
// is waiting. The server records the id of its latest `slow` request in <dir>/started and the
// params of the last notifications/cancelled in <dir>/cancelled.
constexpr const char* kServerScript = R"PY(#!/usr/bin/env python3
import json, sys, threading, time

MARK = sys.argv[1]
out_lock = threading.Lock()

def send(message):
    with out_lock:
        print(json.dumps(message), flush=True)

def handle(msg):
    method = msg['method']
    if method == 'initialize':
        result = {'protocolVersion': '2024-11-05', 'capabilities': {},
                  'serverInfo': {'name': 'fake', 'version': '1'}}
    elif method == 'tools/list':
        result = {'tools': [
            {'name': 'slow', 'description': 'Sleeps before replying',
             'inputSchema': {'type': 'object'}},
            {'name': 'echo', 'description': 'Echo text',
             'inputSchema': {'type': 'object'}}]}
    elif method == 'tools/call':
        params = msg['params']
        args = params['arguments']
        if params['name'] == 'slow':
            with open(MARK + '/started', 'w') as f:
                f.write(str(msg['id']))
            time.sleep(args.get('seconds', 30))
        result = {'content': [{'type': 'text', 'text': args.get('text', '')}]}
    else:
        result = {}
    send({'jsonrpc': '2.0', 'id': msg['id'], 'result': result})

for line in sys.stdin:
    msg = json.loads(line)
    if msg.get('method') == 'notifications/cancelled':
        with open(MARK + '/cancelled', 'w') as f:
            f.write(json.dumps(msg.get('params')))
        continue
    if 'id' not in msg:
        continue
    threading.Thread(target=handle, args=(msg,), daemon=True).start()
)PY";

// Turn-level provider: replays a fixed script, one assistant message per model call.
class ScriptedProvider : public agent_runtime::Provider {
 public:
  explicit ScriptedProvider(std::vector<AssistantMessage> script)
      : script_(script.begin(), script.end()) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context&,
                          const agent_runtime::StreamCallbacks&) override {
    if (script_.empty()) return AssistantMessage{};
    AssistantMessage message = script_.front();
    script_.pop_front();
    return message;
  }

 private:
  std::deque<AssistantMessage> script_;
};

AssistantMessage Text(const std::string& text) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  message.stop_reason = StopReason::kStop;
  return message;
}

bool WaitForFile(const fs::path& path, int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!fs::exists(path)) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return true;
}

std::string ReadFile(const fs::path& path) {
  std::ifstream in(path);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

long long ElapsedMs(std::chrono::steady_clock::time_point since) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now() - since)
      .count();
}

class McpCancelTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-mcp-cancel-" + std::to_string(getpid()));
    fs::remove_all(root_);
    fs::create_directories(root_);
    server_ = root_ / "server.py";
    std::ofstream(server_) << kServerScript;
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

  // Starts and initializes a client against the fake server; `timeout_ms` bounds each request.
  void StartClient(mcp::StdioClient& client, int timeout_ms = 10000) {
    mcp::ServerConfig settings;
    settings.name = "fake";
    settings.command = "python3";
    settings.args = {server_.string(), root_.string()};
    settings.timeout_ms = timeout_ms;
    std::string error;
    ASSERT_TRUE(client.Start(settings, error)) << error;
    ASSERT_TRUE(client.Initialize(error)) << error;
  }

  fs::path root_;
  fs::path server_;
  fs::path workspace_;
  config::Config config_;
  std::unique_ptr<SessionStore> store_;
};

TEST_F(McpCancelTest, CancelEndsASlowCallWithinTwoSeconds) {
  mcp::StdioClient client;
  StartClient(client);

  std::atomic<bool> cancel{false};
  std::thread canceller([&cancel] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    cancel.store(true);
  });
  nlohmann::json result;
  std::string error;
  const auto began = std::chrono::steady_clock::now();
  const bool ok = client.CallTool("slow", {{"seconds", 30}}, result, error, &cancel);
  const long long elapsed = ElapsedMs(began);
  canceller.join();

  EXPECT_FALSE(ok);
  EXPECT_EQ(error, mcp::kCancelledError);
  EXPECT_LT(elapsed, 2000) << "the call waited for the 30 s sleep instead of the cancel";
}

TEST_F(McpCancelTest, CancelSendsNotificationWithTheRequestId) {
  mcp::StdioClient client;
  StartClient(client);

  std::atomic<bool> cancel{false};
  std::thread canceller([&cancel] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    cancel.store(true);
  });
  nlohmann::json result;
  std::string error;
  EXPECT_FALSE(client.CallTool("slow", {{"seconds", 30}}, result, error, &cancel));
  canceller.join();
  EXPECT_EQ(error, mcp::kCancelledError);

  // The server saw the id of its slow request and then the notification for it.
  ASSERT_TRUE(WaitForFile(root_ / "started", 2000));
  const std::string request_id = ReadFile(root_ / "started");
  ASSERT_TRUE(WaitForFile(root_ / "cancelled", 2000)) << "notifications/cancelled never arrived";
  const std::string notification = ReadFile(root_ / "cancelled");
  const nlohmann::json params = nlohmann::json::parse(notification);
  ASSERT_TRUE(params.contains("requestId"));
  EXPECT_EQ(params["requestId"].dump(), request_id);
  EXPECT_TRUE(params.contains("reason"));
}

TEST_F(McpCancelTest, ClientStaysUsableAndDropsTheLateReply) {
  mcp::StdioClient client;
  StartClient(client);

  // The cancelled call's server reply arrives one second in, while the next call is waiting.
  std::atomic<bool> cancel{false};
  std::thread canceller([&cancel] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    cancel.store(true);
  });
  nlohmann::json result;
  std::string error;
  EXPECT_FALSE(client.CallTool("slow", {{"seconds", 1}, {"text", "late"}}, result, error,
                               &cancel));
  canceller.join();
  EXPECT_EQ(error, mcp::kCancelledError);

  // The late "late" reply must not be matched to this call.
  ASSERT_TRUE(client.CallTool("slow", {{"seconds", 2}, {"text", "fresh"}}, result, error))
      << error;
  EXPECT_EQ(mcp::RenderResult(result), "fresh");

  ASSERT_TRUE(client.CallTool("echo", {{"text", "after"}}, result, error)) << error;
  EXPECT_EQ(mcp::RenderResult(result), "after");
}

TEST_F(McpCancelTest, CallsWithoutACancelFlagKeepTheirBehaviour) {
  mcp::StdioClient client;
  StartClient(client, 500);
  std::atomic<bool> unset{false};
  nlohmann::json result;
  std::string error;
  ASSERT_TRUE(client.CallTool("echo", {{"text", "plain"}}, result, error, &unset)) << error;
  EXPECT_EQ(mcp::RenderResult(result), "plain");
  ASSERT_TRUE(client.CallTool("echo", {{"text", "nullptr"}}, result, error, nullptr)) << error;
  EXPECT_EQ(mcp::RenderResult(result), "nullptr");

  // Without a cancel the request timeout still ends a slow call.
  const auto began = std::chrono::steady_clock::now();
  EXPECT_FALSE(client.CallTool("slow", {{"seconds", 2}}, result, error));
  EXPECT_EQ(error, "timed out waiting for the MCP server.");
  EXPECT_GE(ElapsedMs(began), 400);
  EXPECT_LT(ElapsedMs(began), 1500);
  ASSERT_TRUE(client.CallTool("echo", {{"text", "again"}}, result, error)) << error;
  EXPECT_EQ(mcp::RenderResult(result), "again");
}

TEST_F(McpCancelTest, ServerToolReturnsAnErrorResultWhenTheTurnIsCancelled) {
  auto client = std::make_shared<mcp::StdioClient>();
  StartClient(*client);
  mcp::ToolDefinition definition;
  definition.name = "slow";
  definition.description = "Sleeps before replying";
  definition.input_schema = nlohmann::json{{"type", "object"}};

  std::atomic<bool> cancel{false};
  mcp::ServerTool tool(client, mcp::BuildToolName("fake", "slow"), definition, &cancel);
  std::thread canceller([&cancel] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    cancel.store(true);
  });
  const auto began = std::chrono::steady_clock::now();
  const agent_core::ToolResult result = tool.Execute({{"seconds", 30}});
  const long long elapsed = ElapsedMs(began);
  canceller.join();

  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.text, "MCP call cancelled.");
  EXPECT_LT(elapsed, 2000);
}

TEST_F(McpCancelTest, TurnCancelEndsAnMcpToolCallInsideTheTurn) {
  config::McpServerConfig fake;
  fake.name = "fake";
  fake.command = "python3";
  fake.args = {server_.string(), root_.string()};
  fake.timeout_seconds = 30;
  config_.mcp_servers.push_back(fake);

  TurnService service(config_, *store_);
  AssistantMessage call;
  call.content.push_back(
      ToolCallBlock{"g1", "mcp__fake__slow", {{"seconds", 30}}});
  call.stop_reason = StopReason::kToolUse;
  service.SetProviderFactory([call](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(
        new ScriptedProvider(std::vector<AssistantMessage>{call, Text("done")}));
  });

  TurnRequest request;
  request.prompt = "slow?";
  request.model = agent_runtime::ModelReference{"minimax", "MiniMax-M3.1-Flash", ""};
  request.workspace = workspace_;

  std::vector<agent_runtime::ToolResultMessage> tool_results;
  agent_core::TurnEvents events;
  events.on_tool_end = [&tool_results](const agent_runtime::ToolResultMessage& message) {
    tool_results.push_back(message);
  };

  std::atomic<bool> cancel{false};
  std::thread canceller([&cancel] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    cancel.store(true);
  });
  const auto began = std::chrono::steady_clock::now();
  const RunOutcome outcome = service.Run(request, events, &cancel);
  const long long elapsed = ElapsedMs(began);
  canceller.join();

  EXPECT_LT(elapsed, 2000) << "the Turn waited for the MCP sleep instead of the cancel";
  ASSERT_FALSE(tool_results.empty());
  bool found = false;
  for (const agent_runtime::ToolResultMessage& result : tool_results) {
    if (result.tool_call_id != "g1") continue;
    found = true;
    EXPECT_TRUE(result.is_error);
    EXPECT_NE(result.text.find("cancelled"), std::string::npos) << result.text;
  }
  EXPECT_TRUE(found);
  EXPECT_TRUE(WaitForFile(root_ / "cancelled", 2000));
}

}  // namespace
}  // namespace mcode::app
