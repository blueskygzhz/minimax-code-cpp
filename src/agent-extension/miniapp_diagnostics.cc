#include "agent-extension/miniapp_diagnostics.h"

#include <algorithm>

namespace mcode::agent_extension {

namespace {

struct CatalogEntry {
  const char* reason;
  const char* lifecycle_code;
  const char* stage;
  const char* recovery;
  const char* message;
  const char* hint;
};

// MINIAPP_FAILURE_CATALOG of miniapp-diagnostics.ts, in the same order.
const CatalogEntry kCatalog[] = {
    {"OFFICIAL_PLUGIN_READ_ONLY", "PLUGIN_ALREADY_EXISTS", "workspace", "user_action",
     "Official Plugins do not support local editing or republishing.",
     "Leave the official installation and cache unchanged. With the user's agreement, use a new pluginId and the local Creator workflow to save a local copy."},
    {"MINIAPP_WORKSPACE_CANDIDATE_MISSING", "PREPARATION_FAILED", "workspace", "user_action",
     "The Mini App package was not found in the current workspace.",
     "For a finished package directory, publish with its sourcePath. Use init only when creating or binding a workspace package."},
    {"MINIAPP_SOURCE_UNAVAILABLE", "PREPARATION_FAILED", "workspace", "user_action",
     "The supplied Mini App source is missing or cannot be read.",
     "Check sourcePath and access to the supplied local directory. The workspace package was not used as a fallback."},
    {"MINIAPP_SOURCE_INVALID", "PREPARATION_FAILED", "workspace", "user_action",
     "The supplied source is not a valid, complete Mini App package.",
     "Provide the complete package directory with its declared runtime files. Report package problems before changing the supplied files."},
    {"MINIAPP_SOURCE_IDENTITY_MISMATCH", "PREPARATION_FAILED", "workspace", "user_action",
     "The supplied Mini App package does not match pluginId.",
     "Use the name declared in the supplied package manifest as pluginId, or select the intended package. Do not rename its manifest to make it match."},
    {"MINIAPP_SOURCE_OVERLAP", "PREPARATION_FAILED", "workspace", "user_action",
     "The supplied source overlaps the Mini App installation directory.",
     "Select a separate directory outside the installed package so publication can preserve the source. To restart the installed version, use restart."},
    {"WORKSPACE_PLUGIN_INVALID", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "The workspace Plugin package is invalid.",
     "Check .minimax-plugin/plugin.json and the required package files, then publish again."},
    {"MINIAPP_REFERENCE_INVALID", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "package.json does not reference the Mini App manifest correctly.",
     "For a new package, use mcode.schemaVersion 2 with mcode.miniApp set to ./miniapp/miniapp.json. Preserve an existing V1 mcode.liveboard declaration or transitional V2 mcode.miniApp declaration when it points to ./liveboard/liveboard.json."},
    {"MINIAPP_MANIFEST_INVALID", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "The Mini App manifest is missing, invalid, or uses an unsupported schema.",
     "Fix the referenced miniapp/miniapp.json or legacy liveboard/liveboard.json and keep its schemaVersion and fields valid."},
    {"MINIAPP_ARTIFACTS_INVALID", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "The Mini App artifact roots are invalid.",
     "Declare existing client and Node artifact roots under the package's declared payload."},
    {"MINIAPP_RUNTIME_INVALID", "PREPARATION_FAILED", "runtime", "edit_workspace",
     "The Mini App runtime declaration is invalid.",
     "Use a process runtime with a JavaScript entry and a supported lifecycle."},
    {"MINIAPP_RUNTIME_ENTRY_INVALID", "PREPARATION_FAILED", "runtime", "edit_workspace",
     "The Mini App runtime entry is not covered by its Node artifacts.",
     "Move the entry under a declared artifacts.node root or update artifacts.node."},
    {"MINIAPP_SURFACE_INVALID", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "The Mini App surface declaration is invalid.",
     "Use a canonical Host-relative path such as /dashboard and, if present, a window block with only the documented whitelisted keys."},
    {"MINIAPP_MCP_ENDPOINTS_INVALID", "PREPARATION_FAILED", "mcp", "edit_workspace",
     "The Mini App MCP endpoint declarations are invalid.",
     "Use unique Host-relative paths and reference MCP servers declared by the Plugin."},
    {"MINIAPP_CONNECTOR_ACCESS_INVALID", "PREPARATION_FAILED", "connector", "edit_workspace",
     "The Mini App Connector access declaration is invalid.",
     "Use unique lowercase provider identifiers in permissions.connector (the older hostConnectorAccess.providers reads the same)."},
    {"MINIAPP_AGENT_ACCESS_INVALID", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "The Mini App Agent access declaration is invalid.",
     "Declare the older field as [\"session.run\", \"session.read\"] only. The current spelling is permissions: { \"agent\": [\"run\"], \"session\": [\"read\"] } — run drives the Mini App's own Agent turns, read lists and reads the user's conversations. Do not mix the two fields."},
    {"MINIAPP_PERMISSIONS_INVALID", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "The Mini App permissions declaration is invalid.",
     "Declare permissions as one object: { \"agent\": [\"run\"], \"session\": [\"read\"], \"tool\": [\"call\"], \"device\": [\"microphone\"], \"host\": [\"navigation.read\"], \"connector\": [\"notion\"] }. Every key is optional and takes a plain array. Each group names the namespace it opens. Do not combine permissions with the older agentAccess / toolAccess / deviceAccess / hostAccess / hostConnectorAccess fields."},
    {"MINIAPP_AGENT_CONCURRENCY_INVALID", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "The Mini App Agent concurrency declaration is invalid.",
     "Declare agentConcurrency as an integer from 1 to 32, or omit it for the default of 4."},
    {"MINIAPP_HOST_ACCESS_INVALID", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "The Mini App Host access declaration is invalid.",
     "Declare hostAccess as a string array containing only navigation.read."},
    {"MINIAPP_DEVICE_ACCESS_INVALID", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "The Mini App device access declaration is invalid.",
     "Declare deviceAccess as a string array that contains only microphone, camera or notifications."},
    {"MINIAPP_FILE_HANDLERS_INVALID", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "The Mini App file handlers declaration is invalid.",
     "Declare fileHandlers as a non-empty array of { id, path, extensions }: id matches [a-z0-9-]{1,32} and is unique, path follows the surface.path rules, and each extension looks like \".stl\" and appears in only one handler."},
    {"MINIAPP_MANIFEST_FIELD_UNSUPPORTED", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "The Mini App manifest uses a field this MCode version does not support.",
     "Update MCode to a version that supports the field, or remove it from miniapp.json. Compare the top-level keys of miniapp.json with the documented fields to find it."},
    {"MINIAPP_ENGINES_INVALID", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "The Mini App engines declaration is invalid.",
     "Declare engines as { \"mcode\": \">=MAJOR.MINOR.PATCH\" }; only a >= lower bound with three numeric segments is accepted."},
    {"MINIAPP_TOOL_ACCESS_INVALID", "PREPARATION_FAILED", "workspace", "edit_workspace",
     "The Mini App tool access declaration is invalid.",
     "Declare toolAccess as [\"call\"]; it is the only accepted value."},
    {"MINIAPP_HOST_TOO_OLD", "PREPARATION_FAILED", "workspace", "user_action",
     "This MCode version is older than the Mini App requires.",
     "Ask the user to update MCode to a version that satisfies engines.mcode, or lower the requirement if the package does not need newer Host features."},
    {"WORKSPACE_CHANGED", "PREPARATION_FAILED", "workspace", "retry",
     "The Mini App workspace changed while it was being prepared.",
     "Finish writing the package and publish it again without changing files concurrently."},
    {"WORKSPACE_INSTALL_FAILED", "PREPARATION_FAILED", "host", "user_action",
     "The Host could not stage the workspace Mini App package.",
     "Check local Plugin collisions and filesystem access, then retry the publish."},
    {"RUNTIME_START_FAILED", "PREPARATION_FAILED", "runtime", "edit_workspace",
     "The Mini App Node entry failed during startup.",
     "Check that the entry loads, exports start(context), and does not throw during startup."},
    {"RUNTIME_START_EXPORT_MISSING", "PREPARATION_FAILED", "runtime", "edit_workspace",
     "The Mini App Node entry does not export start(context).",
     "Export a named start function from the configured runtime entry."},
    {"RUNTIME_LIFECYCLE_INVALID", "PREPARATION_FAILED", "runtime", "edit_workspace",
     "The Mini App start function returned an invalid lifecycle object.",
     "Return void or an object with dispose(), and make dispose safe to await once."},
    {"RUNTIME_NOT_READY", "PREPARATION_FAILED", "runtime", "edit_workspace",
     "The Mini App runtime did not become ready before the deadline.",
     "Bind the server to context.listen and complete startup without blocking."},
    {"MCP_INVENTORY_INVALID", "PREPARATION_FAILED", "mcp", "edit_workspace",
     "A Mini App MCP endpoint returned an invalid tool inventory.",
     "Return a valid MCP tools inventory with bounded JSON schemas from every endpoint."},
    {"MCP_INVENTORY_MISMATCH", "PREPARATION_FAILED", "mcp", "edit_workspace",
     "The Mini App MCP inventory does not match the published package.",
     "Keep the declared endpoints and their generated inventory stable during publish."},
    {"MCP_PUBLICATION_INVALID", "PREPARATION_FAILED", "mcp", "edit_workspace",
     "The Mini App MCP runtime could not be published safely.",
     "Check that every declared MCP endpoint is ready and matches its runtime inventory."},
    {"MCP_ENDPOINT_UNREACHABLE", "PREPARATION_FAILED", "mcp", "edit_workspace",
     "A Mini App MCP endpoint could not be reached during startup.",
     "Start every declared MCP endpoint from the Mini App runtime and keep it reachable until publication completes."},
    {"MCP_PROTOCOL_INVALID", "PREPARATION_FAILED", "mcp", "edit_workspace",
     "A Mini App MCP endpoint returned an invalid protocol response.",
     "Serve valid MCP responses from every declared endpoint and keep application output off the MCP transport."},
    {"HOST_CONNECTOR_UNAVAILABLE", "PREPARATION_FAILED", "connector", "user_action",
     "The Host Connector bridge required by this Mini App is unavailable.",
     "Ensure the Desktop Connector bridge is available or remove unused Connector access."},
    {"HOST_CONNECTOR_PROTOCOL_INVALID", "PREPARATION_FAILED", "connector", "edit_workspace",
     "The Mini App violated the Host Connector transport contract.",
     "Use context.connector for Connector operations and keep its Host transport messages valid."},
    {"HOST_CAPACITY_UNAVAILABLE", "PREPARATION_FAILED", "host", "retry",
     "The Host has no capacity available for this Mini App runtime.",
     "Stop an unused Mini App or wait for an in-progress runtime operation, then retry."},
};

}  // namespace

std::optional<MiniAppFailureProjection> ProjectMiniAppFailure(
    const std::string& lifecycle_code, const std::optional<std::string>& reason_code) {
  if (!reason_code) return std::nullopt;
  const auto entry = std::find_if(std::begin(kCatalog), std::end(kCatalog),
                                  [&reason_code](const CatalogEntry& candidate) {
                                    return *reason_code == candidate.reason;
                                  });
  if (entry == std::end(kCatalog) || lifecycle_code != entry->lifecycle_code) {
    return std::nullopt;
  }
  MiniAppFailureProjection projection;
  projection.message = entry->message;
  projection.retryable = std::string(entry->recovery) == "retry";
  projection.diagnostic.stage = entry->stage;
  projection.diagnostic.reason_code = entry->reason;
  projection.diagnostic.recovery = entry->recovery;
  projection.diagnostic.hint = entry->hint;
  return projection;
}

MiniAppDiagnosticsLog::MiniAppDiagnosticsLog(std::size_t capacity)
    : capacity_(std::max<std::size_t>(1, capacity)) {}

void MiniAppDiagnosticsLog::AppendHost(const std::string& code, const std::string& message,
                                       std::int64_t at_ms) {
  entries_.push_back(Entry{++sequence_, at_ms, code, message});
  while (entries_.size() > capacity_) {
    entries_.pop_front();
    truncated_ = true;
  }
}

void MiniAppDiagnosticsLog::OmitPluginEvent() { ++omitted_; }

nlohmann::json MiniAppDiagnosticsLog::View() const {
  nlohmann::json entries = nlohmann::json::array();
  for (const Entry& entry : entries_) {
    entries.push_back({{"sequence", entry.sequence},
                       {"atMs", entry.at_ms},
                       {"code", entry.code},
                       {"message", entry.message}});
  }
  return {{"scope", "host"},
          {"retention", "runtime-memory"},
          {"logs", {{"entries", entries}, {"truncated", truncated_}, {"omittedCount", omitted_}}}};
}

}  // namespace mcode::agent_extension
