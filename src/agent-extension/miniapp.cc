#include "agent-extension/miniapp.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>

#include "agent-extension/miniapp_diagnostics.h"

namespace mcode::agent_extension {

namespace {

// `^[a-z][a-z0-9]*(?:[._-][a-z0-9]+)*$`, 1..80 characters.
bool IsValidPluginId(const std::string& value) {
  if (value.empty() || value.size() > 80) return false;
  if (value.front() < 'a' || value.front() > 'z') return false;
  bool expect_segment_start = false;
  for (std::size_t i = 1; i < value.size(); ++i) {
    const char c = value[i];
    if (c >= 'a' && c <= 'z') {
      expect_segment_start = false;
      continue;
    }
    if (c >= '0' && c <= '9') {
      if (expect_segment_start) return false;
      continue;
    }
    if (c == '.' || c == '_' || c == '-') {
      expect_segment_start = true;
      continue;
    }
    return false;
  }
  return !expect_segment_start;
}

// `^/(?!/)...`: a single leading slash, no whitespace, backslash, fragment or
// control characters.
bool IsValidOpenPath(const std::string& value) {
  if (value.empty() || value.size() > 4096) return false;
  if (value.front() != '/' || value.rfind("//", 0) == 0) return false;
  for (char c : value) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte <= 0x20 || byte == 0x7f || c == '\\' || c == '#') return false;
  }
  return true;
}

const char* const kDescription =
    "Initialize, list, open, inspect, publish, restart, or stop a Mini App. Init scaffolds or "
    "binds the package root in the current Session workspace for authoring without publishing "
    "it. Open accepts an optional origin-relative path with a query string to select a page in "
    "the current Session's Mini App tab. Inspect returns the installed Mini App's source "
    "(official or local) and runtime state. Inspect reads the current or latest run and bounded "
    "Host diagnostics without starting the runtime; diagnostics are kept in Host memory and "
    "exclude business logs and raw stdout/stderr. Before editing an installed Mini App, inspect "
    "its source; official Plugin implementations do not support local editing or republishing. "
    "Use miniapp-creator for authoring and recovery guidance. Publish starts or replaces the "
    "runtime. Init is not required for a complete package directory. Restart restarts an "
    "installed runtime. Stop releases an installed runtime without deleting its Mini App "
    "package; use the Mini App Plugin's own Skills, MCP servers, and Connectors for business "
    "operations.";

MiniAppFailure MakeFailure(std::string code, std::string message, bool retryable = false) {
  MiniAppFailure failure;
  failure.code = std::move(code);
  failure.message = std::move(message);
  failure.retryable = retryable;
  return failure;
}

// MINIAPP_PUBLIC_ERROR_MESSAGES of miniapp.ts: the message a client sees per code.
const std::map<std::string, std::string>& PublicErrorMessages() {
  static const std::map<std::string, std::string> messages = {
      {"NOT_FOUND", "Mini App was not found."},
      {"NOT_ENABLED", "Mini App is not enabled."},
      {"PLUGIN_ALREADY_EXISTS", "Mini App Plugin is already installed."},
      {"BUSY", "Mini App is busy."},
      {"SERVICE_RESTARTED", "Mini App service restarted."},
      {"PREPARATION_FAILED", "Mini App preparation failed."},
      {"RUNTIME_FAILED", "Mini App runtime failed."},
      {"OPEN_UNAVAILABLE", "Mini App open is unavailable."},
      {"INTERNAL_ERROR", "The Mini App host could not complete the action."},
      {"CANCELLED", "The Mini App action was cancelled."},
  };
  return messages;
}

const char* const kRecordedInternalErrorMessage =
    "The Mini App Host could not complete this action. A diagnostic ID was created automatically.";

// stableRetryability of miniapp.ts: some codes decide it, the rest keep the host's flag.
bool StableRetryability(const std::string& code, bool fallback) {
  if (code == kMiniAppBusy || code == "SERVICE_RESTARTED") return true;
  if (code == "PLUGIN_ALREADY_EXISTS" || code == "PREPARATION_FAILED") return false;
  return fallback;
}

// The error object of a failed action (normalizeError of miniapp.ts). Failures from the
// lifecycle keep their stable code; the message comes from the catalog or the public table.
nlohmann::json ErrorObject(const MiniAppFailure& failure) {
  // Argument errors keep their own message: they are the caller's to fix.
  if (failure.code == "INVALID_ARGUMENTS") {
    return {{"code", failure.code}, {"message", failure.message}, {"retryable", false}};
  }
  const auto& messages = PublicErrorMessages();
  if (const std::optional<MiniAppFailureProjection> projection =
          ProjectMiniAppFailure(failure.code, failure.diagnostic_reason)) {
    return {{"code", failure.code},
            {"message", projection->message},
            {"retryable", projection->retryable},
            {"diagnostic",
             {{"stage", projection->diagnostic.stage},
              {"reasonCode", projection->diagnostic.reason_code},
              {"recovery", projection->diagnostic.recovery},
              {"hint", projection->diagnostic.hint}}}};
  }
  const auto known = messages.find(failure.code);
  if (known == messages.end()) {
    return {{"code", kMiniAppInternalError},
            {"message", messages.at(kMiniAppInternalError)},
            {"retryable", false}};
  }
  if (failure.code == kMiniAppInternalError && failure.diagnostic_id) {
    nlohmann::json error{{"code", failure.code},
                         {"message", kRecordedInternalErrorMessage},
                         {"retryable", false},
                         {"diagnosticId", *failure.diagnostic_id}};
    if (failure.last_good_available) error["lastGoodAvailable"] = *failure.last_good_available;
    return error;
  }
  if (failure.code == kMiniAppInternalError) {
    return {{"code", failure.code},
            {"message", known->second},
            {"retryable", false}};
  }
  return {{"code", failure.code},
          {"message", known->second},
          {"retryable", StableRetryability(failure.code, failure.retryable)}};
}

class MiniAppTool : public agent_core::Tool {
 public:
  MiniAppTool(MiniAppLifecycle lifecycle, std::function<MiniAppFailure(const std::string&)> classify,
              TurnCtx turn)
      : lifecycle_(std::move(lifecycle)),
        classify_(std::move(classify)),
        turn_(std::move(turn)) {
    definition_ = MiniAppToolDefinition();
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const nlohmann::json& arguments) override {
    const std::string action = ReportedAction(arguments);
    std::string error;
    if (!ValidateMiniAppInput(arguments, error)) {
      return Failure(action, MakeFailure("INVALID_ARGUMENTS", error));
    }
    MiniAppActionContext base{turn_.session_id, turn_.turn_id};
    MiniAppTargetActionContext target{base, arguments.value("pluginId", std::string())};
    try {
      nlohmann::json payload;
      if (action == "list") {
        if (!lifecycle_.list) return Failure(action, NotEnabled());
        payload = lifecycle_.list(base);
      } else if (action == "open") {
        if (!lifecycle_.open) return Failure(action, NotEnabled());
        MiniAppOpenActionContext open{target, arguments.value("path", std::string())};
        payload = lifecycle_.open(open);
      } else if (action == "publish") {
        if (!lifecycle_.publish) return Failure(action, NotEnabled());
        MiniAppPublishActionContext publish{target,
                                            arguments.value("sourcePath", std::string())};
        payload = lifecycle_.publish(publish);
      } else if (action == "init") {
        if (!lifecycle_.init) return Failure(action, NotEnabled());
        payload = lifecycle_.init(target);
      } else if (action == "inspect") {
        if (!lifecycle_.inspect) return Failure(action, NotEnabled());
        payload = lifecycle_.inspect(target);
      } else if (action == "restart") {
        if (!lifecycle_.restart) return Failure(action, NotEnabled());
        payload = lifecycle_.restart(target);
      } else {
        if (!lifecycle_.stop) return Failure(action, NotEnabled());
        payload = lifecycle_.stop(target);
      }
      return Success(action, payload);
    } catch (const std::exception& failure) {
      MiniAppFailure classified = MakeFailure(kMiniAppInternalError, failure.what());
      if (classify_) classified = classify_(failure.what());
      return Failure(action, classified);
    }
  }

 private:
  // The action echoed in the envelope: the requested one when it is known.
  static std::string ReportedAction(const nlohmann::json& arguments) {
    if (!arguments.is_object() || !arguments.contains("action") ||
        !arguments["action"].is_string()) {
      return "unknown";
    }
    const std::string action = arguments["action"].get<std::string>();
    const bool known = std::any_of(std::begin(kMiniAppActions), std::end(kMiniAppActions),
                                   [&action](const char* candidate) { return action == candidate; });
    return known ? action : "unknown";
  }

  static MiniAppFailure NotEnabled() { return MakeFailure(kMiniAppNotEnabled, ""); }

  // { ok: true, action, result } as successResult of miniapp.ts.
  agent_core::ToolResult Success(const std::string& action, const nlohmann::json& payload) {
    agent_core::ToolResult result;
    result.tool_name = "miniapp";
    result.text = nlohmann::json{{"ok", true}, {"action", action}, {"result", payload}}.dump();
    return result;
  }

  // { ok: false, action, error } as errorResult of miniapp.ts.
  agent_core::ToolResult Failure(const std::string& action, const MiniAppFailure& failure) {
    agent_core::ToolResult result;
    result.tool_name = "miniapp";
    result.is_error = true;
    result.text = nlohmann::json{{"ok", false},
                                 {"action", action},
                                 {"error", ErrorObject(failure)}}
                      .dump();
    return result;
  }

  MiniAppLifecycle lifecycle_;
  std::function<MiniAppFailure(const std::string&)> classify_;
  TurnCtx turn_;
  agent_core::ToolDefinition definition_;
};

}  // namespace

agent_core::ToolDefinition MiniAppToolDefinition() {
  agent_core::ToolDefinition definition;
  definition.name = "miniapp";
  definition.description = kDescription;
  definition.execution_mode = agent_core::ToolExecutionMode::kSequential;
  definition.schema = nlohmann::json{
      {"type", "object"},
      {"properties",
       {{"action",
         {{"type", "string"},
          {"enum", nlohmann::json::array({"list", "init", "open", "inspect", "publish",
                                          "restart", "stop"})},
          {"description", "Mini App lifecycle action."}}},
        {"pluginId", {{"type", "string"}, {"maxLength", 80}}},
        {"path", {{"type", "string"}, {"maxLength", 4096}}},
        {"sourcePath", {{"type", "string"}, {"maxLength", 4096}}}}},
      {"required", nlohmann::json::array({"action"})},
      {"additionalProperties", false}};
  return definition;
}

bool ValidateMiniAppInput(const nlohmann::json& raw, std::string& error) {
  if (!raw.is_object()) {
    error = "arguments must be an object";
    return false;
  }
  if (!raw.contains("action") || !raw["action"].is_string()) {
    error = "action is required";
    return false;
  }
  const std::string action = raw["action"].get<std::string>();
  const bool known = std::any_of(std::begin(kMiniAppActions), std::end(kMiniAppActions),
                                 [&action](const char* candidate) { return action == candidate; });
  if (!known) {
    error = "unknown action: " + action;
    return false;
  }
  for (auto it = raw.begin(); it != raw.end(); ++it) {
    const std::string& key = it.key();
    if (key == "action") continue;
    if (key == "pluginId" || key == "path" || key == "sourcePath" || key == "_meta") continue;
    error = key + " is not supported by this action";
    return false;
  }
  if (action == "list") {
    if (raw.contains("pluginId") || raw.contains("path") || raw.contains("sourcePath")) {
      error = "list takes no pluginId, path or sourcePath";
      return false;
    }
    return true;
  }
  const std::string plugin_id = raw.value("pluginId", std::string());
  if (!IsValidPluginId(plugin_id)) {
    error = "pluginId is required and must match ^[a-z][a-z0-9]*(?:[._-][a-z0-9]+)*$";
    return false;
  }
  if (raw.contains("path")) {
    if (action != "open") {
      error = "path is only supported by open";
      return false;
    }
    if (!raw["path"].is_string() || !IsValidOpenPath(raw["path"].get<std::string>())) {
      error = "path must be an origin-relative path starting with a single /";
      return false;
    }
  }
  if (raw.contains("sourcePath") && action != "publish") {
    error = "sourcePath is only supported by publish";
    return false;
  }
  return true;
}

AgentExtension MiniAppExtension(MiniAppExtensionOptions options) {
  auto lifecycle = std::move(options.lifecycle);
  auto classify = std::move(options.classify_error);
  auto enabled = std::move(options.enabled);

  return AgentExtension{
      options.id,
      options.description,
      [lifecycle, classify, enabled](ExtensionApi& api) {
        if (enabled && !enabled()) return;
        api.RegisterTool([lifecycle, classify](const TurnCtx& turn)
                             -> std::unique_ptr<agent_core::Tool> {
          return std::make_unique<MiniAppTool>(lifecycle, classify, turn);
        });
      }};
}

}  // namespace mcode::agent_extension
