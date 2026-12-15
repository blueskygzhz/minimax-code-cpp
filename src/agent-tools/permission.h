#pragma once

// Permission gate for core tools. Delegates to
// agent-modules/permission: rules come from the permission.json store and the
// filesystem/bash checkers enforce sensitive paths, workspace bounds and the
// destructive-command list. The three exec policies mirror packages/tui: smart
// (auto), full (bypassPermissions) and off (checks disabled). A headless Run
// cannot prompt, so an ASK decision fails closed.

#include <filesystem>
#include <string>

#include <nlohmann/json.hpp>

#include "agent-core/tools.h"
#include "agent-modules/permission/engine.h"
#include "agent-modules/permission/types.h"
#include "protocol/runtime.h"

namespace mcode::agent_tools {

namespace permission = mcode::agent_modules::permission;


class PermissionGate {
 public:
  PermissionGate(protocol::PermissionMode mode, std::filesystem::path workspace);

  // Loads global, agent and session rules from `<data_dir>` (permission.json).
  PermissionGate(protocol::PermissionMode mode, std::filesystem::path workspace,
                 std::filesystem::path data_dir, const std::string& session_id);

  bool Authorize(const agent_core::ToolDefinition& definition, const nlohmann::json& arguments,
                 std::string& deny_reason) const;

  // Raw decision: ACP turns an ASK into a `session/request_permission` call
  // instead of a refusal.
  permission::Decision Check(const agent_core::ToolDefinition& definition,
                             const nlohmann::json& arguments) const;

  // VCS metadata and secret-bearing paths (.env, *.pem, .ssh, ...).
  static bool IsSensitivePath(const std::string& path);

  protocol::PermissionMode mode() const { return mode_; }
  const std::filesystem::path& workspace() const { return workspace_; }
  const permission::Context& context() const { return engine_.context(); }
  const std::vector<std::string>& warnings() const { return warnings_; }

 private:
  protocol::PermissionMode mode_;
  std::filesystem::path workspace_;
  std::vector<std::string> warnings_;
  permission::Engine engine_;
};

}  // namespace mcode::agent_tools
