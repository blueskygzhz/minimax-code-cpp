#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include "agent-modules/acp-tool/acp_tool.h"
#include "agent-modules/acp-tool/runtime.h"

namespace mcode::agent_modules::acp_tool {
namespace {

namespace fs = std::filesystem;

class AcpToolTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-acp-tool-" + std::to_string(getpid()));
    fs::remove_all(root_);
    fs::create_directories(root_);
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  std::string WriteScript(const std::string& name, const std::string& body) {
    const fs::path path = root_ / name;
    {
      std::ofstream out(path);
      out << "#!/bin/sh\n" << body << "\n";
    }
    chmod(path.c_str(), 0755);
    return path.string();
  }

  // A minimal ACP agent: answers initialize, session/new and session/prompt. Every incoming
  // line is appended to $1; the prompt answer streams two text chunks.
  std::string ResponderScript() {
    return WriteScript("responder.sh", R"SH(
log="$1"
while IFS= read -r line; do
  printf '%s\n' "$line" >> "$log"
  id=$(printf '%s\n' "$line" | sed -n 's/^{"id":\([0-9][0-9]*\),.*/\1/p')
  case "$line" in
    *'"method":"initialize"'*)
      printf '{"jsonrpc":"2.0","id":%s,"result":{"protocolVersion":1}}\n' "$id"
      ;;
    *'"method":"session/new"'*)
      printf '{"jsonrpc":"2.0","id":%s,"result":{"sessionId":"stub-session"}}\n' "$id"
      ;;
    *'"method":"session/prompt"'*)
      printf '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"stub-session","update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"hello "}}}}\n'
      printf '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"stub-session","update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"from stub"}}}}\n'
      printf '{"jsonrpc":"2.0","id":%s,"result":{"stopReason":"end_turn"}}\n' "$id"
      ;;
  esac
done
)SH");
  }

  // A minimal ACP agent that holds the prompt until it receives session/cancel.
  std::string CancelScript() {
    return WriteScript("cancel.sh", R"SH(
started="$1"
cancelled="$2"
prompt_id=
while IFS= read -r line; do
  id=$(printf '%s\n' "$line" | sed -n 's/^{"id":\([0-9][0-9]*\),.*/\1/p')
  case "$line" in
    *'"method":"initialize"'*)
      printf '{"jsonrpc":"2.0","id":%s,"result":{"protocolVersion":1}}\n' "$id"
      ;;
    *'"method":"session/new"'*)
      printf '{"jsonrpc":"2.0","id":%s,"result":{"sessionId":"stub-session"}}\n' "$id"
      ;;
    *'"method":"session/prompt"'*)
      prompt_id=$id
      printf 'started\n' > "$started"
      printf '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"stub-session","update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"partial"}}}}\n'
      ;;
    *'"method":"session/cancel"'*)
      printf 'cancel\n' > "$cancelled"
      printf '{"jsonrpc":"2.0","id":%s,"result":{"stopReason":"cancelled"}}\n' "$prompt_id"
      ;;
  esac
done
)SH");
  }

  // A minimal ACP agent that asks for permission mid-prompt and records the client's answer.
  std::string PermissionScript() {
    return WriteScript("permission.sh", R"SH(
reply_file="$1"
while IFS= read -r line; do
  id=$(printf '%s\n' "$line" | sed -n 's/^{"id":\([0-9][0-9]*\),.*/\1/p')
  case "$line" in
    *'"method":"initialize"'*)
      printf '{"jsonrpc":"2.0","id":%s,"result":{"protocolVersion":1}}\n' "$id"
      ;;
    *'"method":"session/new"'*)
      printf '{"jsonrpc":"2.0","id":%s,"result":{"sessionId":"stub-session"}}\n' "$id"
      ;;
    *'"method":"session/prompt"'*)
      printf '{"jsonrpc":"2.0","id":99,"method":"session/request_permission","params":{"sessionId":"stub-session","toolCall":{"toolCallId":"call_1"},"options":[{"optionId":"deny","name":"Deny","kind":"reject_once"},{"optionId":"allow","name":"Allow","kind":"allow_once"}]}}\n'
      IFS= read -r reply
      printf '%s\n' "$reply" > "$reply_file"
      printf '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"stub-session","update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"done"}}}}\n'
      printf '{"jsonrpc":"2.0","id":%s,"result":{"stopReason":"end_turn"}}\n' "$id"
      ;;
  esac
done
)SH");
  }

  bool WaitForFile(const fs::path& path, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!fs::exists(path)) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
  }

  std::string ReadFile(const fs::path& path) const {
    std::ifstream in(path);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
  }

  fs::path root_;
};

TEST_F(AcpToolTest, DefinitionExposesConfiguredAgents) {
  AcpRuntime runtime({AcpAgent{"helper", {"/bin/true"}, ""}});
  const std::unique_ptr<agent_core::Tool> tool = MakeAcpTool(&runtime, root_.string(), nullptr);
  const agent_core::ToolDefinition& definition = tool->Definition();
  EXPECT_EQ(definition.name, "acp");
  EXPECT_EQ(definition.execution_mode, agent_core::ToolExecutionMode::kSequential);
  EXPECT_EQ(definition.schema["additionalProperties"], false);
  EXPECT_EQ(definition.schema["required"],
            nlohmann::json::array({"description", "prompt", "agent_name"}));
  EXPECT_NE(definition.description.find("Configured ACP agents: helper."), std::string::npos);
}

TEST_F(AcpToolTest, MissingArgumentsAreRejected) {
  AcpRuntime runtime({});
  const std::unique_ptr<agent_core::Tool> tool = MakeAcpTool(&runtime, root_.string(), nullptr);

  agent_core::ToolResult result = tool->Execute(nlohmann::json::object());
  EXPECT_TRUE(result.is_error);
  EXPECT_NE(result.text.find("description is required."), std::string::npos);

  result = tool->Execute({{"description", "x"}, {"agent_name", "helper"}});
  EXPECT_TRUE(result.is_error);
  EXPECT_NE(result.text.find("prompt is required."), std::string::npos);

  result = tool->Execute({{"description", "x"}, {"prompt", "y"}});
  EXPECT_TRUE(result.is_error);
  EXPECT_NE(result.text.find("code=\"AGENT_NAME_REQUIRED\""), std::string::npos);
}

TEST_F(AcpToolTest, UnknownAgentIsReported) {
  AcpRuntime runtime({});
  const std::unique_ptr<agent_core::Tool> tool = MakeAcpTool(&runtime, root_.string(), nullptr);
  const agent_core::ToolResult result = tool->Execute(
      {{"description", "x"}, {"prompt", "y"}, {"agent_name", "missing"}});
  EXPECT_TRUE(result.is_error);
  EXPECT_NE(result.text.find("code=\"AGENT_NOT_FOUND\""), std::string::npos);
  EXPECT_NE(result.text.find("Agent not found: missing"), std::string::npos);
}

TEST_F(AcpToolTest, RunsAPromptThroughTheStubAgent) {
  const fs::path log = root_ / "prompt.log";
  const std::string script = ResponderScript();
  AcpRuntime runtime(
      {AcpAgent{"stub", {"/bin/sh", script, log.string()}, root_.string()}});
  const std::unique_ptr<agent_core::Tool> tool = MakeAcpTool(&runtime, root_.string(), nullptr);

  const agent_core::ToolResult result = tool->Execute(
      {{"description", "ask stub"}, {"prompt", "hello acp"}, {"agent_name", "stub"}});
  EXPECT_FALSE(result.is_error);
  EXPECT_EQ(result.tool_name, "acp");
  EXPECT_EQ(result.text.rfind("<acp_result", 0), 0u);
  EXPECT_NE(result.text.find("run_status: succeeded"), std::string::npos);
  EXPECT_NE(result.text.find("final_text:\nhello from stub"), std::string::npos);
  EXPECT_NE(result.text.find("agent_name=\"stub\""), std::string::npos);
  EXPECT_NE(result.text.find("session_id=\"stub-session\""), std::string::npos);

  const std::string seen = ReadFile(log);
  EXPECT_NE(seen.find("\"method\":\"session/new\""), std::string::npos);
  EXPECT_NE(seen.find("\"cwd\":\"" + root_.string() + "\""), std::string::npos);
  EXPECT_NE(seen.find("\"method\":\"session/prompt\""), std::string::npos);
  EXPECT_NE(seen.find("\"text\":\"hello acp\""), std::string::npos);
}

TEST_F(AcpToolTest, CancelStopsTheRunningCall) {
  const fs::path started = root_ / "started";
  const fs::path cancelled = root_ / "cancelled";
  const std::string script = CancelScript();
  AcpRuntime runtime(
      {AcpAgent{"stub", {"/bin/sh", script, started.string(), cancelled.string()}, ""}});
  std::string error;
  std::string error_code;
  const std::string call_id = runtime.Start("stub", "wait", root_.string(), error, &error_code);
  ASSERT_FALSE(call_id.empty()) << error;
  ASSERT_TRUE(WaitForFile(started, 5000));
  runtime.Cancel(call_id);
  EXPECT_TRUE(runtime.WaitFor(call_id, 1000));
  const std::optional<AcpCallOutcome> outcome = runtime.OutcomeOf(call_id);
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome->status, AcpCallStatus::kStopped);
  EXPECT_EQ(outcome->final_text, "partial");
  EXPECT_TRUE(fs::exists(cancelled));
}

TEST_F(AcpToolTest, ToolStopsTheCallWhenTheTurnIsCancelled) {
  const fs::path started = root_ / "started";
  const fs::path cancelled = root_ / "cancelled";
  const std::string script = CancelScript();
  AcpRuntime runtime(
      {AcpAgent{"stub", {"/bin/sh", script, started.string(), cancelled.string()}, ""}});
  std::atomic<bool> cancel{false};
  const std::unique_ptr<agent_core::Tool> tool =
      MakeAcpTool(&runtime, root_.string(), &cancel);

  agent_core::ToolResult result;
  std::thread runner([&] {
    result = tool->Execute({{"description", "wait"}, {"prompt", "wait"}, {"agent_name", "stub"}});
  });
  ASSERT_TRUE(WaitForFile(started, 5000));
  cancel.store(true);
  runner.join();
  EXPECT_TRUE(result.is_error);
  EXPECT_NE(result.text.find("run_status: aborted"), std::string::npos);
  EXPECT_TRUE(fs::exists(cancelled));
}

TEST_F(AcpToolTest, PermissionRequestsFailClosed) {
  const fs::path reply = root_ / "permission-reply.json";
  const std::string script = PermissionScript();
  AcpRuntime runtime({AcpAgent{"stub", {"/bin/sh", script, reply.string()}, root_.string()}});
  const std::unique_ptr<agent_core::Tool> tool = MakeAcpTool(&runtime, root_.string(), nullptr);

  const agent_core::ToolResult result =
      tool->Execute({{"description", "ask"}, {"prompt", "go"}, {"agent_name", "stub"}});
  EXPECT_FALSE(result.is_error);
  EXPECT_NE(result.text.find("final_text:\ndone"), std::string::npos);

  const nlohmann::json answer = nlohmann::json::parse(ReadFile(reply), nullptr, false);
  ASSERT_TRUE(answer.is_object());
  EXPECT_EQ(answer["id"], 99);
  EXPECT_EQ(answer["result"]["outcome"]["outcome"], "selected");
  EXPECT_EQ(answer["result"]["outcome"]["optionId"], "deny");
}

}  // namespace
}  // namespace mcode::agent_modules::acp_tool
