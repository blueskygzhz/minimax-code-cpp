#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include "agent-runtime/types.h"
#include "agent-modules/background-task/manager.h"
#include "agent-modules/background-task/status.h"
#include "agent-modules/cron/registry.h"
#include "agent-modules/cron/schedule.h"
#include "agent-modules/goal/store.h"
#include "agent-modules/mcp/client.h"
#include "agent-modules/mcp/tool.h"
#include "agent-modules/mcp/tool_name.h"
#include "agent-modules/permission/engine.h"
#include "agent-modules/permission/rule_store.h"
#include "agent-modules/runaway-guard/guard.h"
#include "agent-modules/session-report/llm_call_report_store.h"
#include "agent-modules/skills/registry.h"
#include "agent-modules/system-reminder/envelope.h"

namespace mcode::agent_modules {
namespace fs = std::filesystem;

namespace {

class AgentModulesTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-modules-" + std::to_string(getpid()));
    fs::remove_all(root_);
    fs::create_directories(root_);
  }
  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  void WriteFile(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path);
    out << content;
  }

  fs::path root_;
};

const char* kShellScript = "#!/bin/sh\necho hi\n";

}  // namespace

TEST_F(AgentModulesTest, PermissionRulesDenyAndAllowBeforeTheMode) {
  permission::RuleStore store(root_);
  std::string error;
  permission::RuleValue deny;
  deny.tool_name = "bash";
  deny.rule_content = "rm:*";
  deny.matcher.kind = permission::MatcherKind::kCommand;
  deny.matcher.pattern = "rm:*";
  ASSERT_TRUE(store.AddRule(permission::RuleSource::kGlobal, "", permission::Behavior::kDeny,
                            deny, error))
      << error;

  permission::RuleValue allow;
  allow.tool_name = "read";
  allow.rule_content = "src/";
  allow.matcher.kind = permission::MatcherKind::kPath;
  allow.matcher.pattern = "src/";
  ASSERT_TRUE(store.AddRule(permission::RuleSource::kGlobal, "", permission::Behavior::kAllow,
                            allow, error));

  std::vector<std::string> warnings;
  permission::Context context;
  context.mode = permission::Mode::kAuto;
  context.working_directory = root_;
  context.data_dir = root_;
  permission::Engine engine(store.Load("", "", warnings), context);
  EXPECT_TRUE(warnings.empty());

  const permission::Decision denied = engine.Check("bash", {{"command", "rm -rf build"}});
  EXPECT_EQ(denied.behavior, permission::Behavior::kDeny);
  EXPECT_TRUE(denied.bypass_immune);

  const permission::Decision allowed = engine.Check("read", {{"path", "src/main.cc"}});
  EXPECT_EQ(allowed.behavior, permission::Behavior::kAllow);
}

TEST_F(AgentModulesTest, PermissionDeniesSecretsAndDestructiveCommands) {
  permission::Context context;
  context.mode = permission::Mode::kAuto;
  context.working_directory = root_;
  permission::Engine engine({}, context);

  EXPECT_EQ(engine.Check("read", {{"path", ".env"}}).behavior, permission::Behavior::kDeny);
  EXPECT_EQ(engine.Check("bash", {{"command", "mkfs.ext4 /dev/sda"}}).behavior,
            permission::Behavior::kDeny);
  EXPECT_EQ(engine.Check("bash", {{"command", "ls -la"}}).behavior, permission::Behavior::kAllow);
  EXPECT_EQ(engine.Check("write", {{"path", "notes.md"}}).behavior, permission::Behavior::kAllow);
}

TEST_F(AgentModulesTest, RunawayGuardRemindsOnceAfterRepeats) {
  runaway_guard::Guard guard;
  std::vector<runaway_guard::StepObservation> step{
      {"call-1", "bash", R"({"command":"ls"})", "a\n", false}};
  EXPECT_FALSE(guard.Observe("turn-1", step, true).has_value());
  step[0].tool_call_id = "call-2";
  EXPECT_FALSE(guard.Observe("turn-1", step, true).has_value());
  step[0].tool_call_id = "call-3";
  EXPECT_TRUE(guard.Observe("turn-1", step, true).has_value());

  // Only one steering reminder per Turn.
  step[0].tool_call_id = "call-4";
  EXPECT_FALSE(guard.Observe("turn-1", step, true).has_value());
}

TEST_F(AgentModulesTest, SkillsParseFrontmatterAndPreferProjectSources) {
  WriteFile(root_ / "global" / "skills" / "review" / "SKILL.md",
            "---\nname: review\ndescription: global review\n---\nGlobal body\n");
  WriteFile(root_ / "project" / "skills" / "review" / "SKILL.md",
            "---\nname: review\ntitle: Project review\ndescription: project review\n---\n"
            "Uses {{DATA_DIR}}.\n");

  skills::Registry registry({{"global", skills::SourceKind::kGlobal, root_ / "global", 0},
                             {"project", skills::SourceKind::kProject, root_ / "project", 0}});
  const skills::Snapshot snapshot = registry.Refresh();
  ASSERT_EQ(snapshot.entries.size(), 2u);
  ASSERT_EQ(snapshot.winners.size(), 1u);
  EXPECT_EQ(snapshot.winners[0].entry.title, "Project review");
  EXPECT_EQ(snapshot.winners[0].entry.first_description_line, "project review");
  EXPECT_EQ(snapshot.losers.size(), 1u);

  setenv("MINIMAX_DATA_DIR", "/tmp/data", 1);
  const skills::Snapshot resolved = registry.Refresh();
  EXPECT_NE(resolved.winners[0].entry.content.find("Uses /tmp/data."), std::string::npos);
  unsetenv("MINIMAX_DATA_DIR");
}

TEST_F(AgentModulesTest, BackgroundTaskCapturesOutputAndStatus) {
  background_task::Manager manager;
  background_task::Task task;
  std::string error;
  ASSERT_TRUE(manager.Start("session-1", background_task::Kind::kBash, "echo", "echo started",
                            root_.string(), task, error))
      << error;
  EXPECT_EQ(task.status, background_task::Status::kRunning);

  background_task::Task finished;
  ASSERT_TRUE(manager.Wait(task.task_id, 5000, finished));
  EXPECT_EQ(finished.status, background_task::Status::kSucceeded);
  EXPECT_EQ(finished.exit_code, 0);

  background_task::OutputRead read;
  ASSERT_TRUE(manager.Read(task.task_id, 0, 0, read));
  EXPECT_EQ(read.content, "started\n");
  EXPECT_EQ(manager.List("session-1").size(), 1u);
  EXPECT_TRUE(manager.List("other").empty());
}

TEST_F(AgentModulesTest, BackgroundTaskFailuresAreReported) {
  background_task::Manager manager;
  background_task::Task task;
  std::string error;
  ASSERT_TRUE(manager.Start("session", background_task::Kind::kBash, "fail", "exit 3",
                            root_.string(), task, error));
  background_task::Task finished;
  ASSERT_TRUE(manager.Wait(task.task_id, 5000, finished));
  EXPECT_EQ(finished.status, background_task::Status::kFailed);
  EXPECT_EQ(finished.exit_code, 3);
  ASSERT_TRUE(finished.error.has_value());
  EXPECT_EQ(finished.error->code, "NONZERO_EXIT");

  EXPECT_FALSE(background_task::CanTransition(background_task::Status::kSucceeded,
                                              background_task::Status::kRunning));
}

TEST_F(AgentModulesTest, SessionReportSkipsUnchangedEnvelopes) {
  const fs::path session = root_ / "session";
  session_report::LlmCallReportStore store(session, session / "snapshots");
  session_report::LlmCallEnvelope envelope;
  envelope.system_prompt = "prompt";
  envelope.model = "MiniMax-M3.1-Flash";
  envelope.provider = "minimax";
  envelope.api = "openai-completions";
  envelope.thinking_level = "medium";
  envelope.tools.push_back({"bash", "run a command", {{"type", "object"}}});

  std::string error;
  ASSERT_TRUE(store.WriteCurrent(envelope, error)) << error;
  const std::string first = session_report::SerializeCanonicalJson(
      session_report::ToJson(envelope));
  std::string written;
  {
    std::ifstream in(store.current_file());
    written.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  EXPECT_EQ(written, first);
  EXPECT_EQ(session_report::Fingerprint(first).size(), 64u);

  // A second identical write leaves the file untouched.
  const auto modified = fs::last_write_time(store.current_file());
  ASSERT_TRUE(store.WriteCurrent(envelope, error));
  EXPECT_EQ(fs::last_write_time(store.current_file()), modified);
}

TEST_F(AgentModulesTest, McpToolNamesAreNormalizedAndBounded) {
  EXPECT_EQ(mcp::BuildToolName("my server", "read file"), "mcp__my_server__read_file");
  EXPECT_EQ(mcp::BuildServerName("a/b"), "mcp__a_b");
  const std::string long_tool(200, 'x');
  EXPECT_LE(mcp::BuildToolName("server", long_tool).size(), mcp::kToolNameMaxLength);
  EXPECT_THROW(mcp::BuildToolName("server", ""), std::invalid_argument);
  EXPECT_THROW(mcp::BuildToolName("server", "bad\x01name"), std::invalid_argument);
}

TEST_F(AgentModulesTest, McpStdioClientListsAndCallsTools) {
  const fs::path server = root_ / "server.py";
  WriteFile(server,
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    if 'id' not in msg:\n"
            "        continue\n"
            "    method = msg['method']\n"
            "    if method == 'initialize':\n"
            "        result = {'protocolVersion': '2024-11-05', 'capabilities': {},\n"
            "                  'serverInfo': {'name': 'fake', 'version': '1'}}\n"
            "    elif method == 'tools/list':\n"
            "        result = {'tools': [{'name': 'echo', 'description': 'Echo text',\n"
            "                             'inputSchema': {'type': 'object'}}]}\n"
            "    elif method == 'tools/call':\n"
            "        text = msg['params']['arguments'].get('text', '')\n"
            "        result = {'content': [{'type': 'text', 'text': text}]}\n"
            "    else:\n"
            "        result = {}\n"
            "    print(json.dumps({'jsonrpc': '2.0', 'id': msg['id'], 'result': result}),\n"
            "          flush=True)\n");
  chmod(server.c_str(), 0755);

  mcp::ServerConfig settings;
  settings.name = "fake";
  settings.command = "python3";
  settings.args = {server.string()};
  settings.timeout_ms = 10000;
  mcp::StdioClient client;
  std::string error;
  ASSERT_TRUE(client.Start(settings, error)) << error;
  ASSERT_TRUE(client.Initialize(error)) << error;

  std::vector<mcp::ToolDefinition> definitions;
  ASSERT_TRUE(client.ListTools(definitions, error)) << error;
  ASSERT_EQ(definitions.size(), 1u);
  EXPECT_EQ(definitions[0].name, "echo");

  mcp::ServerTool tool(nullptr, mcp::BuildToolName("fake", "echo"), definitions[0]);
  EXPECT_EQ(tool.Definition().name, "mcp__fake__echo");

  nlohmann::json result;
  ASSERT_TRUE(client.CallTool("echo", {{"text", "hi there"}}, result, error)) << error;
  EXPECT_EQ(mcp::RenderResult(result), "hi there");
}

TEST_F(AgentModulesTest, CronParsesFieldsAndFindsTheNextRun) {
  cron::Schedule schedule;
  std::string error;
  ASSERT_TRUE(cron::ParseSchedule("*/15 9-17 * * 1-5", schedule, error)) << error;
  EXPECT_EQ(schedule.minutes.size(), 4u);
  EXPECT_EQ(schedule.hours.size(), 9u);

  // 2024-01-01T00:00:00Z is a Monday; 09:00 local is the first run.
  const std::int64_t epoch = 1704067200000LL;
  std::optional<std::int64_t> next = cron::NextRunAfter(schedule, epoch);
  ASSERT_TRUE(next.has_value());
  EXPECT_GT(*next, epoch);
  EXPECT_TRUE(cron::Matches(schedule, *next));

  EXPECT_FALSE(cron::ParseSchedule("* * *", schedule, error));
  EXPECT_FALSE(cron::ParseSchedule("60 * * * *", schedule, error));
}

TEST_F(AgentModulesTest, CronRegistrySavesAndReportsDueEntries) {
  cron::Registry registry(root_ / "cron.json");
  cron::Entry entry;
  entry.schedule = "* * * * *";
  entry.prompt = "check the build";
  entry.enabled = true;
  entry.created_at = agent_runtime::NowMillis() - 120000;
  std::string error;
  ASSERT_TRUE(registry.Upsert(entry, error)) << error;

  std::vector<cron::Entry> due;
  ASSERT_TRUE(registry.Due(agent_runtime::NowMillis(), due, error)) << error;
  ASSERT_EQ(due.size(), 1u);
  const std::string id = due[0].id;

  ASSERT_TRUE(registry.SetEnabled(id, false, error));
  ASSERT_TRUE(registry.Due(agent_runtime::NowMillis(), due, error));
  EXPECT_TRUE(due.empty());
  EXPECT_FALSE(registry.Remove("cron_missing", error));

  ASSERT_TRUE(registry.Remove(id, error)) << error;
  std::vector<cron::Entry> all;
  ASSERT_TRUE(registry.Load(all, error));
  EXPECT_TRUE(all.empty());
}

TEST_F(AgentModulesTest, GoalTransitionsFollowTheStatusMachine) {
  goal::Store store(root_ / "goals.json");
  goal::Goal created;
  std::string code;
  std::string error;
  ASSERT_TRUE(store.Create("session", "ship the port", 100, created, code, error)) << error;
  EXPECT_EQ(created.status, goal::Status::kActive);

  goal::Goal updated;
  ASSERT_TRUE(store.Apply("session", goal::Action::kPause, 0, updated, code, error));
  EXPECT_EQ(updated.status, goal::Status::kPaused);
  ASSERT_TRUE(store.Apply("session", goal::Action::kResume, 0, updated, code, error));
  EXPECT_EQ(updated.status, goal::Status::kActive);

  ASSERT_TRUE(store.Apply("session", goal::Action::kAccount, 120, updated, code, error));
  EXPECT_EQ(updated.status, goal::Status::kBudgetLimited);
  EXPECT_FALSE(store.Apply("session", goal::Action::kResume, 0, updated, code, error));
  EXPECT_EQ(code, "GOAL_BUDGET_LIMITED");
  EXPECT_FALSE(store.Apply("session", goal::Action::kComplete, 0, updated, code, error));
  EXPECT_EQ(code, "GOAL_NOT_ACTIVE");
}

TEST_F(AgentModulesTest, GoalCreateRefusesAnUnfinishedGoal) {
  goal::Store store(root_ / "goals.json");
  goal::Goal created;
  std::string code;
  std::string error;
  ASSERT_TRUE(store.Create("session", "first", 0, created, code, error));
  EXPECT_FALSE(store.Create("session", "second", 0, created, code, error));
  EXPECT_EQ(code, "GOAL_UNFINISHED");

  goal::Goal active;
  ASSERT_TRUE(store.Get("session", active, error));
  ASSERT_TRUE(store.Apply("session", goal::Action::kComplete, 0, active, code, error));
  ASSERT_TRUE(store.Create("session", "second", 0, created, code, error));
  EXPECT_EQ(created.objective, "second");
}

TEST_F(AgentModulesTest, ReminderEnvelopeWrapsAndUnwraps) {
  const std::string wrapped = system_reminder::Wrap({"one", "two"});
  EXPECT_EQ(wrapped, "<system-reminder>\none\n\ntwo\n</system-reminder>");
  EXPECT_EQ(system_reminder::Unwrap(wrapped), "one\n\ntwo");
}

}  // namespace mcode::agent_modules
