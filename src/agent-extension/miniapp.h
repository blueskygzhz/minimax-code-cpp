#pragma once

// `miniapp` control-plane tool: initialize, list, open, inspect, publish,
// restart or stop a Mini App. Mirrors packages/agent-extension/src/miniapp.ts.
//
// The runtime, package layout and diagnostics belong to the host: this adapter
// validates the action/input pairing, dispatches to the injected lifecycle and
// maps failures onto the reference error codes. Without a lifecycle every
// action answers NOT_ENABLED.

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent-extension/api.h"

namespace mcode::agent_extension {

inline constexpr const char* kMiniAppActions[] = {"list",  "init",  "open",    "inspect",
                                                  "publish", "restart", "stop"};

struct MiniAppActionContext {
  std::string session_id;
  std::string turn_id;
};

struct MiniAppTargetActionContext : MiniAppActionContext {
  std::string plugin_id;
};

struct MiniAppOpenActionContext : MiniAppTargetActionContext {
  std::string path;
};

struct MiniAppPublishActionContext : MiniAppTargetActionContext {
  std::string source_path;
};

// Every lifecycle action answers with a JSON object; the tool forwards it.
struct MiniAppLifecycle {
  std::function<nlohmann::json(const MiniAppActionContext&)> list;
  std::function<nlohmann::json(const MiniAppTargetActionContext&)> init;
  std::function<nlohmann::json(const MiniAppOpenActionContext&)> open;
  std::function<nlohmann::json(const MiniAppTargetActionContext&)> inspect;
  std::function<nlohmann::json(const MiniAppPublishActionContext&)> publish;
  std::function<nlohmann::json(const MiniAppTargetActionContext&)> restart;
  std::function<nlohmann::json(const MiniAppTargetActionContext&)> stop;
};

// Error codes of the reference (`MiniAppLifecycleErrorCode`).
inline constexpr const char* kMiniAppNotFound = "NOT_FOUND";
inline constexpr const char* kMiniAppNotEnabled = "NOT_ENABLED";
inline constexpr const char* kMiniAppBusy = "BUSY";
inline constexpr const char* kMiniAppInternalError = "INTERNAL_ERROR";

// A lifecycle failure as the host reports it. The envelope takes the public message
// for `code`, or the catalog entry when `diagnostic_reason` projects onto it.
struct MiniAppFailure {
  std::string code;
  std::string message;
  // Whether a retry may help, when the code does not decide it (stableRetryability).
  bool retryable = false;
  // A key of the diagnostics catalog (miniapp_diagnostics.h), for example PREPARATION_FAILED's reasons.
  std::optional<std::string> diagnostic_reason;
  // INTERNAL_ERROR records a diagnostic ID the caller can quote; lastGoodAvailable goes with it.
  std::optional<std::string> diagnostic_id;
  std::optional<bool> last_good_available;
};

struct MiniAppExtensionOptions {
  MiniAppLifecycle lifecycle;
  // Turns a lifecycle failure into the reference code; without it every failure is INTERNAL_ERROR.
  std::function<MiniAppFailure(const std::string&)> classify_error;
  // Whether the tool is offered at all; false hides it.
  std::function<bool()> enabled;
  std::string id = "miniapp";
  std::string description = "Mini App control plane.";
};

// The tool definition the model sees. Results are the reference envelopes:
// { ok, action, result } on success and { ok: false, action, error } on failure.
agent_core::ToolDefinition MiniAppToolDefinition();

// Validates one raw input. Returns false and fills `error` for an unknown
// action or an action/field mismatch.
bool ValidateMiniAppInput(const nlohmann::json& raw, std::string& error);

AgentExtension MiniAppExtension(MiniAppExtensionOptions options);

}  // namespace mcode::agent_extension
