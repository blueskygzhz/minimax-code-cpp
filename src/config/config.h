#pragma once

// Runtime config: provider overrides, the default model, the permission policy
// and command hooks. Mirrors the subset of packages/config/src/config.ts that
// a headless Run consumes. The file is <dataDir>/config.yaml (or an explicit
// --config path); JSON is accepted as well.

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "protocol/runtime.h"

namespace mcode::config {

// Provider and per-model OpenAI-compatible request overrides.
struct OpenAICompatOverrides {
  std::optional<std::string> max_tokens_field;
  std::optional<bool> supports_usage_in_streaming;
  std::optional<bool> supports_reasoning_effort;
  std::optional<std::string> thinking_format;
};

struct ModelConfigOverrides {
  std::optional<bool> reasoning;
  OpenAICompatOverrides compat;
  std::map<std::string, std::optional<std::string>> thinking_level_map;
};

struct ProviderConfig : OpenAICompatOverrides {
  std::string id;
  std::string api = "openai-completions";
  std::string base_url;
  std::string api_key;
  std::string api_key_env;
  // Direct inherited compat fields remain available for existing callers.
  std::map<std::string, ModelConfigOverrides> models;
};

struct HookConfig {
  std::string event;    // canonical hook event name, e.g. "PreToolUse"
  std::string matcher;  // tool name or regex-ish glob; empty matches everything
  std::string command;  // shell command
  int timeout_seconds = 5;
};

// One stdio MCP server from the `mcpServers` mapping.
struct McpServerConfig {
  std::string name;
  std::string command;
  std::vector<std::string> args;
  std::map<std::string, std::string> env;
  std::string cwd;
  int timeout_seconds = 30;
};

struct Config {
  std::string model;  // "provider/model"
  protocol::PermissionMode permission = protocol::PermissionMode::kSmart;
  std::map<std::string, ProviderConfig> providers;
  std::vector<HookConfig> hooks;
  std::vector<McpServerConfig> mcp_servers;
  std::string source_path;  // empty for defaults
};

Config DefaultConfig();

// Parses `path` into `out`, starting from DefaultConfig(). A JSON file is
// detected by its first non-space character; everything else is read as the
// YAML subset in yaml_subset.h.
bool LoadConfigFile(const std::filesystem::path& path, Config& out, std::string& error);

// Loads <dataDir>/config.yaml unless `explicit_path` is set. A missing default
// file is not an error; a missing explicit file is.
bool LoadConfig(const std::filesystem::path& data_dir,
                const std::optional<std::filesystem::path>& explicit_path, Config& out,
                std::string& error);

// Resolves the API key for `provider`: config value, then its env var, then
// MINIMAX_API_KEY as the shared fallback.
std::string ResolveApiKey(const Config& config, const ProviderConfig& provider);

}  // namespace mcode::config
