#pragma once

// `permissionExtension`: installs the permission engine through the
// `before_tool_call` short-circuit. Mirrors
// packages/agent-extension/src/permission.ts.

#include <functional>
#include <optional>
#include <string>

#include "agent-extension/api.h"
#include "agent-modules/permission/types.h"

namespace mcode::agent_extension {

struct PermissionToolCallSummary {
  std::string tool_name;
  nlohmann::json input;
};

using PermissionDecider =
    std::function<agent_modules::permission::Decision(const PermissionToolCallSummary&)>;

struct PermissionExtensionOptions {
  PermissionDecider decide;
  std::string id = "permission";
  std::string description =
      "Enforce tool-call permission decisions (allow / deny / ask) before each tool runs.";
  // Formats the block reason. Defaults to `Decision::reason`.
  std::function<std::string(const agent_modules::permission::Decision&,
                            const PermissionToolCallSummary&)>
      format_reason;
  // Resolves an ASK. Returning a decision re-maps it (allow lets the call run);
  // returning nullopt keeps the fail-closed block.
  std::function<std::optional<agent_modules::permission::Decision>(
      const agent_modules::permission::Decision&, const PermissionToolCallSummary&)>
      on_ask;
  std::function<void(const std::string&, const PermissionToolCallSummary&)> on_ask_error;
};

AgentExtension PermissionExtension(PermissionExtensionOptions options);

}  // namespace mcode::agent_extension
