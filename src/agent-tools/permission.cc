#include "agent-tools/permission.h"

#include <cstdlib>
#include <utility>

#include "agent-modules/permission/rule_store.h"

namespace mcode::agent_tools {
namespace fs = std::filesystem;
namespace perm = mcode::agent_modules::permission;
using perm::Context;

namespace {

perm::Context BuildContext(protocol::PermissionMode mode, const fs::path& workspace,
                           const fs::path& data_dir, const std::string& session_id) {
  perm::Context context;
  context.mode = perm::ModeFromPolicy(protocol::PermissionModeName(mode));
  context.working_directory = workspace;
  context.data_dir = data_dir;
  context.session_id = session_id;
  const char* home = std::getenv("HOME");
  if (home != nullptr) context.home_dir = home;
  return context;
}

}  // namespace

PermissionGate::PermissionGate(protocol::PermissionMode mode, fs::path workspace)
    : mode_(mode),
      workspace_(std::move(workspace)),
      engine_({}, BuildContext(mode_, workspace_, {}, {})) {}

PermissionGate::PermissionGate(protocol::PermissionMode mode, fs::path workspace,
                               fs::path data_dir, const std::string& session_id)
    : mode_(mode),
      workspace_(std::move(workspace)),
      engine_({}, BuildContext(mode_, workspace_, data_dir, session_id)) {
  if (data_dir.empty()) return;
  perm::RuleStore store(data_dir);
  std::vector<perm::Rule> rules = store.Load(context().agent_name, session_id, warnings_);
  engine_ = perm::Engine(std::move(rules), context());
}

bool PermissionGate::IsSensitivePath(const std::string& path) {
  return perm::IsSensitivePath(path);
}

perm::Decision PermissionGate::Check(const agent_core::ToolDefinition& definition,
                                     const nlohmann::json& arguments) const {
  return engine_.Check(definition.name, arguments);
}

bool PermissionGate::Authorize(const agent_core::ToolDefinition& definition,
                               const nlohmann::json& arguments,
                               std::string& deny_reason) const {
  const perm::Decision decision = engine_.Check(definition.name, arguments);
  switch (decision.behavior) {
    case perm::Behavior::kAllow:
      return true;
    case perm::Behavior::kDeny:
      deny_reason = "Permission denied: " + decision.reason;
      return false;
    case perm::Behavior::kAsk:
      deny_reason = perm::AskRefusal(decision);
      return false;
  }
  deny_reason = perm::AskRefusal(decision);
  return false;
}

}  // namespace mcode::agent_tools
