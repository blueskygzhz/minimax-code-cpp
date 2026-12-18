#pragma once

#include <atomic>

// Factory functions for the six core tools (read / write / edit / bash /
// grep / glob), matching packages/agent-tools/src/core-tools. Each tool binds
// to the workspace root and resolves relative paths against it.

#include <filesystem>
#include <memory>

#include "agent-core/tools.h"
#include "agent-modules/background-task/manager.h"

namespace mcode::agent_tools {

namespace background_task = mcode::agent_modules::background_task;

std::unique_ptr<agent_core::Tool> MakeReadTool(std::filesystem::path workspace);
std::unique_ptr<agent_core::Tool> MakeWriteTool(std::filesystem::path workspace);
std::unique_ptr<agent_core::Tool> MakeEditTool(std::filesystem::path workspace);
std::unique_ptr<agent_core::Tool> MakeBashTool(
    std::filesystem::path workspace, background_task::Manager* background = nullptr,
    std::string session_id = "", const std::atomic<bool>* cancel = nullptr);
std::unique_ptr<agent_core::Tool> MakeGrepTool(std::filesystem::path workspace);
std::unique_ptr<agent_core::Tool> MakeGlobTool(std::filesystem::path workspace);

// Registers all six tools on `registry`.
// `cancel` is the Turn's cancellation flag: bash stops its command when it is set.
void AddBuiltinTools(agent_core::ToolRegistry& registry,
                     const std::filesystem::path& workspace,
                     background_task::Manager* background = nullptr,
                     const std::string& session_id = "",
                     const std::atomic<bool>* cancel = nullptr);

}  // namespace mcode::agent_tools
