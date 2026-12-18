#include "config/config.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>

#include "config/model_catalog.h"
#include "config/yaml_subset.h"
#include "shared/strings.h"

namespace mcode::config {
namespace fs = std::filesystem;
namespace {

using json = nlohmann::json;

std::string Env(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr ? value : "";
}

bool IsThinkingFormat(const std::string& value) {
  static const std::vector<std::string> formats = {
      "openai", "openrouter", "together", "deepseek", "zai", "qwen",
      "qwen-chat-template", "string-thinking", "ant-ling"};
  return std::find(formats.begin(), formats.end(), value) != formats.end();
}

template <typename Compat>
void ApplyCompat(const json& value, Compat& compat) {
  if (!value.is_object()) return;
  if (value.contains("maxTokensField") && value["maxTokensField"].is_string()) {
    const std::string field = value["maxTokensField"].get<std::string>();
    if (field == "max_tokens" || field == "max_completion_tokens") {
      compat.max_tokens_field = field;
    }
  }
  if (value.contains("supportsUsageInStreaming") &&
      value["supportsUsageInStreaming"].is_boolean()) {
    compat.supports_usage_in_streaming = value["supportsUsageInStreaming"].get<bool>();
  }
  if (value.contains("supportsReasoningEffort") &&
      value["supportsReasoningEffort"].is_boolean()) {
    compat.supports_reasoning_effort = value["supportsReasoningEffort"].get<bool>();
  }
  if (value.contains("thinkingFormat") && value["thinkingFormat"].is_string()) {
    const std::string format = value["thinkingFormat"].get<std::string>();
    if (IsThinkingFormat(format)) compat.thinking_format = format;
  }
  if (value.contains("sendSessionAffinityHeaders") &&
      value["sendSessionAffinityHeaders"].is_boolean()) {
    compat.send_session_affinity_headers =
        value["sendSessionAffinityHeaders"].get<bool>();
  }
  if (value.contains("supportsCacheControlOnTools") &&
      value["supportsCacheControlOnTools"].is_boolean()) {
    compat.supports_cache_control_on_tools =
        value["supportsCacheControlOnTools"].get<bool>();
  }
  const auto apply_bool = [&](const char* key, std::optional<bool>& field) {
    if (value.contains(key) && value[key].is_boolean()) field = value[key].get<bool>();
  };
  apply_bool("supportsStore", compat.supports_store);
  apply_bool("supportsDeveloperRole", compat.supports_developer_role);
  apply_bool("supportsStrictMode", compat.supports_strict_mode);
  apply_bool("requiresToolResultName", compat.requires_tool_result_name);
  apply_bool("requiresAssistantAfterToolResult", compat.requires_assistant_after_tool_result);
  apply_bool("requiresThinkingAsText", compat.requires_thinking_as_text);
  apply_bool("requiresReasoningContentOnAssistantMessages",
             compat.requires_reasoning_content_on_assistant_messages);
  apply_bool("zaiToolStream", compat.zai_tool_stream);
  apply_bool("supportsLongCacheRetention", compat.supports_long_cache_retention);
  if (value.contains("cacheControlFormat") && value["cacheControlFormat"].is_string()) {
    const std::string format = value["cacheControlFormat"].get<std::string>();
    if (format == "anthropic") compat.cache_control_format = format;
  }
  if (value.contains("openRouterRouting") && value["openRouterRouting"].is_object()) {
    compat.openrouter_routing = value["openRouterRouting"];
  }
  if (value.contains("vercelGatewayRouting") && value["vercelGatewayRouting"].is_object()) {
    compat.vercel_gateway_routing = value["vercelGatewayRouting"];
  }
}

void ApplyThinkingLevelMap(const json& value,
                           std::map<std::string, std::optional<std::string>>& map) {
  if (!value.is_object()) return;
  for (auto it = value.begin(); it != value.end(); ++it) {
    if (it.value().is_string()) {
      map[it.key()] = it.value().get<std::string>();
    } else if (it.value().is_null()) {
      map[it.key()] = std::nullopt;
    }
  }
}

void ApplyModelConfig(const json& value, ModelConfigOverrides& model) {
  if (!value.is_object()) return;
  if (value.contains("reasoning") && value["reasoning"].is_boolean()) {
    model.reasoning = value["reasoning"].get<bool>();
  }
  if (value.contains("compat")) ApplyCompat(value["compat"], model.compat);
  if (value.contains("thinkingLevelMap")) {
    ApplyThinkingLevelMap(value["thinkingLevelMap"], model.thinking_level_map);
  }
}

bool ReadFile(const fs::path& path, std::string& out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::ostringstream buffer;
  buffer << in.rdbuf();
  out = buffer.str();
  return true;
}

void ApplyProvider(const std::string& id, const json& value, Config& config) {
  auto found = config.providers.find(id);
  if (found == config.providers.end()) {
    ProviderConfig provider;
    provider.id = id;
    if (const ProviderSpec* spec = FindProvider(id)) {
      provider.api = spec->api;
      provider.base_url = spec->base_url;
      provider.api_key_env = spec->api_key_env;
    }
    found = config.providers.emplace(id, provider).first;
  }
  ProviderConfig& provider = found->second;
  if (!value.is_object()) return;
  provider.api = value.value("api", provider.api);
  provider.base_url = value.value("baseUrl", value.value("base_url", provider.base_url));
  provider.api_key = value.value("apiKey", value.value("api_key", provider.api_key));
  provider.api_key_env =
      value.value("apiKeyEnv", value.value("api_key_env", provider.api_key_env));
  if (value.contains("compat")) ApplyCompat(value["compat"], provider);
  if (value.contains("thinkingLevelMap")) {
    ApplyThinkingLevelMap(value["thinkingLevelMap"], provider.thinking_level_map);
  }
  if (value.contains("models") && value["models"].is_object()) {
    for (auto it = value["models"].begin(); it != value["models"].end(); ++it) {
      ApplyModelConfig(it.value(), provider.models[it.key()]);
    }
  }
}

void ApplyHooks(const json& value, Config& config) {
  if (!value.is_array()) return;
  for (const json& item : value) {
    if (!item.is_object()) continue;
    HookConfig hook;
    hook.event = item.value("event", std::string());
    hook.matcher = item.value("match", item.value("matcher", std::string()));
    hook.command = item.value("command", std::string());
    hook.timeout_seconds = item.value("timeout", 5);
    if (hook.event.empty() || hook.command.empty()) continue;
    config.hooks.push_back(std::move(hook));
  }
}

void ApplyMcpServers(const json& value, Config& config) {
  if (!value.is_object()) return;
  for (auto it = value.begin(); it != value.end(); ++it) {
    if (!it.value().is_object()) continue;
    McpServerConfig server;
    server.name = it.key();
    server.command = it.value().value("command", std::string());
    server.cwd = it.value().value("cwd", std::string());
    server.timeout_seconds = it.value().value("timeout", 30);
    if (it.value().contains("args") && it.value()["args"].is_array()) {
      for (const json& arg : it.value()["args"]) {
        if (arg.is_string()) server.args.push_back(arg.get<std::string>());
      }
    }
    if (it.value().contains("env") && it.value()["env"].is_object()) {
      for (auto env = it.value()["env"].begin(); env != it.value()["env"].end(); ++env) {
        if (env.value().is_string()) {
          server.env[env.key()] = env.value().get<std::string>();
        }
      }
    }
    if (server.command.empty()) continue;
    config.mcp_servers.push_back(std::move(server));
  }
}

void ApplyAcpAgents(const json& value, Config& config) {
  if (!value.is_object()) return;
  for (auto it = value.begin(); it != value.end(); ++it) {
    if (!it.value().is_object()) continue;
    AcpAgentConfig agent;
    agent.name = it.key();
    agent.command = it.value().value("command", std::string());
    agent.cwd = it.value().value("cwd", std::string());
    if (it.value().contains("args") && it.value()["args"].is_array()) {
      for (const json& arg : it.value()["args"]) {
        if (arg.is_string()) agent.args.push_back(arg.get<std::string>());
      }
    }
    if (agent.command.empty()) continue;
    config.acp_agents.push_back(std::move(agent));
  }
}

bool ApplyDocument(const json& document, const fs::path& source, Config& config,
                   std::string& error) {
  if (!document.is_object()) {
    error = source.string() + ": config must be a mapping";
    return false;
  }
  config.source_path = source.string();
  if (document.contains("model") && document["model"].is_string()) {
    config.model = document["model"].get<std::string>();
  }
  if (document.contains("subagentModel") && document["subagentModel"].is_string()) {
    const std::string subagent_model = shared::Trim(document["subagentModel"].get<std::string>());
    if (!subagent_model.empty() && !IsSourceQualifiedModel(subagent_model)) {
      error = source.string() + ": subagentModel must be \"<provider>/<model>\"";
      return false;
    }
    config.subagent_model = subagent_model;
  }
  if (document.contains("compaction") && document["compaction"].is_object()) {
    const json& compaction = document["compaction"];
    if (compaction.contains("requestShape") && compaction["requestShape"].is_string()) {
      const std::string shape = compaction["requestShape"].get<std::string>();
      config.compaction_request_shape =
          shape == "isolated" ? "isolated" : "shared_prefix";
    }
  }
  if (document.contains("beta") && document["beta"].is_object() &&
      document["beta"].contains("ptc") && document["beta"]["ptc"].is_boolean()) {
    config.ptc_enabled = document["beta"]["ptc"].get<bool>();
  }
  if (document.contains("ptcScripts")) {
    const json& scripts = document["ptcScripts"];
    if (!scripts.is_array()) {
      error = source.string() + ": ptcScripts must be a list of directory paths";
      return false;
    }
    config.ptc_scripts.clear();
    for (const json& entry : scripts) {
      if (!entry.is_string() || shared::Trim(entry.get<std::string>()).empty()) {
        error = source.string() + ": ptcScripts entries must be non-empty directory paths";
        return false;
      }
      fs::path directory = shared::Trim(entry.get<std::string>());
      if (directory.is_relative()) directory = source.parent_path() / directory;
      config.ptc_scripts.push_back(directory.lexically_normal().string());
    }
  }
  if (document.contains("assignmentConcurrency")) {
    const json& concurrency = document["assignmentConcurrency"];
    if (!concurrency.is_number_integer() || concurrency.get<long long>() < 1 ||
        concurrency.get<long long>() > std::numeric_limits<int>::max()) {
      error = source.string() + ": assignmentConcurrency must be a positive integer";
      return false;
    }
    config.assignment_concurrency = concurrency.get<int>();
  }
  if (document.contains("permission")) {
    const json& permission = document["permission"];
    std::string mode;
    if (permission.is_string()) {
      mode = permission.get<std::string>();
    } else if (permission.is_object()) {
      mode = permission.value("mode", std::string());
    }
    if (!mode.empty() && !protocol::ParsePermissionMode(mode, config.permission)) {
      error = source.string() + ": unknown permission mode \"" + mode + "\"";
      return false;
    }
  }
  if (document.contains("providers") && document["providers"].is_object()) {
    for (auto it = document["providers"].begin(); it != document["providers"].end(); ++it) {
      ApplyProvider(it.key(), it.value(), config);
    }
  }
  if (document.contains("hooks")) ApplyHooks(document["hooks"], config);
  if (document.contains("mcpServers")) ApplyMcpServers(document["mcpServers"], config);
  if (document.contains("acpAgents")) ApplyAcpAgents(document["acpAgents"], config);
  if (document.contains("mcpToolSearch") && document["mcpToolSearch"].is_object()) {
    const json& search = document["mcpToolSearch"];
    Config::McpToolSearch& out = config.mcp_tool_search;
    out.enabled = search.value("enabled", out.enabled);
    if (search.contains("thresholdPct") && search["thresholdPct"].is_number()) {
      out.threshold_pct = search["thresholdPct"].get<double>();
    }
    out.min_defer_count = search.value("minDeferCount", out.min_defer_count);
    out.top_k_default = search.value("topKDefault", out.top_k_default);
    out.top_k_max = search.value("topKMax", out.top_k_max);
  }
  return true;
}

}  // namespace

bool IsSourceQualifiedModel(const std::string& text) {
  const std::size_t slash = text.find('/');
  if (slash == std::string::npos || slash == 0 || slash + 1 >= text.size()) return false;
  return true;
}

Config DefaultConfig() {
  Config config;
  config.model = "minimax/MiniMax-M3.1-Flash";
  for (const ProviderSpec& spec : DefaultProviders()) {
    ProviderConfig provider;
    provider.id = spec.id;
    provider.api = spec.api;
    provider.base_url = spec.base_url;
    provider.api_key_env = spec.api_key_env;
    config.providers.emplace(provider.id, provider);
  }
  return config;
}

bool LoadConfigFile(const fs::path& path, Config& out, std::string& error) {
  std::string text;
  if (!ReadFile(path, text)) {
    error = "cannot read config file: " + path.string();
    return false;
  }
  Config config = DefaultConfig();
  json document;
  const std::string trimmed = shared::TrimLeft(text);
  if (!trimmed.empty() && trimmed[0] == '{') {
    document = json::parse(text, nullptr, false);
    if (document.is_discarded()) {
      error = path.string() + ": invalid JSON";
      return false;
    }
  } else if (!ParseYamlSubset(text, document, error)) {
    error = path.string() + ": " + error;
    return false;
  }
  if (!ApplyDocument(document, path, config, error)) return false;
  out = std::move(config);
  return true;
}

bool LoadConfig(const fs::path& data_dir, const std::optional<fs::path>& explicit_path,
                Config& out, std::string& error) {
  if (explicit_path) {
    return LoadConfigFile(*explicit_path, out, error);
  }
  out = DefaultConfig();
  for (const char* name : {"config.yaml", "config.yml", "config.json"}) {
    fs::path candidate = data_dir / name;
    std::error_code ec;
    if (fs::exists(candidate, ec)) return LoadConfigFile(candidate, out, error);
  }
  return true;
}

std::string ResolveApiKey(const Config& config, const ProviderConfig& provider) {
  if (!provider.api_key.empty()) return provider.api_key;
  if (!provider.api_key_env.empty()) {
    if (std::string value = Env(provider.api_key_env.c_str()); !value.empty()) return value;
  }
  if (std::string value = Env("MINIMAX_API_KEY"); !value.empty()) return value;
  (void)config;
  return "";
}

}  // namespace mcode::config
