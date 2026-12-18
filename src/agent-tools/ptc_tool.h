#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "agent-core/tools.h"

namespace mcode::agent_tools {

// Saves a whole return value as a Session artifact and returns its reference, or nullopt when
// the write failed (upstream PtcReturnArtifactWriter; the host supplies the storage).
using ReturnArtifactWriter = std::function<std::optional<std::string>(const std::string& text)>;

std::unique_ptr<agent_core::Tool> MakeRunCodeTool(
    std::filesystem::path workspace, std::vector<std::string> child_tool_names,
    const std::atomic<bool>* cancel = nullptr,
    const std::optional<std::int64_t>* turn_deadline_ms = nullptr,
    ReturnArtifactWriter write_artifact = nullptr);

// Upstream PTC_DIRECT_ONLY_TOOL_NAMES: these stay top-level under PTC and run_code cannot call them.
bool IsPtcDirectOnlyToolName(const std::string& name);

// Hides from the model every tool a run_code child can reach. Direct tools (skill, task, ...)
// and run_code itself stay listed.
void HideChildToolsForPtc(agent_core::ToolRegistry& tools);

}  // namespace mcode::agent_tools
