#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "agent-modules/subagent/runtime.h"
#include "agent-modules/subagent/task_tool.h"

namespace mcode::agent_modules::subagent {
namespace {

// A host whose one child answers from `outcome`.
class ScriptedHost {
 public:
  explicit ScriptedHost(ChildOutcome outcome) : outcome_(std::move(outcome)) {}

  Runner Make() {
    Runner runner;
    runner.create_session = [this](const std::string& parent_session_id, const std::string& title,
                                   const std::string& agent_name, std::string&) {
      parents.push_back(parent_session_id);
      titles.push_back(title);
      agents.push_back(agent_name);
      return "child-1";
    };
    runner.run = [this](const ChildSpec& spec) {
      ran.store(true);
      return outcome_;
    };
    runner.cancel = [](const std::string&) { return true; };
    runner.live_status = [](const std::string&) { return std::nullopt; };
    return runner;
  }

  std::atomic<bool> ran{false};
  std::vector<std::string> parents;
  std::vector<std::string> titles;
  std::vector<std::string> agents;

 private:
  ChildOutcome outcome_;
};

ChildOutcome Completed(const std::string& text) {
  ChildOutcome outcome;
  outcome.status = AgentStatus::kCompleted;
  outcome.final_text = text;
  return outcome;
}

nlohmann::json TaskInput(const std::string& description, const std::string& prompt,
                         const std::string& agent_name) {
  return nlohmann::json{
      {"description", description}, {"prompt", prompt}, {"agent_name", agent_name}};
}

TEST(SubagentTaskToolTest, DefinitionMatchesTheReferenceTool) {
  ScriptedHost host(Completed(""));
  DelegationRuntime runtime(host.Make());
  const std::unique_ptr<agent_core::Tool> tool = MakeTaskTool(&runtime, "root", nullptr);
  const agent_core::ToolDefinition& definition = tool->Definition();
  EXPECT_EQ(definition.name, "task");
  EXPECT_EQ(definition.execution_mode, agent_core::ToolExecutionMode::kSequential);
  const std::string description = definition.description;
  EXPECT_EQ(description.rfind("Launch a fresh child Agent for one concrete, bounded subtask.", 0),
            0u);
  EXPECT_NE(description.find("## Choosing a role"), std::string::npos);
  EXPECT_NE(description.find("- explore — Read-only mapping"), std::string::npos);
  EXPECT_EQ(definition.schema["additionalProperties"], false);
  EXPECT_EQ(definition.schema["required"],
            nlohmann::json::array({"description", "prompt", "agent_name"}));
  EXPECT_EQ(definition.schema["properties"]["run_in_background"]["type"], "boolean");
  EXPECT_EQ(definition.schema["properties"]["model"]["minLength"], 1);
  EXPECT_TRUE(definition.schema["properties"].contains("effort"));
}

TEST(SubagentTaskToolTest, GeneratedDescriptionsIncludeTheirCompleteTails) {
  const std::string task_description = TaskToolDescription();
  EXPECT_NE(task_description.find("## Context and results"), std::string::npos);
  EXPECT_NE(task_description.find("## Execution and continuation"), std::string::npos);
  constexpr char kTaskTail[] = "Start a new task for independent work needing fresh context.";
  ASSERT_GE(task_description.size(), sizeof(kTaskTail) - 1);
  EXPECT_EQ(task_description.compare(task_description.size() - (sizeof(kTaskTail) - 1),
                                     sizeof(kTaskTail) - 1, kTaskTail),
            0);

  const std::string append_description = TaskAppendToolDescription();
  EXPECT_NE(append_description.find("An activated append can return SUBAGENT_CONCURRENCY_LIMIT"),
            std::string::npos);
  constexpr char kAppendTail[] = "session_send to reach a Session by session_id instead.";
  ASSERT_GE(append_description.size(), sizeof(kAppendTail) - 1);
  EXPECT_EQ(append_description.compare(append_description.size() - (sizeof(kAppendTail) - 1),
                                       sizeof(kAppendTail) - 1, kAppendTail),
            0);
}

TEST(SubagentTaskToolTest, RunsTheChildInTheForegroundAndReportsItsAnswer) {
  ScriptedHost host(Completed("the child answer"));
  DelegationRuntime runtime(host.Make());
  const std::unique_ptr<agent_core::Tool> tool = MakeTaskTool(&runtime, "root", nullptr);

  const agent_core::ToolResult result =
      tool->Execute(TaskInput("look around", "do the thing", "worker"));
  EXPECT_FALSE(result.is_error);
  EXPECT_EQ(result.tool_name, "task");
  EXPECT_EQ(result.text.rfind("<task_result task_id=\"task_", 0), 0u);
  EXPECT_NE(result.text.find(" session_id=\"child-1\">"), std::string::npos);
  EXPECT_NE(result.text.find("run_status: succeeded"), std::string::npos);
  EXPECT_NE(result.text.find("requested_agent_name: worker"), std::string::npos);
  EXPECT_NE(result.text.find("resolved_agent_name: worker"), std::string::npos);
  EXPECT_NE(result.text.find("model_verdict: missing"), std::string::npos);
  EXPECT_NE(result.text.find("file_change_limitations: best-effort observation only"),
            std::string::npos);
  EXPECT_NE(result.text.find("final_text:\nthe child answer"), std::string::npos);
  EXPECT_NE(result.text.find("error_message: "), std::string::npos);
  EXPECT_EQ(result.text.compare(result.text.size() - 14, 14, "</task_result>"), 0);
  EXPECT_EQ(host.parents, std::vector<std::string>{"root"});
  EXPECT_EQ(host.titles, std::vector<std::string>{"look around"});
  EXPECT_EQ(host.agents, std::vector<std::string>{"worker"});
}

TEST(SubagentTaskToolTest, RefusesBackgroundExecutionWithoutNativeTaskOutput) {
  ScriptedHost host(Completed("unused"));
  DelegationRuntime runtime(host.Make());
  const std::unique_ptr<agent_core::Tool> tool = MakeTaskTool(&runtime, "root", nullptr);

  nlohmann::json input = TaskInput("look around", "do the thing", "worker");
  input["run_in_background"] = true;
  const agent_core::ToolResult result = tool->Execute(input);
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.text,
            "<task_error>Background task execution requires native task_output. This Turn is "
            "missing task_output, so asynchronous task execution cannot be started. Set "
            "run_in_background=false to run the task in the foreground.</task_error>");
  EXPECT_TRUE(host.titles.empty());
}

TEST(SubagentTaskToolTest, AFailedChildBecomesATaskError) {
  ChildOutcome failed;
  failed.status = AgentStatus::kFailed;
  failed.error_message = "the model rejected the request";
  ScriptedHost host(failed);
  DelegationRuntime runtime(host.Make());
  const std::unique_ptr<agent_core::Tool> tool = MakeTaskTool(&runtime, "root", nullptr);

  const agent_core::ToolResult result =
      tool->Execute(TaskInput("look around", "do the thing", "explore"));
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.text.rfind("<task_error task_id=\"task_", 0), 0u);
  EXPECT_NE(result.text.find(" session_id=\"child-1\">"), std::string::npos);
  EXPECT_NE(result.text.find("run_status: failed"), std::string::npos);
  EXPECT_NE(result.text.find("error_message: the model rejected the request"), std::string::npos);
  EXPECT_EQ(result.text.compare(result.text.size() - 13, 13, "</task_error>"), 0);
}

TEST(SubagentTaskToolTest, AMissingPromptFailsBeforeAnythingStarts) {
  ScriptedHost host(Completed("unused"));
  DelegationRuntime runtime(host.Make());
  const std::unique_ptr<agent_core::Tool> tool = MakeTaskTool(&runtime, "root", nullptr);
  const agent_core::ToolResult result = tool->Execute(TaskInput("look around", "", "worker"));
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.text, "<task_error>prompt is required.</task_error>");
  EXPECT_TRUE(host.titles.empty());
}

TEST(SubagentTaskToolTest, CancellingTheParentStopsTheChild) {
  Runner runner;
  std::atomic<bool> child_cancelled{false};
  runner.create_session = [](const std::string&, const std::string&, const std::string&,
                             std::string&) { return std::string("child-1"); };
  runner.run = [&child_cancelled](const ChildSpec&) {
    for (int i = 0; i < 400 && !child_cancelled.load(); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ChildOutcome outcome;
    outcome.status = child_cancelled.load() ? AgentStatus::kStopped : AgentStatus::kFailed;
    return outcome;
  };
  runner.cancel = [&child_cancelled](const std::string&) {
    child_cancelled.store(true);
    return true;
  };
  runner.live_status = [](const std::string&) { return std::nullopt; };
  DelegationRuntime runtime(runner);

  std::atomic<bool> parent_cancelled{false};
  const std::unique_ptr<agent_core::Tool> tool =
      MakeTaskTool(&runtime, "root", &parent_cancelled);
  std::thread stopper([&parent_cancelled] {
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    parent_cancelled.store(true);
  });
  const agent_core::ToolResult result =
      tool->Execute(TaskInput("look around", "do the thing", "worker"));
  stopper.join();
  EXPECT_TRUE(result.is_error);
  EXPECT_NE(result.text.find("run_status: aborted"), std::string::npos);
}


TEST(SubagentTaskToolTest, AnUnknownAgentIsRefusedWithTheReferenceCode) {
  ScriptedHost host(Completed(""));
  DelegationRuntime runtime(host.Make());
  const std::unique_ptr<agent_core::Tool> tool = MakeTaskTool(&runtime, "root", nullptr);
  const agent_core::ToolResult result =
      tool->Execute(TaskInput("look around", "do the thing", "nobody"));
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.text,
            "<task_error code=\"AGENT_NOT_FOUND\">Agent not found: nobody</task_error>");
  EXPECT_TRUE(host.titles.empty());

  // `agent:<stable-name>` addresses a custom Agent, and this repository has none.
  const agent_core::ToolResult prefixed =
      tool->Execute(TaskInput("look around", "do the thing", "agent:nobody"));
  EXPECT_EQ(prefixed.text,
            "<task_error code=\"AGENT_NOT_FOUND\">Agent not found: nobody</task_error>");

  const agent_core::ToolResult empty =
      tool->Execute(TaskInput("look around", "do the thing", " "));
  EXPECT_EQ(empty.text, "<task_error code=\"AGENT_NAME_REQUIRED\">Agent name is required.</task_error>");
}

TEST(SubagentTaskToolTest, TheCanonicalRolesAndPrimaryAliasesResolve) {
  ScriptedHost host(Completed("ok"));
  DelegationRuntime runtime(host.Make());
  const std::unique_ptr<agent_core::Tool> tool = MakeTaskTool(&runtime, "root", nullptr);
  ASSERT_FALSE(tool->Execute(TaskInput("a", "child work", "VERIFIER")).is_error);
  ASSERT_FALSE(tool->Execute(TaskInput("b", "child work", "agent:worker")).is_error);
  ASSERT_FALSE(tool->Execute(TaskInput("c", "child work", "main")).is_error);
  EXPECT_EQ(host.agents, (std::vector<std::string>{"verifier", "worker", "main"}));
}

TEST(SubagentTaskToolTest, QueryOutputAndStopAddressTheTaskHandle) {
  ScriptedHost host(Completed("the child answer"));
  DelegationRuntime runtime(host.Make());
  const std::unique_ptr<agent_core::Tool> task = MakeTaskTool(&runtime, "root", nullptr);
  ASSERT_FALSE(task->Execute(TaskInput("look around", "child work", "worker")).is_error);

  std::vector<std::unique_ptr<agent_core::Tool>> controls =
      MakeTaskControlTools(&runtime, "root", nullptr);
  ASSERT_EQ(controls.size(), 4u);
  agent_core::Tool* query = nullptr;
  agent_core::Tool* output = nullptr;
  agent_core::Tool* stop = nullptr;
  for (std::unique_ptr<agent_core::Tool>& tool : controls) {
    const std::string& name = tool->Definition().name;
    if (name == "task_query") query = tool.get();
    if (name == "task_output") output = tool.get();
    if (name == "task_stop") stop = tool.get();
  }
  ASSERT_NE(query, nullptr);
  ASSERT_NE(output, nullptr);
  ASSERT_NE(stop, nullptr);

  const agent_core::ToolResult listed = query->Execute(nlohmann::json::object());
  EXPECT_FALSE(listed.is_error);
  EXPECT_EQ(listed.text.rfind("- task_", 0), 0u);
  EXPECT_NE(listed.text.find("[subagent/succeeded] look around (session_id=child-1)"),
            std::string::npos);

  // A status filter that matches nothing reports the empty listing text.
  EXPECT_EQ(query->Execute(nlohmann::json{{"status", "running"}}).text,
            "No local background tasks in this session.");

  const std::size_t id_end = listed.text.find(' ', 2);
  const std::string task_id = listed.text.substr(2, id_end - 2);
  const agent_core::ToolResult one = query->Execute(nlohmann::json{{"task_id", task_id}});
  EXPECT_EQ(one.text, "- " + task_id + " [subagent/succeeded] look around (session_id=child-1)");

  const agent_core::ToolResult read =
      output->Execute(nlohmann::json{{"task_id", task_id}});
  EXPECT_FALSE(read.is_error);
  EXPECT_EQ(read.text.rfind("<task_output status=\"succeeded\">", 0), 0u);
  EXPECT_NE(read.text.find("<task_output_cursor next_offset=\"16\" />"), std::string::npos);
  EXPECT_NE(read.text.find("the child answer"), std::string::npos);

  const agent_core::ToolResult stopped =
      stop->Execute(nlohmann::json{{"task_id", task_id}});
  EXPECT_EQ(stopped.text, "<task_stop status=\"succeeded\">\nTask " + task_id +
                              " is succeeded.\n</task_stop>");

  // Every control tool answers an unknown handle the same way.
  for (agent_core::Tool* tool : {query, output, stop}) {
    const agent_core::ToolResult missing = tool->Execute(nlohmann::json{{"task_id", "task_none"}});
    EXPECT_TRUE(missing.is_error);
    EXPECT_EQ(missing.text, "<task_error>Local background task not found: task_none</task_error>");
  }
}

TEST(SubagentTaskToolTest, AppendActivatesAnIdleChildAndSteersARunningOne) {
  Runner runner;
  std::atomic<int> runs{0};
  std::atomic<bool> release{false};
  runner.create_session = [](const std::string&, const std::string&, const std::string&,
                             std::string&) { return std::string("child-1"); };
  runner.run = [&runs, &release](const ChildSpec& spec) {
    runs.fetch_add(1);
    if (spec.prompt.find("child work") != std::string::npos) {
      for (int i = 0; i < 400 && !release.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    ChildOutcome outcome;
    outcome.status = AgentStatus::kCompleted;
    outcome.final_text = "answer for " + spec.prompt;
    return outcome;
  };
  runner.cancel = [](const std::string&) { return true; };
  runner.steer = [](const std::string& session_id, const std::string&) {
    return session_id == "child-1" ? std::string("turn-1") : std::string();
  };
  runner.live_status = [](const std::string&) { return std::nullopt; };
  DelegationRuntime runtime(runner);

  std::string error;
  const std::string session_id = runtime.Spawn("root", "look", "child work", "worker", error);
  ASSERT_FALSE(session_id.empty()) << error;
  std::vector<std::unique_ptr<agent_core::Tool>> controls =
      MakeTaskControlTools(&runtime, "root", nullptr);
  agent_core::Tool* append = nullptr;
  for (std::unique_ptr<agent_core::Tool>& tool : controls) {
    if (tool->Definition().name == "task_append") append = tool.get();
  }
  ASSERT_NE(append, nullptr);
  const std::string running_task = runtime.TaskIdOf(session_id);

  // Running: the content joins the Turn in flight and keeps its task id.
  const agent_core::ToolResult steered =
      append->Execute(nlohmann::json{{"task_id", running_task}, {"content", "keep going"}});
  EXPECT_EQ(steered.text,
            "<task_append mode=\"steered\" task_id=\"" + running_task + "\" />");

  release.store(true);
  ASSERT_TRUE(runtime.WaitFor(session_id, 5000));
  const int runs_before = runs.load();

  // Idle: a new Turn starts under a fresh task id.
  const agent_core::ToolResult activated =
      append->Execute(nlohmann::json{{"task_id", running_task}, {"content", "more work"}});
  EXPECT_FALSE(activated.is_error);
  EXPECT_EQ(activated.text.rfind("<task_append mode=\"activated\" task_id=\"task_", 0), 0u);
  ASSERT_TRUE(runtime.WaitFor(session_id, 5000));
  EXPECT_EQ(runs.load(), runs_before + 1);
  EXPECT_NE(runtime.TaskIdOf(session_id), running_task);

  const agent_core::ToolResult missing =
      append->Execute(nlohmann::json{{"task_id", "task_none"}, {"content", "x"}});
  EXPECT_EQ(missing.text, "<task_error>Local background task not found: task_none</task_error>");
}

}  // namespace
}  // namespace mcode::agent_modules::subagent
