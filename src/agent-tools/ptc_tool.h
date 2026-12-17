#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "agent-core/tools.h"

namespace mcode::agent_tools {

std::unique_ptr<agent_core::Tool> MakeRunCodeTool(
    std::filesystem::path workspace, std::vector<std::string> child_tool_names,
    const std::atomic<bool>* cancel = nullptr,
    const std::optional<std::int64_t>* turn_deadline_ms = nullptr);

}  // namespace mcode::agent_tools
