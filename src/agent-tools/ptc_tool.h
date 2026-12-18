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
#include "agent-tools/ptc_store.h"

namespace mcode::agent_tools {

// Saves a whole return value as a Session artifact and returns its reference, or nullopt when
// the write failed (upstream PtcReturnArtifactWriter; the host supplies the storage).
using ReturnArtifactWriter = std::function<std::optional<std::string>(const std::string& text)>;

// Epoch milliseconds. The program clock and the Turn deadline both read it; tests inject their own.
using PtcClockMs = std::function<std::int64_t()>;

// `store` is the Session's value store. nullptr leaves `store` and `load` unbound (upstream
// withStore); a store also adds them to the run_code description. `script_roots` are the
// directories `import()` may read (upstream PtcScriptRoots); a program imports only from them.
std::unique_ptr<agent_core::Tool> MakeRunCodeTool(
    std::filesystem::path workspace, std::vector<std::string> child_tool_names,
    const std::atomic<bool>* cancel = nullptr,
    const std::optional<std::int64_t>* turn_deadline_ms = nullptr,
    ReturnArtifactWriter write_artifact = nullptr, PtcClockMs now_ms = nullptr,
    PtcStoreHandle store = nullptr, std::vector<std::filesystem::path> script_roots = {});

// Gives a run_code tool the definitions of its listed children, so its description carries the
// reference's SDK block (renderPtcToolSdk). A child without a definition in `children` is listed by
// name only. `run_code` must be a tool from MakeRunCodeTool; other tools are left unchanged.
void SetRunCodeChildSchemas(agent_core::Tool& run_code,
                            const std::vector<agent_core::ToolDefinition>& children);

// Upstream PTC_DIRECT_ONLY_TOOL_NAMES: these stay top-level under PTC and run_code cannot call them.
bool IsPtcDirectOnlyToolName(const std::string& name);

// Hides from the model every tool a run_code child can reach. Direct tools (skill, task, ...)
// and run_code itself stay listed.
void HideChildToolsForPtc(agent_core::ToolRegistry& tools);

}  // namespace mcode::agent_tools
