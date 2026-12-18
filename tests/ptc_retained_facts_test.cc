#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "agent-core/tools.h"
#include "agent-core/turn_runner.h"
#include "agent-runtime/provider.h"
#include "agent-tools/builtin_tools.h"
#include "agent-tools/ptc_tool.h"

namespace mcode::agent_core {
namespace fs = std::filesystem;
namespace {

using agent_runtime::AssistantMessage;
using agent_runtime::StopReason;
using agent_runtime::TextBlock;
using agent_runtime::ToolCallBlock;
using agent_runtime::ToolResultMessage;
using json = nlohmann::json;

AssistantMessage Reply(std::vector<agent_runtime::ContentBlock> content, StopReason reason) {
  AssistantMessage message;
  message.content = std::move(content);
  message.stop_reason = reason;
  message.model = "test-model";
  return message;
}

// Replies from a script: the run_code call, then a final answer.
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

// A child with a fixed result: a failure, an image, or a plain success.
class FixtureChild : public Tool {
 public:
  FixtureChild(std::string name, ToolResult result) : result_(std::move(result)) {
    definition_.name = std::move(name);
    definition_.description = "fixture";
    definition_.schema = {{"type", "object"}};
  }
  const ToolDefinition& Definition() const override { return definition_; }
  ToolResult Execute(const json&) override { return result_; }

 private:
  ToolDefinition definition_;
  ToolResult result_;
};

// run_code as the Turn sees it: the real tool, with its last result kept for the assertions. It
// forwards the nested-tool surface, so the Turn's executor reaches the real run_code.
class CapturingRunCode : public Tool, public NestedTool {
 public:
  explicit CapturingRunCode(std::unique_ptr<Tool> inner)
      : inner_(std::move(inner)), nested_(dynamic_cast<NestedTool*>(inner_.get())) {}

  const ToolDefinition& Definition() const override { return inner_->Definition(); }
  ToolResult Execute(const json& arguments) override {
    last_ = inner_->Execute(arguments);
    return last_;
  }
  void SetNestedToolExecutor(NestedToolExecutor executor) override {
    nested_->SetNestedToolExecutor(std::move(executor));
  }
  void SetNestedToolReply(std::uint64_t reply_key) override {
    nested_->SetNestedToolReply(reply_key);
  }
  void BeginNestedAdmission() override { nested_->BeginNestedAdmission(); }
  void EndNestedAdmission() override { nested_->EndNestedAdmission(); }
  void ExtendNestedDeadline(const std::string& name, const json& arguments) override {
    nested_->ExtendNestedDeadline(name, arguments);
  }

  const ToolResult& last() const { return last_; }

 private:
  std::unique_ptr<Tool> inner_;
  NestedTool* nested_;
  ToolResult last_;
};

// Sets an environment variable for one test and restores the previous value after it.
class ScopedEnv {
 public:
  explicit ScopedEnv(const char* name) : name_(name) {
    const char* old = std::getenv(name);
    if (old != nullptr) {
      had_ = true;
      previous_ = old;
    }
  }
  ~ScopedEnv() {
    if (had_) {
      setenv(name_, previous_.c_str(), 1);
    } else {
      unsetenv(name_);
    }
  }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;
  void Set(const std::string& value) { setenv(name_, value.c_str(), 1); }

 private:
  const char* name_;
  bool had_ = false;
  std::string previous_;
};

// The retained facts of run_code's envelope, or an empty array when there is no envelope.
json RetainedFacts(const ToolResult& result) {
  if (!result.details.is_object() || !result.details.contains("ptc")) return json::array();
  return result.details["ptc"].value("retained_facts", json::array());
}

// The first fact of `kind`, or null.
json FindFact(const ToolResult& result, const std::string& kind) {
  for (const json& fact : RetainedFacts(result)) {
    if (fact.value("kind", std::string()) == kind) return fact;
  }
  return nullptr;
}

std::string Repeat(const std::string& unit, std::size_t times) {
  std::string out;
  for (std::size_t i = 0; i < times; ++i) out += unit;
  return out;
}

class PtcRetainedFactsTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static int counter = 0;
    root_ = fs::temp_directory_path() / ("mcode-ptc-facts-" + std::to_string(getpid()) + "-" +
                                         std::to_string(++counter));
    fs::create_directories(root_);
    node_.Set("/bin/sh");
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  // A fake PTC worker: a shell script in place of the Node worker. It prints the lines in `before`
  // (the program up to its first child call), waits for the host's answer when `await_answer` is
  // set, then prints `after`. Both are JSON lines.
  void UseWorker(const std::vector<json>& before, const std::vector<json>& after,
                 bool await_answer) {
    const fs::path before_path = root_ / "worker-before.jsonl";
    const fs::path after_path = root_ / "worker-after.jsonl";
    WriteLines(before_path, before);
    WriteLines(after_path, after);
    const fs::path script = root_ / "ptc-worker.sh";
    std::ofstream(script) << "#!/bin/sh\n"
                          << "IFS= read -r start\n"
                          << "cat '" << before_path.string() << "'\n"
                          << (await_answer ? "IFS= read -r answer\n" : "")
                          << "cat '" << after_path.string() << "'\n";
    worker_.Set(script.string());
  }

  // Runs one program through a Turn: the model calls run_code, which calls the children the worker
  // asked for. Returns the run_code result, the child call ids in the order the Turn started them,
  // and run_code's tool-result message in the transcript.
  struct Outcome {
    TurnResult turn;
    ToolResult run_code;
    ToolResultMessage outer;
    std::vector<ToolCallBlock> children;
  };

  Outcome RunProgram() {
    ToolRegistry tools;
    auto run_code = std::make_unique<CapturingRunCode>(agent_tools::MakeRunCodeTool(
        root_, {"bash", "read", "fixture_fail", "fixture_media", "fixture_ok"}));
    CapturingRunCode* captured = run_code.get();
    tools.Add(std::move(run_code));
    tools.Add(agent_tools::MakeBashTool(root_));
    tools.Add(agent_tools::MakeReadTool(root_));
    tools.Add(std::make_unique<FixtureChild>(
        "fixture_fail", ToolResult{"fixture_fail", Repeat("\xc3\xa9", 250), true, false,
                                   "E_FIXTURE"}));
    ToolResult media;
    media.tool_name = "fixture_media";
    media.text = "chart";
    media.media = json::array({json{{"mime", "image/png"}, {"data_base64", "iVBORw0KGgo="}}});
    tools.Add(std::make_unique<FixtureChild>("fixture_media", media));
    tools.Add(std::make_unique<FixtureChild>(
        "fixture_ok", ToolResult{"fixture_ok", "ok", false}));

    ScriptedProvider provider({
        Reply({ToolCallBlock{"p1", "run_code",
                             json{{"code", "return 1;"}, {"description", "retained facts"}}}},
              StopReason::kToolUse),
        Reply({TextBlock{"done"}}, StopReason::kStop),
    });
    TurnEvents events;
    Outcome outcome;
    events.on_tool_start = [&outcome](const ToolCallBlock& call) {
      if (call.name != "run_code") outcome.children.push_back(call);
    };
    agent_runtime::Context context;
    outcome.turn = RunTurn(provider, agent_runtime::ModelConfig{}, context, tools, events,
                           TurnOptions{});
    outcome.run_code = captured->last();
    if (context.messages.size() >= 2) {
      outcome.outer = std::get<ToolResultMessage>(context.messages[1]);
    }
    return outcome;
  }

  static json ToolCallLine(const std::string& name, const json& args) {
    return json{{"type", "tool_call"},
                {"requestId", "ptc-1"},
                {"name", name},
                {"argsJson", args.dump()}};
  }

  static json ReadyLine() { return json{{"type", "ready"}}; }

  static json CompletedLine() { return json{{"type", "completed"}, {"valueJson", "1"}}; }

  fs::path root_;
  ScopedEnv node_{"MINIMAX_NODE"};
  ScopedEnv worker_{"MINIMAX_PTC_WORKER_SCRIPT"};

 private:
  static void WriteLines(const fs::path& path, const std::vector<json>& lines) {
    std::ofstream out(path);
    for (const json& line : lines) out << line.dump() << '\n';
  }
};

TEST_F(PtcRetainedFactsTest, TruncatedChildOutputRecordsATruncationFactWithItsCallId) {
  UseWorker({ReadyLine(), ToolCallLine("bash", json{{"command", "seq 1 5000"}})},
            {CompletedLine()}, /*await_answer=*/true);

  const Outcome run = RunProgram();

  ASSERT_EQ(run.children.size(), 1u);
  const json fact = FindFact(run.run_code, "truncation");
  ASSERT_FALSE(fact.is_null()) << run.run_code.details.dump();
  EXPECT_EQ(fact["tool"], "bash");
  EXPECT_EQ(fact["tool_call_id"], run.children[0].id);
  EXPECT_EQ(fact["truncated"], true);
}

TEST_F(PtcRetainedFactsTest, FailedBashChildRecordsItsExitCode) {
  UseWorker({ReadyLine(), ToolCallLine("bash", json{{"command", "printf boom; exit 3"}})},
            {CompletedLine()}, /*await_answer=*/true);

  const Outcome run = RunProgram();

  ASSERT_EQ(run.children.size(), 1u);
  const json exit_fact = FindFact(run.run_code, "bash_exit");
  ASSERT_FALSE(exit_fact.is_null()) << run.run_code.details.dump();
  EXPECT_EQ(exit_fact["exitCode"], 3);
  EXPECT_EQ(exit_fact["tool_call_id"], run.children[0].id);
  // The same call is also a failed child, under the same id.
  const json error_fact = FindFact(run.run_code, "child_error");
  ASSERT_FALSE(error_fact.is_null());
  EXPECT_EQ(error_fact["code"], "EXIT_3");
  EXPECT_EQ(error_fact["tool_call_id"], run.children[0].id);
}

TEST_F(PtcRetainedFactsTest, ChildErrorMessageIsCappedAtTwoHundredCharacters) {
  // 250 two-byte characters: the message keeps the first 200 characters, not 200 bytes.
  UseWorker({ReadyLine(), ToolCallLine("fixture_fail", json::object())}, {CompletedLine()},
            /*await_answer=*/true);

  const Outcome run = RunProgram();

  ASSERT_EQ(run.children.size(), 1u);
  const json fact = FindFact(run.run_code, "child_error");
  ASSERT_FALSE(fact.is_null()) << run.run_code.details.dump();
  EXPECT_EQ(fact["code"], "E_FIXTURE");
  EXPECT_EQ(fact["tool_call_id"], run.children[0].id);
  EXPECT_EQ(fact["message"].get<std::string>(), Repeat("\xc3\xa9", 200));
}

TEST_F(PtcRetainedFactsTest, OuterLimitRecordsDeliveryIncomplete) {
  // The program fails with a message too large for the outer result, which cannot be cut.
  UseWorker({ReadyLine()},
            {json{{"type", "failed"},
                  {"error", {{"code", "guest_error"}, {"message", std::string(70000, 'x')}}}}},
            /*await_answer=*/false);

  const Outcome run = RunProgram();

  EXPECT_TRUE(run.run_code.is_error);
  EXPECT_NE(run.run_code.text.find("PTC_DELIVERY_INCOMPLETE"), std::string::npos);
  const json fact = FindFact(run.run_code, "delivery_incomplete");
  ASSERT_FALSE(fact.is_null()) << run.run_code.details.dump();
  EXPECT_EQ(fact["reason"], "outer_limit");
}

TEST_F(PtcRetainedFactsTest, ChildImageIsAttachedToTheOuterResultAndTheTurnToolResult) {
  // The read tool does not return images, so the child is a fixture that attaches one.
  UseWorker({ReadyLine(), ToolCallLine("fixture_media", json::object())}, {CompletedLine()},
            /*await_answer=*/true);

  const Outcome run = RunProgram();

  const json expected =
      json::array({json{{"mime", "image/png"}, {"data_base64", "iVBORw0KGgo="}}});
  EXPECT_EQ(run.run_code.media, expected);
  EXPECT_EQ(run.outer.media, expected);
  EXPECT_FALSE(run.run_code.is_error) << run.run_code.text;
}

TEST_F(PtcRetainedFactsTest, SuccessfulChildLeavesTheEnvelopeWithoutFactsOrMedia) {
  UseWorker({ReadyLine(), ToolCallLine("fixture_ok", json::object())}, {CompletedLine()},
            /*await_answer=*/true);

  const Outcome run = RunProgram();

  ASSERT_TRUE(run.run_code.details.is_object()) << "run_code must carry the PTC envelope";
  EXPECT_EQ(run.run_code.details["ptc"]["version"], 1);
  EXPECT_EQ(run.run_code.details["ptc"]["child_calls"], 1);
  EXPECT_EQ(run.run_code.details["ptc"]["retained_facts"], json::array());
  EXPECT_TRUE(run.run_code.media.is_null());
  EXPECT_TRUE(run.outer.media.is_null());
}

}  // namespace
}  // namespace mcode::agent_core
