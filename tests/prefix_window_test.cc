#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <unistd.h>

#include "config/config.h"
#include "config/data_dir.h"
#include "local-runtime-v2/prefix_window.h"
#include "local-runtime-v2/session_store.h"
#include "local-runtime-v2/turn_service.h"

namespace mcode::app {
namespace fs = std::filesystem;
namespace {

using agent_runtime::AssistantMessage;
using agent_runtime::ModelConfig;
using agent_runtime::StopReason;
using agent_runtime::TextBlock;
using agent_runtime::ToolCallBlock;
using json = nlohmann::json;

// Answers every model call from one script shared by the Runs of a test, and keeps each request.
class WindowProvider : public agent_runtime::Provider {
 public:
  WindowProvider(std::shared_ptr<std::deque<AssistantMessage>> script,
                 std::shared_ptr<std::vector<agent_runtime::Context>> requests)
      : script_(std::move(script)), requests_(std::move(requests)) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context& context,
                          const agent_runtime::StreamCallbacks&) override {
    requests_->push_back(context);
    AssistantMessage message = script_->front();
    script_->pop_front();
    return message;
  }

 private:
  std::shared_ptr<std::deque<AssistantMessage>> script_;
  std::shared_ptr<std::vector<agent_runtime::Context>> requests_;
};

AssistantMessage Text(const std::string& text) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  message.stop_reason = StopReason::kStop;
  return message;
}

AssistantMessage Invoke(const std::string& id, const std::string& name, const json& arguments) {
  AssistantMessage message;
  message.content.push_back(ToolCallBlock{id, name, arguments});
  message.stop_reason = StopReason::kToolUse;
  return message;
}

json Entry(const std::string& name, const std::string& description) {
  return {{"name", name}, {"description", description}};
}

// The fake server's tools: `tool_0` to `tool_63` and `weather` (65 tools, so Tool Search defers
// them), plus `extra` when asked, minus the names in `drop`.
json ServerTools(const std::set<std::string>& drop = {}, bool extra = false) {
  std::vector<std::string> names;
  for (int i = 0; i < 64; ++i) names.push_back("tool_" + std::to_string(i));
  names.push_back("weather");
  if (extra) names.push_back("extra");
  json tools = json::array();
  for (const std::string& name : names) {
    if (drop.count(name) == 0) tools.push_back(Entry(name, "Tool " + name));
  }
  return tools;
}

// The declarations of a request, serialized the way the provider receives them.
std::string Declarations(const agent_runtime::Context& context) {
  json out = json::array();
  for (const agent_runtime::ToolSpec& spec : context.tools) {
    out.push_back(json{{"name", spec.name},
                       {"description", spec.description},
                       {"parameters", spec.parameters}});
  }
  return out.dump();
}

bool Declares(const agent_runtime::Context& context, const std::string& name) {
  for (const agent_runtime::ToolSpec& spec : context.tools) {
    if (spec.name == name) return true;
  }
  return false;
}

std::string LastUserText(const agent_runtime::Context& context) {
  for (auto it = context.messages.rbegin(); it != context.messages.rend(); ++it) {
    if (const auto* user = std::get_if<agent_runtime::UserMessage>(&*it)) return user->text;
  }
  return {};
}

const agent_runtime::ToolResultMessage* ResultOf(const agent_runtime::Context& context,
                                                 const std::string& call_id) {
  for (const agent_runtime::Message& message : context.messages) {
    const auto* result = std::get_if<agent_runtime::ToolResultMessage>(&message);
    if (result != nullptr && result->tool_call_id == call_id) return result;
  }
  return nullptr;
}

// A tool whose definition is fixed, for the window's pure rules.
class FixedTool final : public agent_core::Tool {
 public:
  FixedTool(const std::string& name, const std::string& description) {
    definition_.name = name;
    definition_.description = description;
    definition_.schema = json{{"type", "object"}};
  }
  const agent_core::ToolDefinition& Definition() const override { return definition_; }
  agent_core::ToolResult Execute(const json&) override {
    return {definition_.name, "", false, false, {}};
  }

 private:
  agent_core::ToolDefinition definition_;
};

class WindowFreezeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-window-" + std::to_string(getpid()));
    workspace_ = root_ / "workspace";
    fs::create_directories(workspace_);
    config::RuntimePaths paths = config::ResolveRuntimePaths(root_ / "data");
    store_ = std::make_unique<SessionStore>(paths);
    config_ = config::DefaultConfig();
    config_.providers["minimax"].api_key = "test-key";
    script_ = std::make_shared<std::deque<AssistantMessage>>();
    requests_ = std::make_shared<std::vector<agent_runtime::Context>>();
  }
  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  // Configures the fake MCP server. Its n-th launch lists schedule[n] (the last entry once the
  // schedule runs out); each entry is a list of {name, description}.
  void UseServer(const json& schedule) {
    const fs::path server = root_ / "server.py";
    std::ofstream(server) << R"PY(#!/usr/bin/env python3
import json, os, sys
counter, schedule = sys.argv[1], json.loads(sys.argv[2])
launch = int(open(counter).read()) if os.path.exists(counter) else 0
open(counter, 'w').write(str(launch + 1))
tools = schedule[min(launch, len(schedule) - 1)]
for line in sys.stdin:
    msg = json.loads(line)
    if 'id' not in msg:
        continue
    method = msg['method']
    if method == 'initialize':
        result = {'protocolVersion': '2024-11-05', 'capabilities': {},
                  'serverInfo': {'name': 'fake', 'version': '1'}}
    elif method == 'tools/list':
        result = {'tools': [{'name': t['name'], 'description': t['description'],
                             'inputSchema': {'type': 'object'}} for t in tools]}
    elif method == 'tools/call':
        text = msg['params']['arguments'].get('text', '')
        result = {'content': [{'type': 'text', 'text': text}]}
    else:
        result = {}
    print(json.dumps({'jsonrpc': '2.0', 'id': msg['id'], 'result': result}), flush=True)
)PY";
    config::McpServerConfig fake;
    fake.name = "fake";
    fake.command = "python3";
    fake.args = {server.string(), (root_ / "launches").string(), schedule.dump()};
    fake.timeout_seconds = 20;
    config_.mcp_servers.push_back(fake);
  }

  void UseScriptedProvider(TurnService& service) {
    service.SetProviderFactory([this](agent_runtime::Api) {
      return std::unique_ptr<agent_runtime::Provider>(new WindowProvider(script_, requests_));
    });
  }

  // One Turn of the Session `session_id` (a new Session when empty).
  RunOutcome Turn(TurnService& service, const std::string& prompt,
                  const std::string& session_id = "",
                  const agent_runtime::ModelReference& model =
                      agent_runtime::ModelReference{"minimax", "MiniMax-M3.1-Flash", ""}) {
    TurnRequest request;
    request.prompt = prompt;
    request.model = model;
    request.workspace = workspace_;
    if (!session_id.empty()) request.session_id = session_id;
    return service.Run(request, agent_core::TurnEvents{}, nullptr);
  }

  fs::path root_;
  fs::path workspace_;
  config::Config config_;
  std::unique_ptr<SessionStore> store_;
  std::shared_ptr<std::deque<AssistantMessage>> script_;
  std::shared_ptr<std::vector<agent_runtime::Context>> requests_;
};

TEST_F(WindowFreezeTest, TurnsOfOneWindowDeclareTheSameToolsAndPrompt) {
  // The second launch of the server lists one more tool: a deferred one.
  UseServer(json::array({ServerTools(), ServerTools({}, true)}));
  TurnService service(config_, *store_);
  UseScriptedProvider(service);
  script_->push_back(Text("first"));
  script_->push_back(Invoke("g2", "mcp_invoke",
                            {{"tool_name", "mcp__fake__extra"}, {"arguments", {{"text", "new"}}}}));
  script_->push_back(Text("second"));

  const RunOutcome first = Turn(service, "one");
  ASSERT_EQ(first.status, protocol::ExecStatus::kSucceeded) << first.error.message;
  const RunOutcome second = Turn(service, "two", first.ids.session_id);
  ASSERT_EQ(second.status, protocol::ExecStatus::kSucceeded) << second.error.message;

  ASSERT_EQ(requests_->size(), 3u);
  const agent_runtime::Context& one = (*requests_)[0];
  const agent_runtime::Context& two = (*requests_)[1];
  EXPECT_EQ(Declarations(two), Declarations(one));
  EXPECT_EQ(two.system_prompt, one.system_prompt);
  EXPECT_TRUE(Declares(one, "tool_search"));
  EXPECT_FALSE(Declares(two, "mcp__fake__extra"));
  EXPECT_EQ(two.system_prompt.find("mcp__fake__extra"), std::string::npos);
  // The first Turn has nothing to state; the second states the new tool in its user message.
  EXPECT_EQ(LastUserText(one), "one");
  const std::string notice = LastUserText(two);
  EXPECT_NE(notice.find("<system-reminder>"), std::string::npos);
  EXPECT_NE(notice.find("mcp__fake__extra"), std::string::npos);
  // The deferred tool is still reachable through the gateway.
  const agent_runtime::ToolResultMessage* result = ResultOf((*requests_)[2], "g2");
  ASSERT_NE(result, nullptr);
  EXPECT_FALSE(result->is_error);
  EXPECT_EQ(result->text, "new");
}

TEST_F(WindowFreezeTest, RemovedDeferredToolAnswersNotAvailable) {
  UseServer(json::array({ServerTools(), ServerTools({"tool_5"})}));
  TurnService service(config_, *store_);
  UseScriptedProvider(service);
  script_->push_back(Text("first"));
  script_->push_back(Invoke("g1", "mcp_invoke",
                            {{"tool_name", "mcp__fake__tool_5"}, {"arguments", {{"text", "x"}}}}));
  script_->push_back(Text("second"));

  const RunOutcome first = Turn(service, "one");
  ASSERT_EQ(first.status, protocol::ExecStatus::kSucceeded) << first.error.message;
  const RunOutcome second = Turn(service, "two", first.ids.session_id);
  ASSERT_EQ(second.status, protocol::ExecStatus::kSucceeded) << second.error.message;

  ASSERT_EQ(requests_->size(), 3u);
  EXPECT_EQ(Declarations((*requests_)[1]), Declarations((*requests_)[0]));
  EXPECT_NE(LastUserText((*requests_)[1]).find("mcp__fake__tool_5"), std::string::npos);
  const agent_runtime::ToolResultMessage* result = ResultOf((*requests_)[2], "g1");
  ASSERT_NE(result, nullptr);
  EXPECT_TRUE(result->is_error);
  EXPECT_EQ(result->text, "mcp__fake__tool_5 is not available in this session right now.");
}

TEST_F(WindowFreezeTest, RemovedInlineToolKeepsItsDeclaration) {
  config_.mcp_tool_search.enabled = false;
  UseServer(json::array({json::array({Entry("weather", "Weather"), Entry("tool_1", "Tool 1")}),
                         json::array({Entry("tool_1", "Tool 1")})}));
  TurnService service(config_, *store_);
  UseScriptedProvider(service);
  script_->push_back(Text("first"));
  script_->push_back(Invoke("g1", "mcp__fake__weather", {{"text", "x"}}));
  script_->push_back(Text("second"));

  const RunOutcome first = Turn(service, "one");
  ASSERT_EQ(first.status, protocol::ExecStatus::kSucceeded) << first.error.message;
  const RunOutcome second = Turn(service, "two", first.ids.session_id);
  ASSERT_EQ(second.status, protocol::ExecStatus::kSucceeded) << second.error.message;

  ASSERT_EQ(requests_->size(), 3u);
  const agent_runtime::Context& two = (*requests_)[1];
  EXPECT_EQ(Declarations(two), Declarations((*requests_)[0]));
  EXPECT_TRUE(Declares(two, "mcp__fake__weather"));
  EXPECT_FALSE(Declares(two, "tool_search"));
  const agent_runtime::ToolResultMessage* result = ResultOf((*requests_)[2], "g1");
  ASSERT_NE(result, nullptr);
  EXPECT_TRUE(result->is_error);
  EXPECT_EQ(result->text, "mcp__fake__weather is not available in this session right now.");
}

TEST_F(WindowFreezeTest, ChangedFingerprintStartsANewWindow) {
  UseServer(json::array({ServerTools(), ServerTools({}, true)}));
  TurnService service(config_, *store_);
  UseScriptedProvider(service);
  script_->push_back(Text("first"));
  script_->push_back(Text("second"));
  script_->push_back(Text("third"));

  const RunOutcome first = Turn(service, "one");
  ASSERT_EQ(first.status, protocol::ExecStatus::kSucceeded) << first.error.message;
  const RunOutcome second = Turn(service, "two", first.ids.session_id);
  ASSERT_EQ(second.status, protocol::ExecStatus::kSucceeded) << second.error.message;
  // The model changes: the window of this Session restarts and freezes the current list.
  const RunOutcome third =
      Turn(service, "three", first.ids.session_id,
           agent_runtime::ModelReference{"minimax", "MiniMax-M3", ""});
  ASSERT_EQ(third.status, protocol::ExecStatus::kSucceeded) << third.error.message;

  ASSERT_EQ(requests_->size(), 3u);
  const agent_runtime::Context& restarted = (*requests_)[2];
  EXPECT_TRUE(Declares(restarted, "tool_search"));
  EXPECT_TRUE(Declares(restarted, "mcp_invoke"));
  EXPECT_FALSE(Declares(restarted, "mcp__fake__extra"));
  EXPECT_NE(restarted.system_prompt.find("- mcp__fake__extra\n"), std::string::npos);
  EXPECT_EQ(LastUserText(restarted), "three");
}

TEST_F(WindowFreezeTest, InlineDefinitionChangeEndsTheWindow) {
  config_.mcp_tool_search.enabled = false;
  UseServer(json::array(
      {json::array({Entry("weather", "Weather"), Entry("tool_1", "Tool 1")}),
       json::array({Entry("weather", "Weather v2"), Entry("tool_1", "Tool 1")})}));
  TurnService service(config_, *store_);
  UseScriptedProvider(service);
  script_->push_back(Text("first"));
  script_->push_back(Text("second"));

  const RunOutcome first = Turn(service, "one");
  ASSERT_EQ(first.status, protocol::ExecStatus::kSucceeded) << first.error.message;
  const RunOutcome second = Turn(service, "two", first.ids.session_id);
  ASSERT_EQ(second.status, protocol::ExecStatus::kSucceeded) << second.error.message;

  ASSERT_EQ(requests_->size(), 2u);
  const std::string declared = Declarations((*requests_)[1]);
  EXPECT_NE(declared.find("Weather v2"), std::string::npos);
  EXPECT_EQ(LastUserText((*requests_)[1]), "two");
}

TEST_F(WindowFreezeTest, WindowContinuesOnlyWhileItsInlineDefinitionsHold) {
  FixedTool weather("weather", "Weather");
  FixedTool changed("weather", "Weather v2");
  FixedTool extra("extra", "Extra");
  std::vector<agent_core::Tool*> candidates = {&weather};
  const PrefixWindow inline_window = StartPrefixWindow("fp", candidates, false, "");
  EXPECT_TRUE(CanContinuePrefixWindow(inline_window, candidates));
  std::vector<agent_core::Tool*> edited = {&changed};
  EXPECT_FALSE(CanContinuePrefixWindow(inline_window, edited));
  // Without gateways, a new candidate cannot be deferred: the window must restart.
  std::vector<agent_core::Tool*> grown = {&weather, &extra};
  EXPECT_FALSE(CanContinuePrefixWindow(inline_window, grown));
  const PrefixWindow deferred_window = StartPrefixWindow("fp", candidates, true, "catalog");
  EXPECT_TRUE(CanContinuePrefixWindow(deferred_window, grown));

  PrefixWindowRegistry registry;
  registry.Store("session", deferred_window);
  ASSERT_TRUE(registry.Find("session").has_value());
  EXPECT_EQ(registry.Find("session")->catalog, "catalog");
  registry.Reset("session");
  EXPECT_FALSE(registry.Find("session").has_value());
}

}  // namespace
}  // namespace mcode::app
