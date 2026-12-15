#pragma once

// Hook coordinator: resolves the hooks registered for an event and merges
// their answers. Mirrors packages/agent-modules/plugin-hooks/src/coordinator.ts.

#include <filesystem>
#include <string>
#include <vector>

#include "agent-modules/plugin-hooks/contracts.h"
#include "config/config.h"

namespace mcode::agent_modules::plugin_hooks {

class Coordinator {
 public:
  explicit Coordinator(std::vector<config::HookConfig> hooks);

  bool empty() const { return hooks_.empty(); }

  Outcome Run(protocol::HookEvent event, const std::string& tool_name,
              const nlohmann::json& payload, const std::filesystem::path& cwd) const;

  const std::vector<config::HookConfig>& hooks() const { return hooks_; }

 private:
  std::vector<config::HookConfig> hooks_;
};

}  // namespace mcode::agent_modules::plugin_hooks
