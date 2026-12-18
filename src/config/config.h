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

#include <nlohmann/json.hpp>

#include "protocol/runtime.h"

namespace mcode::config {

// Provider and per-model OpenAI-compatible request overrides.
struct OpenAICompatOverrides {
  std::optional<std::string> max_tokens_field;
  std::optional<bool> supports_usage_in_streaming;
  std::optional<bool> supports_reasoning_effort;
  std::optional<std::string> thinking_format;
  std::optional<bool> send_session_affinity_headers;
  std::optional<bool> supports_cache_control_on_tools;
  std::optional<bool> supports_store;
  std::optional<bool> supports_developer_role;
  std::optional<bool> supports_strict_mode;
  std::optional<bool> requires_tool_result_name;
  std::optional<bool> requires_assistant_after_tool_result;
  std::optional<bool> requires_thinking_as_text;
  std::optional<bool> requires_reasoning_content_on_assistant_messages;
  std::optional<bool> zai_tool_stream;
  std::optional<bool> supports_long_cache_retention;
  std::optional<std::string> cache_control_format;
  std::optional<nlohmann::json> openrouter_routing;
  std::optional<nlohmann::json> vercel_gateway_routing;
};

struct ModelConfigOverrides {
  std::optional<bool> reasoning;
  OpenAICompatOverrides compat;
  std::map<std::string, std::optional<std::string>> thinking_level_map;
};

struct ProviderConfig {
  std::string id;
  std::string api = "openai-completions";
  std::string base_url;
  std::string api_key;
  std::string api_key_env;
  // Keep provider compat fields direct for existing callers and aggregate use.
  std::optional<std::string> max_tokens_field;
  std::optional<bool> supports_usage_in_streaming;
  std::optional<bool> supports_reasoning_effort;
  std::optional<std::string> thinking_format;
  std::optional<bool> send_session_affinity_headers;
  std::optional<bool> supports_cache_control_on_tools;
  std::optional<bool> supports_store;
  std::optional<bool> supports_developer_role;
  std::optional<bool> supports_strict_mode;
  std::optional<bool> requires_tool_result_name;
  std::optional<bool> requires_assistant_after_tool_result;
  std::optional<bool> requires_thinking_as_text;
  std::optional<bool> requires_reasoning_content_on_assistant_messages;
  std::optional<bool> zai_tool_stream;
  std::optional<bool> supports_long_cache_retention;
  std::optional<std::string> cache_control_format;
  std::optional<nlohmann::json> openrouter_routing;
  std::optional<nlohmann::json> vercel_gateway_routing;
  std::map<std::string, std::optional<std::string>> thinking_level_map;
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

// One external ACP agent from the `acpAgents` mapping; the `acp` tool launches it over stdio.
struct AcpAgentConfig {
  std::string name;
  std::string command;
  std::vector<std::string> args;
  std::string cwd;
};

struct Config {
  std::string model;  // "provider/model"
  // `subagentModel`: the "provider/model" a worker child Agent runs instead of the parent's model
  // when its task names no model. Empty keeps the parent's model.
  std::string subagent_model;
  // The checkpoint request shape; the reference default is shared_prefix.
  std::string compaction_request_shape = "shared_prefix";
  bool ptc_enabled = false;
  // `ptcScripts`: the directories a PTC program may import .js and .mjs modules from (upstream
  // PtcScriptRoots). Empty by default. A relative entry is relative to the config file's directory.
  std::vector<std::string> ptc_scripts;
  // Tool Search deferral of MCP tools (upstream mcpToolSearch); see agent-tools/tool_search.h.
  struct McpToolSearch {
    bool enabled = true;
    // A configured ratio of the context window replaces the fixed 27,500-token budget.
    std::optional<double> threshold_pct;
    int min_defer_count = 1;
    int top_k_default = 5;
    int top_k_max = 20;
  } mcp_tool_search;
  // `assignmentConcurrency`: how many assigned tasks may hold a slot (running) at once; the rest
  // wait queued. A positive integer; 20 when unset. Values below 1 are a config error.
  int assignment_concurrency = 20;
  protocol::PermissionMode permission = protocol::PermissionMode::kSmart;
  std::map<std::string, ProviderConfig> providers;
  std::vector<HookConfig> hooks;
  std::vector<McpServerConfig> mcp_servers;
  std::vector<AcpAgentConfig> acp_agents;
  std::string source_path;  // empty for defaults
};

Config DefaultConfig();

// True for "<provider>/<model>" with both parts non-empty (an optional "#variant" suffix is
// allowed on the model part).
bool IsSourceQualifiedModel(const std::string& text);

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
