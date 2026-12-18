#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "agent-core/tools.h"
#include "agent-core/turn_runner.h"
#include "agent-runtime/provider.h"
#include "agent-tools/builtin_tools.h"

namespace mcode::agent_core {
namespace fs = std::filesystem;
namespace {

using agent_runtime::AssistantMessage;
using agent_runtime::StopReason;
using agent_runtime::TextBlock;
using agent_runtime::ToolCallBlock;
using agent_runtime::ToolResultMessage;
using json = nlohmann::json;

// Upstream DATA cap: a child's structured data above 16 KiB is left out.
constexpr std::size_t kChildDataCapBytes = 16 * 1024;

AssistantMessage Reply(std::vector<agent_runtime::ContentBlock> content, StopReason reason) {
  AssistantMessage message;
  message.content = std::move(content);
  message.stop_reason = reason;
  message.model = "test-model";
  return message;
}

// Replies from a script: one tool call, then a final answer.
class ScriptedProvider : public agent_runtime::Provider {
 public:
  explicit ScriptedProvider(std::vector<AssistantMessage> script) : script_(std::move(script)) {}

  AssistantMessage Stream(const agent_runtime::ModelConfig&, const agent_runtime::Context&,
                          const agent_runtime::StreamCallbacks&) override {
    AssistantMessage next = script_.front();
    script_.erase(script_.begin());
    return next;
  }

 private:
  std::vector<AssistantMessage> script_;
};

// Stands in for run_code: it drives one child through the executor TurnRunner installs, so the
// child's result is projected by the real NestedCall::complete in turn_runner.cc.
class ProbeParent : public Tool, public NestedTool {
 public:
  ProbeParent() {
    definition_.name = "probe_parent";
    definition_.description = "Drives one nested child call.";
    definition_.schema = {{"type", "object"}};
  }
  const ToolDefinition& Definition() const override { return definition_; }
  void SetNestedToolExecutor(NestedToolExecutor executor) override {
    executor_ = std::move(executor);
  }
  ToolResult Execute(const json& arguments) override {
    NestedCall call = executor_(arguments.value("child", std::string()),
                                arguments.value("args", json::object()));
    if (call.settled) return {definition_.name, call.settled->dump(), false};
    const ToolResult output = call.execute();
    return {definition_.name, call.complete(output).dump(), false};
  }

 private:
  ToolDefinition definition_;
  NestedToolExecutor executor_;
};

// A child whose result is fixed by the test: `name` is what the projection keys on.
class FixedChild : public Tool {
 public:
  FixedChild(std::string name, std::string text, bool is_error)
      : text_(std::move(text)), is_error_(is_error) {
    definition_.name = std::move(name);
    definition_.description = "fixture";
    definition_.schema = {{"type", "object"}};
  }
  const ToolDefinition& Definition() const override { return definition_; }
  ToolResult Execute(const json&) override {
    return {definition_.name, text_, is_error_, false, {}};
  }

 private:
  ToolDefinition definition_;
  std::string text_;
  bool is_error_;
};

class PtcDataProjectionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static int counter = 0;
    root_ = fs::temp_directory_path() / ("mcode-ptc-data-" + std::to_string(getpid()) + "-" +
                                         std::to_string(++counter));
    fs::create_directories(root_);
    tools_.Add(std::make_unique<ProbeParent>());
    tools_.Add(agent_tools::MakeBashTool(root_));
    tools_.Add(agent_tools::MakeReadTool(root_));
    tools_.Add(std::make_unique<FixedChild>("echo", "hi", false));
    tools_.Add(std::make_unique<FixedChild>(
        "task_stop", "<task_stop status=\"stopped\">\nTask t-1 is stopped.\n</task_stop>", false));
    tools_.Add(std::make_unique<FixedChild>(
        "task_output", "<task_output status=\"running\">\n(no output yet)\n</task_output>", false));
    tools_.Add(std::make_unique<FixedChild>(
        "task_query", "- t-3 [subagent/completed] research (session_id=s-1)", false));
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  // Runs one child through the parent and returns the projected child result the parent got.
  // The registry keeps one fixture per child name, so a test names the child it needs.
  void RunChild(const std::string& child, const json& args, json& projected) {
    ScriptedProvider provider({
        Reply({ToolCallBlock{"p1", "probe_parent", json{{"child", child}, {"args", args}}}},
              StopReason::kToolUse),
        Reply({TextBlock{"done"}}, StopReason::kStop),
    });
    agent_runtime::Context context;
    const TurnResult result = RunTurn(provider, agent_runtime::ModelConfig{}, context, tools_,
                                      TurnEvents{}, TurnOptions{});
    ASSERT_EQ(result.status, TurnStatus::kSucceeded);
    ASSERT_GE(context.messages.size(), 2u);
    const auto& message = std::get<ToolResultMessage>(context.messages[1]);
    projected = json::parse(message.text, nullptr, false);
    ASSERT_TRUE(projected.is_object()) << message.text;
  }

  fs::path root_;
  ToolRegistry tools_;
};

TEST_F(PtcDataProjectionTest, BashFailureCarriesItsExitCodeAndKeepsItsOutput) {
  json projected;
  RunChild("bash", json{{"command", "printf boom; exit 3"}}, projected);

  EXPECT_EQ(projected["data"], (json{{"exitCode", 3}, {"timedOut", false}}));
  EXPECT_EQ(projected["status"], "failed");
  EXPECT_TRUE(projected["isError"].get<bool>());
  EXPECT_EQ(projected["output"], "boom\nCommand exited with code 3");
  EXPECT_EQ(projected["error"]["code"], "EXIT_3");
  EXPECT_EQ(projected["error"]["message"], "boom\nCommand exited with code 3");
  EXPECT_EQ(projected["truncation"]["truncated"], "unknown");
}

TEST_F(PtcDataProjectionTest, BashSuccessCarriesExitZeroAndNoError) {
  json projected;
  RunChild("bash", json{{"command", "printf ok"}}, projected);

  EXPECT_EQ(projected["data"], (json{{"exitCode", 0}, {"timedOut", false}}));
  EXPECT_EQ(projected["status"], "complete");
  EXPECT_FALSE(projected["isError"].get<bool>());
  EXPECT_EQ(projected["output"], "ok");
  EXPECT_FALSE(projected.contains("error"));
}

TEST_F(PtcDataProjectionTest, BashTimeoutReportsTimedOutWithoutAnExitCode) {
  json projected;
  RunChild("bash", json{{"command", "sleep 5"}, {"timeout_ms", 100}}, projected);

  EXPECT_EQ(projected["data"], (json{{"timedOut", true}}));
  EXPECT_TRUE(projected["isError"].get<bool>());
  EXPECT_EQ(projected["error"]["code"], "BASH_TIMEOUT");
  EXPECT_EQ(projected["output"], "Command timed out after 100ms");
}

TEST_F(PtcDataProjectionTest, BashTailTruncationSetsTruncated) {
  json projected;
  RunChild("bash", json{{"command", "seq 1 5000"}}, projected);

  EXPECT_EQ(projected["data"], (json{{"exitCode", 0}, {"timedOut", false}, {"truncated", true}}));
  EXPECT_FALSE(projected["isError"].get<bool>());
  EXPECT_EQ(projected["output"].get<std::string>().find(
                "[Output truncated: showing the last lines]\n"),
            0u);
}

TEST_F(PtcDataProjectionTest, ReadSuccessCarriesThePathItWasGiven) {
  std::ofstream(root_ / "notes.txt") << "alpha\nbeta\n";
  json projected;
  RunChild("read", json{{"path", "notes.txt"}}, projected);

  EXPECT_EQ(projected["data"], (json{{"path", "notes.txt"}}));
  EXPECT_FALSE(projected["isError"].get<bool>());
  EXPECT_NE(projected["output"].get<std::string>().find("alpha"), std::string::npos);
}

TEST_F(PtcDataProjectionTest, FailedReadCarriesNoData) {
  json projected;
  RunChild("read", json{{"path", "missing.txt"}}, projected);

  EXPECT_EQ(projected["data"], json::object());
  EXPECT_TRUE(projected["isError"].get<bool>());
}

TEST_F(PtcDataProjectionTest, TaskStopCarriesStatusAndTheTaskItResolved) {
  json projected;
  RunChild("task_stop", json{{"task_id", "t-1"}}, projected);

  EXPECT_EQ(projected["data"], (json{{"status", "stopped"}, {"taskId", "t-1"}}));
  EXPECT_FALSE(projected["isError"].get<bool>());
  EXPECT_EQ(projected["output"],
            "<task_stop status=\"stopped\">\nTask t-1 is stopped.\n</task_stop>");
}

TEST_F(PtcDataProjectionTest, TaskOutputCarriesItsStatusAndTaskId) {
  json projected;
  RunChild("task_output", json{{"task_id", "t-2"}}, projected);

  EXPECT_EQ(projected["data"], (json{{"status", "running"}, {"taskId", "t-2"}}));
}

TEST_F(PtcDataProjectionTest, SingleTaskQueryCarriesStatusFromItsRenderedLine) {
  json projected;
  RunChild("task_query", json{{"task_id", "t-3"}}, projected);

  EXPECT_EQ(projected["data"], (json{{"status", "completed"}, {"taskId", "t-3"}}));
}

TEST_F(PtcDataProjectionTest, TaskQueryListCarriesNoStatusOrTaskId) {
  json projected;
  RunChild("task_query", json::object(), projected);

  EXPECT_EQ(projected["data"], json::object());
}

TEST_F(PtcDataProjectionTest, NonWhitelistedToolKeepsAnEmptyDataObject) {
  json projected;
  RunChild("echo", json{{"text", "hi"}}, projected);

  EXPECT_EQ(projected["data"], json::object());
  EXPECT_EQ(projected["output"], "hi");
  EXPECT_FALSE(projected["isError"].get<bool>());
  EXPECT_EQ(projected["truncation"]["truncated"], "unknown");
  EXPECT_FALSE(projected["truncation"].contains("dataOmitted"));
}

TEST_F(PtcDataProjectionTest, OversizedDataIsOmittedAndFlaggedAsTruncated) {
  // The task id is the one data field a caller controls, so it can push data past the cap.
  const std::string huge_id(kChildDataCapBytes, 'x');
  json projected;
  RunChild("task_stop", json{{"task_id", huge_id}}, projected);

  EXPECT_FALSE(projected.contains("data"));
  EXPECT_EQ(projected["truncation"]["dataOmitted"], true);
  EXPECT_EQ(projected["truncation"]["truncated"], "unknown");
  EXPECT_EQ(projected["status"], "complete");
  EXPECT_FALSE(projected["isError"].get<bool>());
  EXPECT_EQ(projected["output"],
            "<task_stop status=\"stopped\">\nTask t-1 is stopped.\n</task_stop>");
}

TEST_F(PtcDataProjectionTest, DataExactlyAtTheCapIsKept) {
  // {"status":"stopped","taskId":<id>} must measure exactly 16 KiB when dumped.
  const std::size_t base = json{{"status", "stopped"}, {"taskId", ""}}.dump().size();
  const std::string at_cap(kChildDataCapBytes - base, 'x');
  json projected;
  RunChild("task_stop", json{{"task_id", at_cap}}, projected);

  ASSERT_TRUE(projected.contains("data"));
  EXPECT_EQ(projected["data"].dump().size(), kChildDataCapBytes);
  EXPECT_FALSE(projected["truncation"].contains("dataOmitted"));
}

}  // namespace
}  // namespace mcode::agent_core
