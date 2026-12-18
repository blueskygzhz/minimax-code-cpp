#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "agent-runtime/model_resolver.h"
#include "config/config.h"
#include "config/data_dir.h"
#include "config/model_catalog.h"
#include "config/yaml_subset.h"

namespace mcode::config {
namespace fs = std::filesystem;
namespace {

class ScopedEnvironmentVariable {
 public:
  explicit ScopedEnvironmentVariable(std::string name) : name_(std::move(name)) {
    if (const char* value = std::getenv(name_.c_str()); value != nullptr) previous_ = value;
  }
  ~ScopedEnvironmentVariable() {
    if (previous_) {
      setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
  }
  void Set(const std::string& value) { setenv(name_.c_str(), value.c_str(), 1); }
  void Unset() { unsetenv(name_.c_str()); }

 private:
  std::string name_;
  std::optional<std::string> previous_;
};

class ConfigTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-config-" + std::to_string(getpid()));
    fs::create_directories(root_);
    setenv("MINIMAX_DATA_DIR", root_.c_str(), 1);
  }
  void TearDown() override {
    unsetenv("MINIMAX_DATA_DIR");
    std::error_code ec;
    fs::remove_all(root_, ec);
  }
  fs::path root_;
};

TEST_F(ConfigTest, ParsesNestedYamlAndLists) {
  const std::string yaml =
      "model: minimax/MiniMax-M4\n"
      "permission:\n"
      "  mode: full\n"
      "providers:\n"
      "  minimax:\n"
      "    baseUrl: https://example.invalid/v1\n"
      "    apiKeyEnv: CUSTOM_KEY\n"
      "hooks:\n"
      "  - event: PreToolUse\n"
      "    match: bash\n"
      "    command: ./check.sh\n"
      "    timeout: 3\n";
  nlohmann::json document;
  std::string error;
  ASSERT_TRUE(ParseYamlSubset(yaml, document, error)) << error;
  EXPECT_EQ(document["model"], "minimax/MiniMax-M4");
  EXPECT_EQ(document["permission"]["mode"], "full");
  EXPECT_EQ(document["providers"]["minimax"]["baseUrl"], "https://example.invalid/v1");
  ASSERT_TRUE(document["hooks"].is_array());
  ASSERT_EQ(document["hooks"].size(), 1u);
  EXPECT_EQ(document["hooks"][0]["event"], "PreToolUse");
  EXPECT_EQ(document["hooks"][0]["timeout"], 3);
}

TEST_F(ConfigTest, ParsesMcpServers) {
  const std::string yaml =
      "mcpServers:\n"
      "  files:\n"
      "    command: npx\n"
      "    args:\n"
      "      - -y\n"
      "      - @modelcontextprotocol/server-filesystem\n"
      "    env:\n"
      "      ROOT: /tmp\n"
      "    timeout: 12\n";
  const fs::path path = root_ / "config.yaml";
  {
    std::ofstream out(path);
    out << yaml;
  }
  Config config;
  std::string error;
  ASSERT_TRUE(LoadConfigFile(path, config, error)) << error;
  ASSERT_EQ(config.mcp_servers.size(), 1u);
  EXPECT_EQ(config.mcp_servers[0].name, "files");
  EXPECT_EQ(config.mcp_servers[0].command, "npx");
  ASSERT_EQ(config.mcp_servers[0].args.size(), 2u);
  EXPECT_EQ(config.mcp_servers[0].args[1], "@modelcontextprotocol/server-filesystem");
  EXPECT_EQ(config.mcp_servers[0].env["ROOT"], "/tmp");
  EXPECT_EQ(config.mcp_servers[0].timeout_seconds, 12);
}

TEST_F(ConfigTest, ParsesAcpAgents) {
  const std::string yaml =
      "acpAgents:\n"
      "  helper:\n"
      "    command: ./build/mcode\n"
      "    args:\n"
      "      - acp\n"
      "    cwd: /tmp/work\n";
  const fs::path path = root_ / "config.yaml";
  {
    std::ofstream out(path);
    out << yaml;
  }
  Config config;
  std::string error;
  ASSERT_TRUE(LoadConfigFile(path, config, error)) << error;
  ASSERT_EQ(config.acp_agents.size(), 1u);
  EXPECT_EQ(config.acp_agents[0].name, "helper");
  EXPECT_EQ(config.acp_agents[0].command, "./build/mcode");
  ASSERT_EQ(config.acp_agents[0].args.size(), 1u);
  EXPECT_EQ(config.acp_agents[0].args[0], "acp");
  EXPECT_EQ(config.acp_agents[0].cwd, "/tmp/work");
}

TEST_F(ConfigTest, ParsesBetaPtcFlag) {
  const fs::path path = root_ / "config.yaml";
  std::ofstream(path) << "beta:\n  ptc: true\n";
  Config config;
  std::string error;
  ASSERT_TRUE(LoadConfigFile(path, config, error)) << error;
  EXPECT_TRUE(config.ptc_enabled);

  std::ofstream(path) << "beta:\n  ptc: false\n";
  ASSERT_TRUE(LoadConfigFile(path, config, error)) << error;
  EXPECT_FALSE(config.ptc_enabled);
}

TEST_F(ConfigTest, ParsesSubagentModel) {
  const fs::path path = root_ / "config.yaml";
  Config config;
  std::string error;
  // Unset: worker children keep the parent's model.
  std::ofstream(path) << "model: minimax/MiniMax-M4\n";
  ASSERT_TRUE(LoadConfigFile(path, config, error)) << error;
  EXPECT_TRUE(config.subagent_model.empty());

  std::ofstream(path) << "model: minimax/MiniMax-M4\n"
                         "subagentModel: minimax/MiniMax-M3.1-Flash\n";
  ASSERT_TRUE(LoadConfigFile(path, config, error)) << error;
  EXPECT_EQ(config.model, "minimax/MiniMax-M4");
  EXPECT_EQ(config.subagent_model, "minimax/MiniMax-M3.1-Flash");

  // A value that is not "<provider>/<model>" is a config error, not a silent default.
  std::ofstream(path) << "subagentModel: MiniMax-M3.1-Flash\n";
  EXPECT_FALSE(LoadConfigFile(path, config, error));
  EXPECT_NE(error.find("subagentModel"), std::string::npos) << error;
}

TEST_F(ConfigTest, ParsesMcpToolSearchSettings) {
  const fs::path path = root_ / "config.yaml";
  std::ofstream(path) << "mcpToolSearch:\n  enabled: false\n  thresholdPct: 0.2\n"
                         "  minDeferCount: 3\n  topKDefault: 7\n  topKMax: 9\n";
  Config config;
  std::string error;
  ASSERT_TRUE(LoadConfigFile(path, config, error)) << error;
  EXPECT_FALSE(config.mcp_tool_search.enabled);
  ASSERT_TRUE(config.mcp_tool_search.threshold_pct.has_value());
  EXPECT_DOUBLE_EQ(*config.mcp_tool_search.threshold_pct, 0.2);
  EXPECT_EQ(config.mcp_tool_search.min_defer_count, 3);
  EXPECT_EQ(config.mcp_tool_search.top_k_default, 7);
  EXPECT_EQ(config.mcp_tool_search.top_k_max, 9);
}

TEST_F(ConfigTest, McpToolSearchDefaultsWhenUnset) {
  const fs::path path = root_ / "config.yaml";
  std::ofstream(path) << "model: minimax/MiniMax-M3\n";
  Config config;
  std::string error;
  ASSERT_TRUE(LoadConfigFile(path, config, error)) << error;
  EXPECT_TRUE(config.mcp_tool_search.enabled);
  EXPECT_FALSE(config.mcp_tool_search.threshold_pct.has_value());
  EXPECT_EQ(config.mcp_tool_search.min_defer_count, 1);
}

TEST_F(ConfigTest, ParsesAssignmentConcurrency) {
  const fs::path path = root_ / "config.yaml";
  Config config;
  std::string error;
  // Unset: the default of 20 concurrent assignments.
  std::ofstream(path) << "model: minimax/MiniMax-M3\n";
  ASSERT_TRUE(LoadConfigFile(path, config, error)) << error;
  EXPECT_EQ(config.assignment_concurrency, 20);

  std::ofstream(path) << "assignmentConcurrency: 2\n";
  ASSERT_TRUE(LoadConfigFile(path, config, error)) << error;
  EXPECT_EQ(config.assignment_concurrency, 2);
}

TEST_F(ConfigTest, RejectsNonPositiveOrNonIntegerAssignmentConcurrency) {
  const fs::path path = root_ / "config.yaml";
  Config config;
  std::string error;
  for (const char* value : {"0", "-1", "1.5", "many", "null"}) {
    std::ofstream(path) << "assignmentConcurrency: " << value << "\n";
    error.clear();
    EXPECT_FALSE(LoadConfigFile(path, config, error)) << value;
    EXPECT_NE(error.find("assignmentConcurrency"), std::string::npos) << value << ": " << error;
  }
}

TEST_F(ConfigTest, RejectsInvalidIndentation) {
  nlohmann::json document;
  std::string error;
  EXPECT_FALSE(ParseYamlSubset("a:\n\tb: 1\n", document, error));
  EXPECT_FALSE(error.empty());
}

TEST_F(ConfigTest, LoadsConfigWithDefaultsAndOverrides) {
  fs::path path = root_ / "config.yaml";
  std::ofstream(path) << "model: minimax/MiniMax-M3\n"
                         "permission: smart\n"
                         "compaction:\n"
                         "  requestShape: isolated\n"
                         "providers:\n"
                         "  minimax:\n"
                         "    baseUrl: https://proxy.invalid/v1\n"
                         "    apiKey: secret\n"
                         "    compat:\n"
                         "      maxTokensField: max_tokens\n"
                         "      supportsUsageInStreaming: false\n"
                         "      supportsReasoningEffort: true\n"
                         "      thinkingFormat: openrouter\n"
                         "      sendSessionAffinityHeaders: false\n"
                         "      supportsCacheControlOnTools: true\n"
                         "      supportsStore: false\n"
                         "      supportsDeveloperRole: true\n"
                         "      supportsStrictMode: false\n"
                         "      requiresToolResultName: true\n"
                         "      requiresAssistantAfterToolResult: true\n"
                         "      requiresThinkingAsText: true\n"
                         "      requiresReasoningContentOnAssistantMessages: true\n"
                         "      zaiToolStream: true\n"
                         "      supportsLongCacheRetention: false\n"
                         "      cacheControlFormat: anthropic\n"
                         "      openRouterRouting:\n"
                         "        allow_fallbacks: false\n"
                         "        order:\n"
                         "          - provider-a\n"
                         "      vercelGatewayRouting:\n"
                         "        only:\n"
                         "          - provider-b\n"
                         "    thinkingLevelMap:\n"
                         "      low: PROVIDER_LOW\n"
                         "      high: PROVIDER_HIGH\n"
                         "    models:\n"
                         "      MiniMax-M3:\n"
                         "        reasoning: false\n"
                         "        thinkingLevelMap:\n"
                         "          high: HIGH\n"
                         "          off: null\n"
                         "        compat:\n"
                         "          maxTokensField: max_completion_tokens\n"
                         "          supportsUsageInStreaming: true\n"
                         "          supportsReasoningEffort: false\n"
                         "          thinkingFormat: qwen\n"
                         "          sendSessionAffinityHeaders: true\n"
                         "          supportsCacheControlOnTools: false\n"
                         "          supportsStore: true\n"
                         "          supportsDeveloperRole: false\n"
                         "          supportsStrictMode: true\n"
                         "          requiresToolResultName: false\n"
                         "          requiresAssistantAfterToolResult: false\n"
                         "          requiresThinkingAsText: false\n"
                         "          requiresReasoningContentOnAssistantMessages: false\n"
                         "          zaiToolStream: false\n"
                         "          supportsLongCacheRetention: true\n"
                         "          cacheControlFormat: anthropic\n"
                         "          openRouterRouting:\n"
                         "            only:\n"
                         "              - provider-c\n"
                         "          vercelGatewayRouting:\n"
                         "            order:\n"
                         "              - provider-d\n";
  Config config;
  std::string error;
  ASSERT_TRUE(LoadConfigFile(path, config, error)) << error;
  EXPECT_EQ(config.model, "minimax/MiniMax-M3");
  EXPECT_EQ(config.compaction_request_shape, "isolated");
  ASSERT_EQ(config.providers.count("minimax"), 1u);
  EXPECT_EQ(config.providers["minimax"].base_url, "https://proxy.invalid/v1");
  EXPECT_EQ(config.providers["minimax"].api_key, "secret");
  EXPECT_EQ(config.providers["minimax"].max_tokens_field.value_or(""), "max_tokens");
  ASSERT_TRUE(config.providers["minimax"].supports_usage_in_streaming.has_value());
  EXPECT_FALSE(*config.providers["minimax"].supports_usage_in_streaming);
  ASSERT_TRUE(config.providers["minimax"].supports_reasoning_effort.has_value());
  EXPECT_TRUE(*config.providers["minimax"].supports_reasoning_effort);
  EXPECT_EQ(config.providers["minimax"].thinking_format.value_or(""), "openrouter");
  ASSERT_TRUE(config.providers["minimax"].send_session_affinity_headers.has_value());
  EXPECT_FALSE(*config.providers["minimax"].send_session_affinity_headers);
  ASSERT_TRUE(config.providers["minimax"].supports_cache_control_on_tools.has_value());
  EXPECT_TRUE(*config.providers["minimax"].supports_cache_control_on_tools);
  EXPECT_FALSE(config.providers["minimax"].supports_store.value());
  EXPECT_TRUE(config.providers["minimax"].supports_developer_role.value());
  EXPECT_FALSE(config.providers["minimax"].supports_strict_mode.value());
  EXPECT_TRUE(config.providers["minimax"].requires_tool_result_name.value());
  EXPECT_TRUE(config.providers["minimax"].requires_assistant_after_tool_result.value());
  EXPECT_TRUE(config.providers["minimax"].requires_thinking_as_text.value());
  EXPECT_TRUE(config.providers["minimax"].requires_reasoning_content_on_assistant_messages.value());
  EXPECT_TRUE(config.providers["minimax"].zai_tool_stream.value());
  EXPECT_FALSE(config.providers["minimax"].supports_long_cache_retention.value());
  EXPECT_EQ(config.providers["minimax"].cache_control_format.value_or(""), "anthropic");
  EXPECT_EQ(config.providers["minimax"].openrouter_routing.value()["allow_fallbacks"], false);
  EXPECT_EQ(config.providers["minimax"].vercel_gateway_routing.value()["only"][0], "provider-b");
  EXPECT_EQ(config.providers["minimax"].thinking_level_map["low"].value_or(""), "PROVIDER_LOW");
  const auto model = config.providers["minimax"].models.find("MiniMax-M3");
  ASSERT_NE(model, config.providers["minimax"].models.end());
  ASSERT_TRUE(model->second.reasoning.has_value());
  EXPECT_FALSE(*model->second.reasoning);
  EXPECT_EQ(model->second.compat.thinking_format.value_or(""), "qwen");
  EXPECT_EQ(model->second.compat.max_tokens_field.value_or(""), "max_completion_tokens");
  ASSERT_TRUE(model->second.compat.supports_usage_in_streaming.has_value());
  EXPECT_TRUE(*model->second.compat.supports_usage_in_streaming);
  ASSERT_TRUE(model->second.compat.supports_reasoning_effort.has_value());
  EXPECT_FALSE(*model->second.compat.supports_reasoning_effort);
  ASSERT_TRUE(model->second.compat.send_session_affinity_headers.has_value());
  EXPECT_TRUE(*model->second.compat.send_session_affinity_headers);
  ASSERT_TRUE(model->second.compat.supports_cache_control_on_tools.has_value());
  EXPECT_FALSE(*model->second.compat.supports_cache_control_on_tools);
  EXPECT_TRUE(model->second.compat.supports_store.value());
  EXPECT_FALSE(model->second.compat.supports_developer_role.value());
  EXPECT_TRUE(model->second.compat.supports_strict_mode.value());
  EXPECT_FALSE(model->second.compat.requires_tool_result_name.value());
  EXPECT_FALSE(model->second.compat.requires_assistant_after_tool_result.value());
  EXPECT_FALSE(model->second.compat.requires_thinking_as_text.value());
  EXPECT_FALSE(model->second.compat.requires_reasoning_content_on_assistant_messages.value());
  EXPECT_FALSE(model->second.compat.zai_tool_stream.value());
  EXPECT_TRUE(model->second.compat.supports_long_cache_retention.value());
  EXPECT_EQ(model->second.compat.cache_control_format.value_or(""), "anthropic");
  EXPECT_EQ(model->second.compat.openrouter_routing.value()["only"][0], "provider-c");
  EXPECT_EQ(model->second.compat.vercel_gateway_routing.value()["order"][0], "provider-d");
  EXPECT_EQ(model->second.thinking_level_map.at("high").value_or(""), "HIGH");
  EXPECT_EQ(model->second.thinking_level_map.at("low").value_or(""), "PROVIDER_LOW");
  ASSERT_TRUE(model->second.thinking_level_map.count("off"));
  EXPECT_FALSE(model->second.thinking_level_map.at("off").has_value());
  // Built-in providers stay available.
  EXPECT_EQ(config.providers.count("minimax-anthropic"), 1u);
}

TEST_F(ConfigTest, MissingExplicitConfigIsAnError) {
  Config config;
  std::string error;
  EXPECT_FALSE(LoadConfig(root_, fs::path(root_ / "missing.yaml"), config, error));
  EXPECT_FALSE(error.empty());
}

TEST_F(ConfigTest, MissingDefaultConfigIsNotAnError) {
  Config config;
  std::string error;
  ASSERT_TRUE(LoadConfig(root_, std::nullopt, config, error)) << error;
  EXPECT_EQ(config.model, "minimax/MiniMax-M3.1-Flash");
  EXPECT_EQ(config.permission, protocol::PermissionMode::kSmart);
  EXPECT_EQ(config.compaction_request_shape, "shared_prefix");
}

TEST_F(ConfigTest, ResolvesDataDirFromEnvironment) {
  std::string error;
  EXPECT_EQ(ResolveDataDir(std::nullopt, error), root_);
}

TEST_F(ConfigTest, ResolvesProfileDataDirWithTuiPriorityAndValidation) {
  ScopedEnvironmentVariable data_dir("MINIMAX_DATA_DIR");
  ScopedEnvironmentVariable home("HOME");
  ScopedEnvironmentVariable profile("MINIMAX_PROFILE");
  data_dir.Unset();
  home.Set(root_.string());
  profile.Set("environment");

  std::string error;
  EXPECT_EQ(ResolveDataDir(std::nullopt, error), root_ / ".minimax-environment");
  EXPECT_TRUE(error.empty());
  EXPECT_EQ(ResolveDataDir(std::string("explicit"), error), root_ / ".minimax-explicit");
  EXPECT_EQ(ResolveDataDir(std::string("default"), error), root_ / ".minimax");

  const std::vector<std::string> valid_profiles = {"a", "A9", "a.b", "a_b", "a-b",
                                                    std::string(64, 'z')};
  for (const std::string& valid : valid_profiles) {
    EXPECT_EQ(ResolveDataDir(valid, error), root_ / (".minimax-" + valid)) << valid;
    EXPECT_TRUE(error.empty()) << valid;
  }

  const std::vector<std::string> invalid = {"",         "-x",         "a..b",     "name.",
                                            "name ",    "a b",        "a/b",      "a\\b",
                                            "CON",      "con.txt",    "COM1",     "lpt9.log",
                                            std::string(65, 'a')};
  for (const std::string& name : invalid) {
    EXPECT_TRUE(ResolveDataDir(name, error).empty()) << name;
    EXPECT_NE(error.find("--profile"), std::string::npos) << name << ": " << error;

    if (!name.empty()) {
      profile.Set(name);
      EXPECT_TRUE(ResolveDataDir(std::nullopt, error).empty()) << name;
      EXPECT_NE(error.find("MINIMAX_PROFILE"), std::string::npos) << name << ": " << error;
    }
  }
  profile.Set("");
  EXPECT_EQ(ResolveDataDir(std::nullopt, error), root_ / ".minimax");

  profile.Set("../ignored-by-data-dir-override");
  data_dir.Set((root_ / "override").string());
  EXPECT_EQ(ResolveDataDir(std::nullopt, error), root_ / "override");
  EXPECT_TRUE(error.empty());
  EXPECT_EQ(ResolveDataDir(std::string("valid-cli"), error), root_ / "override");
  EXPECT_TRUE(ResolveDataDir(std::string("../invalid"), error).empty());
  EXPECT_NE(error.find("--profile"), std::string::npos);
}

TEST(ModelCatalogTest, ShipsTheMiniMaxRoster) {
  const ModelSpec* model = FindModel("minimax", "MiniMax-M3.1-Flash");
  ASSERT_NE(model, nullptr);
  EXPECT_EQ(model->output_limit, 128000);
  EXPECT_EQ(model->effort_options.size(), 6u);
  EXPECT_NE(FindProvider("minimax-anthropic"), nullptr);
  EXPECT_EQ(FindModel("minimax", "unknown"), nullptr);
}

TEST(ModelResolverTest, ParsesProviderModelAndVariant) {
  agent_runtime::ModelReference reference;
  std::string error;
  ASSERT_TRUE(ParseModelReference("minimax/MiniMax-M3.1-Flash#thinking", reference, error));
  EXPECT_EQ(reference.provider_id, "minimax");
  EXPECT_EQ(reference.model_id, "MiniMax-M3.1-Flash");
  EXPECT_EQ(reference.variant, "thinking");
  EXPECT_FALSE(ParseModelReference("MiniMax-M3.1-Flash", reference, error));
  EXPECT_FALSE(ParseModelReference("minimax/", reference, error));
}

TEST(ModelResolverTest, BuildsModelConfigFromProviderSettings) {
  Config config = DefaultConfig();
  config.providers["minimax"].base_url = "https://proxy.invalid/v1";
  config.providers["minimax"].api_key = "k";
  config.providers["minimax"].max_tokens_field = "max_tokens";
  config.providers["minimax"].supports_usage_in_streaming = false;
  config.providers["minimax"].supports_reasoning_effort = true;
  agent_runtime::ModelReference reference{"minimax", "MiniMax-M3.1-Flash", ""};
  agent_runtime::ModelResolution resolution;
  std::string error;
  ASSERT_TRUE(agent_runtime::ResolveModelConfig(config, reference, 0, resolution, error)) << error;
  EXPECT_EQ(resolution.model.api, agent_runtime::Api::kOpenAICompletions);
  EXPECT_EQ(resolution.model.base_url, "https://proxy.invalid/v1");
  EXPECT_EQ(resolution.model.api_key, "k");
  EXPECT_EQ(resolution.model.max_tokens, 128000);
  EXPECT_EQ(resolution.model.max_tokens_field.value_or(""), "max_tokens");
  ASSERT_TRUE(resolution.model.supports_usage_in_streaming.has_value());
  EXPECT_FALSE(*resolution.model.supports_usage_in_streaming);
  ASSERT_TRUE(resolution.model.supports_reasoning_effort.has_value());
  EXPECT_TRUE(*resolution.model.supports_reasoning_effort);
}

TEST(ModelResolverTest, PerModelCompatOverridesProviderCompat) {
  Config config = DefaultConfig();
  config.providers["minimax"].max_tokens_field = "max_tokens";
  config.providers["minimax"].supports_usage_in_streaming = false;
  config.providers["minimax"].supports_reasoning_effort = false;
  config.providers["minimax"].thinking_format = "openrouter";
  config.providers["minimax"].send_session_affinity_headers = false;
  config.providers["minimax"].supports_cache_control_on_tools = true;
  config.providers["minimax"].supports_store = false;
  config.providers["minimax"].supports_developer_role = true;
  config.providers["minimax"].supports_strict_mode = false;
  config.providers["minimax"].requires_tool_result_name = true;
  config.providers["minimax"].requires_assistant_after_tool_result = true;
  config.providers["minimax"].requires_thinking_as_text = true;
  config.providers["minimax"].requires_reasoning_content_on_assistant_messages = true;
  config.providers["minimax"].zai_tool_stream = true;
  config.providers["minimax"].supports_long_cache_retention = false;
  config.providers["minimax"].cache_control_format = "anthropic";
  config.providers["minimax"].openrouter_routing = nlohmann::json{{"only", {"a"}}};
  config.providers["minimax"].vercel_gateway_routing = nlohmann::json{{"order", {"x"}}};
  config.providers["minimax"].thinking_level_map["low"] = "PROVIDER_LOW";
  ModelConfigOverrides& model_override =
      config.providers["minimax"].models["MiniMax-M3.1-Flash"];
  model_override.reasoning = false;
  model_override.compat.max_tokens_field = "max_completion_tokens";
  model_override.compat.supports_usage_in_streaming = true;
  model_override.compat.supports_reasoning_effort = true;
  model_override.compat.thinking_format = "qwen";
  model_override.compat.send_session_affinity_headers = true;
  model_override.compat.supports_cache_control_on_tools = false;
  model_override.compat.supports_store = true;
  model_override.compat.supports_developer_role = false;
  model_override.compat.supports_strict_mode = true;
  model_override.compat.requires_tool_result_name = false;
  model_override.compat.requires_assistant_after_tool_result = false;
  model_override.compat.requires_thinking_as_text = false;
  model_override.compat.requires_reasoning_content_on_assistant_messages = false;
  model_override.compat.zai_tool_stream = false;
  model_override.compat.supports_long_cache_retention = true;
  model_override.compat.cache_control_format = "anthropic";
  model_override.compat.openrouter_routing = nlohmann::json{{"order", {"b"}}};
  model_override.compat.vercel_gateway_routing = nlohmann::json{{"only", {"y"}}};
  model_override.thinking_level_map["high"] = "HIGH";
  model_override.thinking_level_map["off"] = std::nullopt;

  agent_runtime::ModelReference reference{"minimax", "MiniMax-M3.1-Flash", ""};
  agent_runtime::ModelResolution resolution;
  std::string error;
  ASSERT_TRUE(agent_runtime::ResolveModelConfig(config, reference, 0, resolution, error)) << error;
  EXPECT_FALSE(resolution.model.reasoning);
  EXPECT_EQ(resolution.model.max_tokens_field.value_or(""), "max_completion_tokens");
  ASSERT_TRUE(resolution.model.supports_usage_in_streaming.has_value());
  EXPECT_TRUE(*resolution.model.supports_usage_in_streaming);
  ASSERT_TRUE(resolution.model.supports_reasoning_effort.has_value());
  EXPECT_TRUE(*resolution.model.supports_reasoning_effort);
  EXPECT_EQ(resolution.model.thinking_format.value_or(""), "qwen");
  ASSERT_TRUE(resolution.model.send_session_affinity_headers.has_value());
  EXPECT_TRUE(*resolution.model.send_session_affinity_headers);
  ASSERT_TRUE(resolution.model.supports_cache_control_on_tools.has_value());
  EXPECT_FALSE(*resolution.model.supports_cache_control_on_tools);
  EXPECT_EQ(resolution.model.thinking_level_map.at("high").value_or(""), "HIGH");
  ASSERT_TRUE(resolution.model.thinking_level_map.count("off"));
  EXPECT_FALSE(resolution.model.thinking_level_map.at("off").has_value());
}

TEST(ModelResolverTest, ValidatesEffortAgainstTheRoster) {
  ModelSpec spec;
  spec.effort_options = {"default", "high"};
  std::string error;
  EXPECT_TRUE(agent_runtime::ValidateEffort(spec, "minimax/MiniMax-M4", "high", error));
  EXPECT_FALSE(agent_runtime::ValidateEffort(spec, "minimax/MiniMax-M4", "xhigh", error));
  EXPECT_FALSE(error.empty());
  ModelSpec no_effort;
  EXPECT_FALSE(agent_runtime::ValidateEffort(no_effort, "minimax/MiniMax-M3", "high", error));
}

}  // namespace
}  // namespace mcode::config
