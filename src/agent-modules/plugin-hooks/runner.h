#pragma once

// Runs one command hook with a timeout. Mirrors packages/agent-modules/
// plugin-hooks/src/{command-executor,command-invocation,runner}.ts.

#include <filesystem>
#include <string>

#include "agent-modules/plugin-hooks/contracts.h"
#include "config/config.h"

namespace mcode::agent_modules::plugin_hooks {

// Executes `hook.command` with `/bin/sh -c` in `cwd`, writes `payload` to
// stdin, and parses the JSON answer. Failures of the process itself are
// reported through `outcome.exit_code`; they never throw.
void RunCommand(const config::HookConfig& hook, const nlohmann::json& payload,
                const std::filesystem::path& cwd, Outcome& outcome);

// Matches a hook's tool matcher (empty or "*" matches all, glob otherwise).
bool MatcherMatches(const std::string& matcher, const std::string& tool_name);

}  // namespace mcode::agent_modules::plugin_hooks
