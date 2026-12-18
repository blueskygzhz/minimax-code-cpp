#include <deque>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "config/config.h"
#include "config/data_dir.h"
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

struct CapturedProviderContext {
  std::string system_prompt;
  std::vector<agent_runtime::ToolSpec> tools;
  bool contains_system_reminder = false;
  std::vector<agent_runtime::Message> messages;
};

class ScriptedProvider : public agent_runtime::Provider {
 public:
  explicit ScriptedProvider(std::vector<AssistantMessage> script)
      : script_(script.begin(), script.end()) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context& context,
                          const agent_runtime::StreamCallbacks& callbacks) override {
    counts.push_back(context.messages.size());
    if (external) external->push_back(context.messages.size());
    if (provider_contexts) {
      bool contains_system_reminder = false;
      for (const agent_runtime::Message& message : context.messages) {
        const auto* user = std::get_if<agent_runtime::UserMessage>(&message);
        if (user != nullptr && user->text.find("<system-reminder>") != std::string::npos) {
          contains_system_reminder = true;
          break;
        }
      }
      provider_contexts->push_back(
          CapturedProviderContext{context.system_prompt, context.tools, contains_system_reminder,
                                  context.messages});
    }
    AssistantMessage message = script_.front();
    script_.pop_front();
    if (!message.error_message && callbacks.on_text_delta) {
      const std::string text = agent_runtime::TextOf(message);
      if (!text.empty()) callbacks.on_text_delta(text);
    }
    return message;
  }
  std::vector<std::size_t> counts;
  std::shared_ptr<std::vector<std::size_t>> external;
  std::shared_ptr<std::vector<CapturedProviderContext>> provider_contexts;

 private:
  std::deque<AssistantMessage> script_;
};

// Consumes one shared script across every provider the service creates, so the
// summarizer call and the turn's own call see the entries in order.
class SharedScriptProvider : public agent_runtime::Provider {
 public:
  explicit SharedScriptProvider(std::shared_ptr<std::deque<AssistantMessage>> script)
      : script_(std::move(script)) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context&,
                          const agent_runtime::StreamCallbacks& callbacks) override {
    AssistantMessage message = script_->front();
    script_->pop_front();
    if (!message.error_message && callbacks.on_text_delta) {
      const std::string text = agent_runtime::TextOf(message);
      if (!text.empty()) callbacks.on_text_delta(text);
    }
    return message;
  }

 private:
  std::shared_ptr<std::deque<AssistantMessage>> script_;
};

AssistantMessage Text(const std::string& text) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  message.stop_reason = StopReason::kStop;
  return message;
}

class TurnServiceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-service-" + std::to_string(getpid()));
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

  TurnRequest Request(const std::string& prompt) {
    TurnRequest request;
    request.prompt = prompt;
    request.model = agent_runtime::ModelReference{"minimax", "MiniMax-M3.1-Flash", ""};
    request.workspace = workspace_;
    return request;
  }

  fs::path root_;
  fs::path workspace_;
  config::Config config_;
  std::unique_ptr<SessionStore> store_;
};

TEST_F(TurnServiceTest, RunsATurnAndPersistsTheSession) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  script->push_back(Text("hello there"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });

  TurnRequest request = Request("say hello");
  RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kSucceeded);
  EXPECT_EQ(outcome.answer, "hello there");
  EXPECT_FALSE(outcome.ids.session_id.empty());
  EXPECT_EQ(outcome.session.status, protocol::SessionStatusView::kIdle);

  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(outcome.ids.session_id, loaded, error)) << error;
  EXPECT_EQ(loaded.workspace_dir, workspace_.string());

  std::vector<agent_runtime::Message> ledger = store_->LoadLedger(loaded, error);
  ASSERT_EQ(ledger.size(), 2u);
  EXPECT_EQ(std::get<agent_runtime::UserMessage>(ledger[0]).text, "say hello");
}

TEST_F(TurnServiceTest, TurnAndSessionCommandFailWhenHistoryCannotBeLoaded) {
  protocol::SessionMetadata metadata;
  metadata.session_id = "history-error-session";
  metadata.workspace_dir = workspace_.string();
  metadata.created_at_ms = agent_runtime::NowMillis();
  metadata.updated_at_ms = metadata.created_at_ms;
  std::string error;
  ASSERT_TRUE(store_->Create(metadata, error)) << error;
  {
    std::ofstream out(store_->PathsFor(metadata).ledger, std::ios::binary);
    ASSERT_TRUE(out);
    out << "not JSON\n";
  }

  TurnService service(config_, *store_);
  int provider_creations = 0;
  service.SetProviderFactory([&provider_creations](agent_runtime::Api) {
    ++provider_creations;
    return std::unique_ptr<agent_runtime::Provider>(
        new ScriptedProvider(std::vector<AssistantMessage>{}));
  });

  TurnRequest turn = Request("should not run");
  turn.session_id = metadata.session_id;
  const RunOutcome turn_outcome = service.Run(turn, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(turn_outcome.status, protocol::ExecStatus::kFailed);
  EXPECT_EQ(turn_outcome.error.code, "SESSION_READ");
  EXPECT_NE(turn_outcome.error.message.find("malformed JSON"), std::string::npos);

  TurnRequest command = Request("");
  command.session_id = metadata.session_id;
  command.prompt.clear();
  command.segment_profile = true;
  command.command = SessionCommand::kResetContext;
  const RunOutcome command_outcome =
      service.RunSessionCommand(command, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(command_outcome.status, protocol::ExecStatus::kFailed);
  EXPECT_EQ(command_outcome.error.code, "SESSION_READ");
  EXPECT_NE(command_outcome.error.message.find("malformed JSON"), std::string::npos);
  EXPECT_EQ(provider_creations, 1);
}

TEST_F(TurnServiceTest, LightweightModeUsesDedicatedPromptAndNoToolsAtProviderBoundary) {
  TurnService service(config_, *store_);
  auto contexts = std::make_shared<std::vector<CapturedProviderContext>>();
  service.SetProviderFactory([contexts](agent_runtime::Api) {
    auto provider = std::make_unique<ScriptedProvider>(std::vector<AssistantMessage>{Text("ok")});
    provider->provider_contexts = contexts;
    return std::unique_ptr<agent_runtime::Provider>(std::move(provider));
  });

  TurnRequest request = Request("hello");
  request.context_mode = protocol::ContextMode::kLightweight;
  const RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_EQ(contexts->size(), 1u);
  EXPECT_EQ((*contexts)[0].system_prompt,
            "You are MiniMax Code in lightweight mode, optimized for conversation and general "
            "knowledge questions.\n"
            "Answer directly and concisely. Follow explicit user language and formatting requests.\n\n"
            "This mode exposes no tools and omits the full coding prompt, workspace and project "
            "instructions, Skills catalog, memory blocks, MCP schemas, and full environment block "
            "from provider context.\n"
            "Do not claim to inspect or change local files. If a request needs coding or tools, "
            "explain that the user must start a new standard session with `mcode --mode standard` "
            "or `mcode exec --mode standard`; standard is also the default when `--mode` is "
            "omitted.");
  EXPECT_TRUE((*contexts)[0].tools.empty());
  EXPECT_FALSE((*contexts)[0].contains_system_reminder);
}

TEST_F(TurnServiceTest, StandardCodingModeKeepsItsPreparedPromptAndTools) {
  TurnService service(config_, *store_);
  auto contexts = std::make_shared<std::vector<CapturedProviderContext>>();
  service.SetProviderFactory([contexts](agent_runtime::Api) {
    auto provider = std::make_unique<ScriptedProvider>(std::vector<AssistantMessage>{Text("ok")});
    provider->provider_contexts = contexts;
    return std::unique_ptr<agent_runtime::Provider>(std::move(provider));
  });

  const RunOutcome outcome = service.Run(Request("hello"), agent_core::TurnEvents{}, nullptr);

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_EQ(contexts->size(), 1u);
  EXPECT_NE((*contexts)[0].system_prompt.find("expert coding assistant"), std::string::npos);
  EXPECT_NE((*contexts)[0].system_prompt.find("Workspace: " + workspace_.string()),
            std::string::npos);
  EXPECT_EQ((*contexts)[0].system_prompt.find("As you answer the user's questions"),
            std::string::npos);
  EXPECT_FALSE((*contexts)[0].tools.empty());
}

TEST_F(TurnServiceTest, PtcTurnSendsThePtcSectionAndOnlyRunCodeAndDirectTools) {
  TurnService service(config_, *store_);
  auto contexts = std::make_shared<std::vector<CapturedProviderContext>>();
  service.SetProviderFactory([contexts](agent_runtime::Api) {
    auto provider = std::make_unique<ScriptedProvider>(std::vector<AssistantMessage>{Text("ok")});
    provider->provider_contexts = contexts;
    return std::unique_ptr<agent_runtime::Provider>(std::move(provider));
  });
  TurnRequest request = Request("hello");
  request.ptc_enabled = true;

  const RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_EQ(contexts->size(), 1u);
  const std::string& prompt = (*contexts)[0].system_prompt;
  EXPECT_NE(prompt.find("# Tool calls in this turn (PTC)\n"), std::string::npos);
  EXPECT_NE(prompt.find("- `tools.read` to read files"), std::string::npos);
  EXPECT_EQ(prompt.find("Use `read`, `grep`, and `glob`"), std::string::npos);
  EXPECT_LT(prompt.find("# Tool calls in this turn (PTC)"), prompt.find("# Environment"));

  // The run_code description the model reads carries the child SDK: read's arguments are declared
  // with their schema descriptions, as the reference's declare const tools block prints them.
  // Known gap: the members come out in key order (limit, offset, path), not the declaration order
  // the reference prints (path, offset, limit), because the tool schemas are plain json.
  const agent_runtime::ToolSpec* run_code = nullptr;
  for (const agent_runtime::ToolSpec& spec : (*contexts)[0].tools) {
    if (spec.name == "run_code") run_code = &spec;
  }
  ASSERT_NE(run_code, nullptr);
  EXPECT_NE(run_code->description.find("declare const tools: {\n"), std::string::npos)
      << run_code->description;
  EXPECT_NE(run_code->description.find("  \"read\": (args: {\n"), std::string::npos)
      << run_code->description;
  EXPECT_NE(run_code->description.find("    \"path\": string; // "
                                       "Workspace-relative or absolute local file path.\n"),
            std::string::npos)
      << run_code->description;
  EXPECT_NE(run_code->description.find("    \"offset\"?: number; // Starting line for text files "
                                       "(1-indexed).\n"),
            std::string::npos)
      << run_code->description;

  std::set<std::string> names;
  for (const agent_runtime::ToolSpec& spec : (*contexts)[0].tools) names.insert(spec.name);
  EXPECT_EQ(names.count("run_code"), 1u);
  EXPECT_EQ(names.count("read"), 0u);
  EXPECT_EQ(names.count("skill"), 1u);
}

TEST_F(TurnServiceTest, ManyMcpToolsAreDeferredAndReachableThroughMcpInvoke) {
  // A fake stdio MCP server with 65 tools: more than the 64 that stay inline.
  const fs::path server = root_ / "server.py";
  std::ofstream(server) << "#!/usr/bin/env python3\n"
                           "import json, sys\n"
                           "names = ['tool_%d' % i for i in range(64)] + ['weather']\n"
                           "for line in sys.stdin:\n"
                           "    msg = json.loads(line)\n"
                           "    if 'id' not in msg:\n"
                           "        continue\n"
                           "    method = msg['method']\n"
                           "    if method == 'initialize':\n"
                           "        result = {'protocolVersion': '2024-11-05', 'capabilities': {},\n"
                           "                  'serverInfo': {'name': 'fake', 'version': '1'}}\n"
                           "    elif method == 'tools/list':\n"
                           "        result = {'tools': [{'name': n, 'description': 'Tool ' + n,\n"
                           "                             'inputSchema': {'type': 'object'}} for n in names]}\n"
                           "    elif method == 'tools/call':\n"
                           "        text = msg['params']['arguments'].get('text', '')\n"
                           "        result = {'content': [{'type': 'text', 'text': text}]}\n"
                           "    else:\n"
                           "        result = {}\n"
                           "    print(json.dumps({'jsonrpc': '2.0', 'id': msg['id'], 'result': result}),\n"
                           "          flush=True)\n";
  config::McpServerConfig fake;
  fake.name = "fake";
  fake.command = "python3";
  fake.args = {server.string()};
  fake.timeout_seconds = 20;
  config_.mcp_servers.push_back(fake);

  TurnService service(config_, *store_);
  auto contexts = std::make_shared<std::vector<CapturedProviderContext>>();
  AssistantMessage invoke;
  invoke.content.push_back(ToolCallBlock{"g1", "mcp_invoke",
                                         {{"tool_name", "mcp__fake__weather"},
                                          {"arguments", {{"text", "sunny"}}}}});
  invoke.stop_reason = StopReason::kToolUse;
  service.SetProviderFactory([contexts, invoke](agent_runtime::Api) {
    auto provider = std::make_unique<ScriptedProvider>(
        std::vector<AssistantMessage>{invoke, Text("done")});
    provider->provider_contexts = contexts;
    return std::unique_ptr<agent_runtime::Provider>(std::move(provider));
  });

  const RunOutcome outcome = service.Run(Request("weather?"), agent_core::TurnEvents{}, nullptr);

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_GE(contexts->size(), 1u);
  const CapturedProviderContext& first = (*contexts)[0];
  std::set<std::string> listed;
  for (const agent_runtime::ToolSpec& spec : first.tools) listed.insert(spec.name);
  EXPECT_EQ(listed.count("mcp_invoke"), 1u);
  EXPECT_EQ(listed.count("tool_search"), 1u);
  EXPECT_EQ(listed.count("mcp__fake__weather"), 0u);
  EXPECT_EQ(listed.count("mcp__fake__tool_0"), 0u);
  EXPECT_NE(first.system_prompt.find("<deferred-tool-catalog>"), std::string::npos);
  EXPECT_NE(first.system_prompt.find("- mcp__fake__weather\n"), std::string::npos);

  // The gateway ran the deferred target, and its output reached the model.
  ASSERT_GE(contexts->size(), 2u);
  bool found = false;
  for (const agent_runtime::Message& message : (*contexts)[1].messages) {
    const auto* result = std::get_if<agent_runtime::ToolResultMessage>(&message);
    if (result != nullptr && result->tool_call_id == "g1") {
      found = true;
      EXPECT_FALSE(result->is_error);
      EXPECT_EQ(result->text, "sunny");
    }
  }
  EXPECT_TRUE(found);
}

TEST_F(TurnServiceTest, FewMcpToolsStayInlineWithoutACatalog) {
  config::McpServerConfig fake;
  fake.name = "fake";
  fake.command = "/bin/sh";
  fake.args = {"-c", "sleep 0"};  // never started: a server that exits is skipped with a warning
  fake.timeout_seconds = 5;
  config_.mcp_tool_search.enabled = false;
  config_.mcp_servers.push_back(fake);
  TurnService service(config_, *store_);
  auto contexts = std::make_shared<std::vector<CapturedProviderContext>>();
  service.SetProviderFactory([contexts](agent_runtime::Api) {
    auto provider = std::make_unique<ScriptedProvider>(std::vector<AssistantMessage>{Text("ok")});
    provider->provider_contexts = contexts;
    return std::unique_ptr<agent_runtime::Provider>(std::move(provider));
  });
  const RunOutcome outcome = service.Run(Request("hello"), agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_EQ(contexts->size(), 1u);
  EXPECT_EQ((*contexts)[0].system_prompt.find("<deferred-tool-catalog>"), std::string::npos);
  for (const agent_runtime::ToolSpec& spec : (*contexts)[0].tools) {
    EXPECT_NE(spec.name, "tool_search");
  }
}

TEST_F(TurnServiceTest, ConfiguredAcpAgentsExposeTheAcpTool) {
  config_.acp_agents.push_back(
      config::AcpAgentConfig{"helper", "/bin/true", {}, ""});
  TurnService service(config_, *store_);
  auto contexts = std::make_shared<std::vector<CapturedProviderContext>>();
  service.SetProviderFactory([contexts](agent_runtime::Api) {
    auto provider = std::make_unique<ScriptedProvider>(std::vector<AssistantMessage>{Text("ok")});
    provider->provider_contexts = contexts;
    return std::unique_ptr<agent_runtime::Provider>(std::move(provider));
  });

  const RunOutcome outcome = service.Run(Request("hello"), agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_EQ(contexts->size(), 1u);
  bool found = false;
  for (const agent_runtime::ToolSpec& tool : (*contexts)[0].tools) {
    if (tool.name == "acp") {
      found = true;
      EXPECT_NE(tool.description.find("Configured ACP agents: helper."), std::string::npos);
      break;
    }
  }
  EXPECT_TRUE(found);
}

TEST_F(TurnServiceTest, GlobalAndProjectInstructionsFollowExplicitHierarchyAndPrecedence) {
  const fs::path project_root = root_ / "project";
  const fs::path intermediate = project_root / "packages";
  workspace_ = intermediate / "app";
  fs::create_directories(workspace_);
  fs::create_directories(root_ / "data");
  std::ofstream(root_ / "AGENTS.md") << "UNRELATED-PARENT-INSTRUCTIONS";
  std::ofstream(root_ / "data" / "AGENTS.md") << "GLOBAL-INSTRUCTIONS";
  std::ofstream(project_root / "AGENTS.md")
      << "ROOT-INSTRUCTIONS\nShared rule: root";
  std::ofstream(intermediate / "CLAUDE.md")
      << "MIDDLE-CLAUDE-INSTRUCTIONS\nShared rule: middle";
  std::ofstream(intermediate / "AGENTS.md") << "MIDDLE-AGENTS-MUST-NOT-WIN";
  std::ofstream(workspace_ / "AGENTS.md")
      << "WORKSPACE-INSTRUCTIONS\nShared rule: workspace";

  TurnService service(config_, *store_);
  auto contexts = std::make_shared<std::vector<CapturedProviderContext>>();
  service.SetProviderFactory([contexts](agent_runtime::Api) {
    auto provider = std::make_unique<ScriptedProvider>(std::vector<AssistantMessage>{Text("ok")});
    provider->provider_contexts = contexts;
    return std::unique_ptr<agent_runtime::Provider>(std::move(provider));
  });
  TurnRequest request = Request("hello");
  request.project_root = project_root;
  const RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_EQ(contexts->size(), 1u);
  const std::string& prompt = (*contexts)[0].system_prompt;
  const std::size_t global = prompt.find("GLOBAL-INSTRUCTIONS");
  const std::size_t precedence = prompt.find(
      "Project instructions apply from the Project root down to the working directory");
  const std::size_t root = prompt.find("ROOT-INSTRUCTIONS");
  const std::size_t middle = prompt.find("MIDDLE-CLAUDE-INSTRUCTIONS");
  const std::size_t workspace = prompt.find("WORKSPACE-INSTRUCTIONS");
  EXPECT_NE(global, std::string::npos);
  EXPECT_NE(precedence, std::string::npos);
  EXPECT_NE(root, std::string::npos);
  EXPECT_NE(middle, std::string::npos);
  EXPECT_NE(workspace, std::string::npos);
  EXPECT_LT(global, precedence);
  EXPECT_LT(precedence, root);
  EXPECT_LT(root, middle);
  EXPECT_LT(middle, workspace);
  EXPECT_EQ(prompt.find("MIDDLE-AGENTS-MUST-NOT-WIN"), std::string::npos);
  EXPECT_EQ(prompt.find("UNRELATED-PARENT-INSTRUCTIONS"), std::string::npos);
  EXPECT_NE(prompt.find("Shared rule: workspace"), std::string::npos);
}

TEST_F(TurnServiceTest, GlobalAndProjectInstructionsShareTheMarked32KiBBudget) {
  const fs::path project_root = root_ / "project";
  workspace_ = project_root / "workspace";
  fs::create_directories(workspace_);
  fs::create_directories(root_ / "data");
  std::ofstream(root_ / "data" / "AGENTS.md")
      << "GLOBAL-BEGIN\n" << std::string(12 * 1024, 'g') << "\nGLOBAL-END";
  std::ofstream(project_root / "AGENTS.md")
      << "ROOT-BEGIN\n" << std::string(12 * 1024, 'r') << "\nROOT-END";
  std::ofstream(workspace_ / "AGENTS.md")
      << "WORKSPACE-BEGIN\n" << std::string(12 * 1024, 'w') << "\nWORKSPACE-END";

  TurnService service(config_, *store_);
  auto contexts = std::make_shared<std::vector<CapturedProviderContext>>();
  service.SetProviderFactory([contexts](agent_runtime::Api) {
    auto provider = std::make_unique<ScriptedProvider>(std::vector<AssistantMessage>{Text("ok")});
    provider->provider_contexts = contexts;
    return std::unique_ptr<agent_runtime::Provider>(std::move(provider));
  });
  TurnRequest request = Request("hello");
  request.project_root = project_root;
  const RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_EQ(contexts->size(), 1u);
  const std::string& prompt = (*contexts)[0].system_prompt;
  const std::size_t instructions = prompt.find("As you answer the user's questions");
  ASSERT_NE(instructions, std::string::npos);
  EXPECT_LE(prompt.size() - instructions, 32 * 1024);
  EXPECT_NE(prompt.find("Instructions truncated to fit MiniMax Code's 32 KiB"),
            std::string::npos);
  EXPECT_NE(prompt.find("WORKSPACE-BEGIN"), std::string::npos);
  EXPECT_NE(prompt.find("ROOT-BEGIN"), std::string::npos);
  EXPECT_EQ(prompt.find("GLOBAL-END"), std::string::npos);
  EXPECT_NE(prompt.find("Read the source AGENTS.md/CLAUDE.md files directly"),
            std::string::npos);
}

TEST_F(TurnServiceTest, WorkPromptModeKeepsItsPreparedPromptAndTools) {
  TurnService service(config_, *store_);
  auto contexts = std::make_shared<std::vector<CapturedProviderContext>>();
  service.SetProviderFactory([contexts](agent_runtime::Api) {
    auto provider = std::make_unique<ScriptedProvider>(std::vector<AssistantMessage>{Text("ok")});
    provider->provider_contexts = contexts;
    return std::unique_ptr<agent_runtime::Provider>(std::move(provider));
  });

  TurnRequest request = Request("write a summary");
  request.prompt_mode = protocol::PromptMode::kWork;
  const RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_EQ(contexts->size(), 1u);
  EXPECT_NE((*contexts)[0].system_prompt.find("knowledge work: research, documents, analysis and planning"),
            std::string::npos);
  EXPECT_NE((*contexts)[0].system_prompt.find("Workspace: " + workspace_.string()),
            std::string::npos);
  EXPECT_FALSE((*contexts)[0].tools.empty());
}

TEST_F(TurnServiceTest, LightweightMetadataOnTaskOrChildSessionsKeepsStandardProviderContext) {
  TurnService service(config_, *store_);
  auto contexts = std::make_shared<std::vector<CapturedProviderContext>>();
  service.SetProviderFactory([contexts](agent_runtime::Api) {
    auto provider = std::make_unique<ScriptedProvider>(std::vector<AssistantMessage>{Text("ok")});
    provider->provider_contexts = contexts;
    return std::unique_ptr<agent_runtime::Provider>(std::move(provider));
  });

  for (int scenario = 0; scenario < 2; ++scenario) {
    protocol::SessionMetadata session;
    session.workspace_dir = workspace_.string();
    session.context_mode = protocol::ContextMode::kLightweight;
    if (scenario == 0) {
      session.kind = protocol::SessionKind::kTask;
    } else {
      session.type = protocol::SessionTypeView::kBranch;
      session.parent_session_id = "parent-session";
    }
    std::string error;
    ASSERT_TRUE(store_->Create(session, error)) << error;

    TurnRequest request = Request("hello");
    request.session_id = session.session_id;
    const RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);
    ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  }

  protocol::SessionMetadata legacy_session;
  legacy_session.workspace_dir = workspace_.string();
  legacy_session.context_mode = protocol::ContextMode::kLightweight;
  nlohmann::json legacy_metadata = protocol::SessionMetadataToJson(legacy_session);
  legacy_metadata.erase("kind");
  std::string error;
  ASSERT_TRUE(protocol::SessionMetadataFromJson(legacy_metadata, legacy_session, error)) << error;
  ASSERT_FALSE(legacy_session.has_session_kind);
  ASSERT_TRUE(store_->Create(legacy_session, error)) << error;
  TurnRequest legacy_request = Request("hello");
  legacy_request.session_id = legacy_session.session_id;
  const RunOutcome legacy_outcome =
      service.Run(legacy_request, agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(legacy_outcome.status, protocol::ExecStatus::kSucceeded) << legacy_outcome.error.message;

  ASSERT_EQ(contexts->size(), 3u);
  for (const CapturedProviderContext& context : *contexts) {
    EXPECT_NE(context.system_prompt.find("expert coding assistant"), std::string::npos);
    EXPECT_FALSE(context.tools.empty());
  }
}

TEST_F(TurnServiceTest, ResumesASessionAndKeepsHistory) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  script->push_back(Text("first"));
  script->push_back(Text("second"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });

  RunOutcome first = service.Run(Request("one"), agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(first.status, protocol::ExecStatus::kSucceeded);

  TurnRequest second_request = Request("two");
  second_request.session_id = first.ids.session_id;
  RunOutcome second = service.Run(second_request, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(second.status, protocol::ExecStatus::kSucceeded);
  EXPECT_TRUE(second.resumed);
  EXPECT_EQ(second.ids.session_id, first.ids.session_id);

  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(second.ids.session_id, loaded, error)) << error;
  std::vector<agent_runtime::Message> ledger = store_->LoadLedger(loaded, error);
  EXPECT_EQ(ledger.size(), 4u);
}

TEST_F(TurnServiceTest, ContinuesTheLatestSessionInTheWorkspace) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  script->push_back(Text("first"));
  script->push_back(Text("second"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });

  RunOutcome first = service.Run(Request("one"), agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(first.status, protocol::ExecStatus::kSucceeded);
  TurnRequest request = Request("two");
  request.continue_session = true;
  RunOutcome second = service.Run(request, agent_core::TurnEvents{}, nullptr);
  EXPECT_TRUE(second.resumed);
  EXPECT_EQ(second.ids.session_id, first.ids.session_id);
}

TEST_F(TurnServiceTest, FailsWithoutAnApiKey) {
  config_.providers["minimax"].api_key.clear();
  config_.providers["minimax"].api_key_env = "MCODE_MISSING_KEY";
  TurnService service(config_, *store_);
  RunOutcome outcome = service.Run(Request("hi"), agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kFailed);
  EXPECT_EQ(outcome.error.code, "NO_API_KEY");
  EXPECT_EQ(outcome.error.category, shared::ErrorCategory::kConfig);
}

TEST_F(TurnServiceTest, ValidatesEffortBeforeCallingTheModel) {
  TurnService service(config_, *store_);
  service.SetProviderFactory([](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider({Text("x")}));
  });
  TurnRequest request = Request("hi");
  request.effort = "ultra";
  RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kFailed);
  EXPECT_EQ(outcome.error.code, "INVALID_EFFORT");
}

TEST_F(TurnServiceTest, InjectsAFirstTurnReminderWithoutPersistingIt) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  script->push_back(Text("ok"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });

  auto counts = std::make_shared<std::vector<std::size_t>>();
  service.SetProviderFactory([counts](agent_runtime::Api) {
    auto provider = std::make_unique<ScriptedProvider>(std::vector<AssistantMessage>{Text("ok")});
    provider->external = counts;
    return std::unique_ptr<agent_runtime::Provider>(std::move(provider));
  });

  RunOutcome outcome = service.Run(Request("hi"), agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded);
  ASSERT_EQ(counts->size(), 1u);
  EXPECT_EQ((*counts)[0], 2u);  // reminder + user prompt

  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(outcome.ids.session_id, loaded, error)) << error;
  std::vector<agent_runtime::Message> ledger = store_->LoadLedger(loaded, error);
  ASSERT_EQ(ledger.size(), 2u);
  EXPECT_EQ(std::get<agent_runtime::UserMessage>(ledger[0]).text, "hi");
}

TEST_F(TurnServiceTest, PermissionRulesFromDiskDenyTheToolCall) {
  {
    fs::create_directories(root_ / "data");
    std::ofstream out(root_ / "data" / "permission.json");
    out << R"({"version":2,"deny":[{"tool_name":"bash","matcher":{"kind":"command",)"
           R"("pattern":"rm:*"},"rule_content":"rm:*"}]})";
  }
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  AssistantMessage call;
  call.content.push_back(ToolCallBlock{"c1", "bash", {{"command", "rm -rf build"}}});
  call.stop_reason = StopReason::kToolUse;
  script->push_back(call);
  script->push_back(Text("denied"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });

  RunOutcome outcome = service.Run(Request("clean"), agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded);
  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(outcome.ids.session_id, loaded, error)) << error;
  std::vector<agent_runtime::Message> ledger = store_->LoadLedger(loaded, error);
  ASSERT_EQ(ledger.size(), 4u);
  const auto& result = std::get<agent_runtime::ToolResultMessage>(ledger[2]);
  EXPECT_TRUE(result.is_error);
  EXPECT_NE(result.text.find("Denied by global permission rule"), std::string::npos);
}

TEST_F(TurnServiceTest, BashRunInBackgroundStartsWithTheTaskManager) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  AssistantMessage call;
  call.content.push_back(ToolCallBlock{
      "c1", "bash", {{"command", "echo bg"}, {"run_in_background", true}, {"description", "bg"}}});
  call.stop_reason = StopReason::kToolUse;
  script->push_back(call);
  script->push_back(Text("started"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });

  RunOutcome outcome = service.Run(Request("bg"), agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded);
  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(outcome.ids.session_id, loaded, error)) << error;
  std::vector<agent_runtime::Message> ledger = store_->LoadLedger(loaded, error);
  ASSERT_EQ(ledger.size(), 4u);
  const auto& result = std::get<agent_runtime::ToolResultMessage>(ledger[2]);
  EXPECT_FALSE(result.is_error);
  EXPECT_NE(result.text.find("Started background task bg_"), std::string::npos);
}

TEST_F(TurnServiceTest, ExecutesCoreToolsInsideTheWorkspace) {
  {
    std::ofstream out(workspace_ / "note.txt");
    out << "hello\n";
  }
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::vector<AssistantMessage>>();
  AssistantMessage call;
  call.content.push_back(ToolCallBlock{"c1", "read", {{"path", "note.txt"}}});
  call.stop_reason = StopReason::kToolUse;
  script->push_back(call);
  script->push_back(Text("read it"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ScriptedProvider(*script));
  });
  RunOutcome outcome = service.Run(Request("read note"), agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kSucceeded);
  EXPECT_EQ(outcome.answer, "read it");
  EXPECT_EQ(outcome.steps, 2);
}

}  // namespace
}  // namespace mcode::app

namespace mcode::app {
namespace {

// A Session whose ledger holds `messages` alternating user/assistant texts of
// `chars` characters each. Used to drive the context manager to compaction.
protocol::SessionMetadata SeedLongSession(SessionStore& store, const fs::path& workspace,
                                          int messages, std::size_t chars) {
  protocol::SessionMetadata metadata;
  metadata.workspace_dir = workspace.string();
  metadata.model.provider_id = "minimax";
  metadata.model.model_id = "MiniMax-M3.1-Flash";
  std::string error;
  EXPECT_TRUE(store.Create(metadata, error)) << error;
  std::vector<agent_runtime::Message> history;
  for (int i = 0; i < messages; ++i) {
    const std::string body(chars, static_cast<char>('a' + (i % 20)));
    if (i % 2 == 0) {
      history.push_back(agent_runtime::UserMessage{body, 1});
    } else {
      AssistantMessage assistant;
      assistant.content.push_back(TextBlock{body});
      assistant.stop_reason = StopReason::kStop;
      history.push_back(assistant);
    }
  }
  EXPECT_TRUE(store.AppendLedger(metadata, history, error)) << error;
  return metadata;
}

}  // namespace

// Between the compaction trigger and the provider limit (~382k..486k tokens for
// MiniMax-M3.1-Flash), the turn must compact and then persist its own answer.
// Before the fix the post-compaction index math dropped the prompt and answer.
TEST_F(TurnServiceTest, CompactionPersistsTheReplacedHistoryAndTheAnswer) {
  protocol::SessionMetadata seeded = SeedLongSession(*store_, workspace_, 6, 280000);
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::deque<AssistantMessage>>();
  script->push_back(Text("SUMMARY-BODY"));  // the summarizer call
  script->push_back(Text("final answer"));  // the turn's answer
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new SharedScriptProvider(script));
  });

  TurnRequest request = Request("continue please");
  request.session_id = seeded.session_id;
  RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;

  std::string error;
  std::vector<agent_runtime::Message> ledger = store_->LoadLedger(seeded, error);
  EXPECT_TRUE(script->empty()) << "summary and answer calls should both have run";
  bool has_summary = false;
  for (const agent_runtime::Message& message : ledger) {
    if (const auto* user = std::get_if<agent_runtime::UserMessage>(&message)) {
      // The body is followed by the precedence note (the session has user queries)
      // and the compaction-state appendix (checkpoint-format.ts).
      if (user->text.find("<summary>\nSUMMARY-BODY\n\n") != std::string::npos &&
          user->text.find("<mavis-context-appendix version=\"6\">") != std::string::npos) {
        has_summary = true;
      }
    }
  }
  EXPECT_TRUE(has_summary);
  // The replaced ledger is archived, not discarded.
  // The pre-image is archived as compactions/<id>.json with its records, semantic
  // revision and marker; compactions/generation.json is the marker of generation 1.
  int archive_files = 0;
  fs::path archive_file;
  std::error_code ec;
  for (const auto& entry : fs::recursive_directory_iterator(root_ / "data", ec)) {
    if (entry.path().parent_path().filename() != "compactions") continue;
    if (entry.path().filename() == "generation.json") {
      std::ifstream in(entry.path());
      const std::string text((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
      EXPECT_NE(text.find("\"generation\":1"), std::string::npos);
      EXPECT_NE(text.find("\"parentSnapshot\":{"), std::string::npos);
      continue;
    }
    if (entry.path().extension() != ".json" ||
        entry.path().filename().string().rfind("env-", 0) == 0) {
      continue;
    }
    ++archive_files;
    archive_file = entry.path();
    std::ifstream in(entry.path());
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    EXPECT_NE(text.find("\"strategyVersion\":\"agent-modules-context-manager-v1\""),
              std::string::npos);
    EXPECT_NE(text.find("\"compactedMessages\":"), std::string::npos);
    EXPECT_NE(text.find("\"revision\":\"sha256:"), std::string::npos);
  }
  ASSERT_EQ(archive_files, 1);
  const std::string archive_id = archive_file.stem().string();
  std::ifstream archive_in(archive_file);
  const std::string archive_text((std::istreambuf_iterator<char>(archive_in)),
                                 std::istreambuf_iterator<char>());
  EXPECT_NE(archive_text.find("\"compactionId\":\"" + archive_id + "\""),
            std::string::npos);
  const fs::path session_dir = store_->PathsFor(seeded).dir;
  const fs::path frozen_report = archive_file.parent_path() / ("env-" + archive_id + ".json");
  EXPECT_FALSE(fs::exists(session_dir / "llm-call.json"));
  ASSERT_TRUE(fs::exists(frozen_report));
  EXPECT_NE(frozen_report, archive_file);
  std::ifstream report_in(frozen_report);
  const std::string report_text((std::istreambuf_iterator<char>(report_in)),
                                std::istreambuf_iterator<char>());
  EXPECT_NE(report_text.find("\"systemPrompt\":"), std::string::npos);
  EXPECT_EQ(store_->ActiveGeneration(seeded), 1);
  std::string lineage_error;
  EXPECT_TRUE(store_->VerifyLineage(seeded, lineage_error)) << lineage_error;
  // A changed archived record no longer matches the revision its successor names.
  for (const auto& entry : fs::recursive_directory_iterator(root_ / "data", ec)) {
    if (entry.path().parent_path().filename() != "compactions" || entry.path().extension() != ".json" ||
        entry.path().filename() == "generation.json" ||
        entry.path().filename().string().rfind("env-", 0) == 0) {
      continue;
    }
    std::string text;
    {
      std::ifstream in(entry.path());
      text.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    const std::size_t at = text.find("\"text\":\"");
    ASSERT_NE(at, std::string::npos);
    text.insert(at + 8, "TAMPERED ");
    std::ofstream(entry.path(), std::ios::trunc) << text;
  }
  EXPECT_FALSE(store_->VerifyLineage(seeded, lineage_error));
  EXPECT_NE(lineage_error.find("revision does not verify"), std::string::npos) << lineage_error;
  ASSERT_FALSE(ledger.empty());
  const auto* last = std::get_if<AssistantMessage>(&ledger.back());
  ASSERT_NE(last, nullptr);
  EXPECT_EQ(agent_runtime::TextOf(*last), "final answer");
}

// Above the provider input limit, compaction is the remedy: admission must not
// refuse the Session before the context manager has had a chance to compact.
TEST_F(TurnServiceTest, OversizedSessionIsCompactedNotRejectedAtAdmission) {
  protocol::SessionMetadata seeded = SeedLongSession(*store_, workspace_, 6, 400000);
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::deque<AssistantMessage>>();
  script->push_back(Text("SUMMARY-BODY"));
  script->push_back(Text("final answer"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new SharedScriptProvider(script));
  });

  TurnRequest request = Request("continue please");
  request.session_id = seeded.session_id;
  RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);
  EXPECT_NE(outcome.error.code, "CONTEXT_WINDOW_EXCEEDED");
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
}

}  // namespace mcode::app
