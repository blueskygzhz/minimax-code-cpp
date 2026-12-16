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
                         "providers:\n"
                         "  minimax:\n"
                         "    baseUrl: https://proxy.invalid/v1\n"
                         "    apiKey: secret\n"
                         "    compat:\n"
                         "      maxTokensField: max_tokens\n"
                         "      supportsUsageInStreaming: false\n"
                         "      supportsReasoningEffort: true\n"
                         "      thinkingFormat: openrouter\n"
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
                         "          thinkingFormat: qwen\n";
  Config config;
  std::string error;
  ASSERT_TRUE(LoadConfigFile(path, config, error)) << error;
  EXPECT_EQ(config.model, "minimax/MiniMax-M3");
  ASSERT_EQ(config.providers.count("minimax"), 1u);
  EXPECT_EQ(config.providers["minimax"].base_url, "https://proxy.invalid/v1");
  EXPECT_EQ(config.providers["minimax"].api_key, "secret");
  EXPECT_EQ(config.providers["minimax"].max_tokens_field.value_or(""), "max_tokens");
  ASSERT_TRUE(config.providers["minimax"].supports_usage_in_streaming.has_value());
  EXPECT_FALSE(*config.providers["minimax"].supports_usage_in_streaming);
  ASSERT_TRUE(config.providers["minimax"].supports_reasoning_effort.has_value());
  EXPECT_TRUE(*config.providers["minimax"].supports_reasoning_effort);
  EXPECT_EQ(config.providers["minimax"].thinking_format.value_or(""), "openrouter");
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
  EXPECT_EQ(model->second.thinking_level_map.at("high").value_or(""), "HIGH");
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
  ModelConfigOverrides& override =
      config.providers["minimax"].models["MiniMax-M3.1-Flash"];
  override.reasoning = false;
  override.compat.max_tokens_field = "max_completion_tokens";
  override.compat.supports_usage_in_streaming = true;
  override.compat.supports_reasoning_effort = true;
  override.compat.thinking_format = "qwen";
  override.thinking_level_map["high"] = "HIGH";
  override.thinking_level_map["off"] = std::nullopt;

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
