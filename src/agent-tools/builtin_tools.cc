#include "agent-tools/builtin_tools.h"

namespace mcode::agent_tools {

namespace background_task = mcode::agent_modules::background_task;

void AddBuiltinTools(agent_core::ToolRegistry& registry,
                     const std::filesystem::path& workspace,
                     background_task::Manager* background, const std::string& session_id,
                     const std::atomic<bool>* cancel) {
  registry.Add(MakeReadTool(workspace));
  registry.Add(MakeWriteTool(workspace));
  registry.Add(MakeEditTool(workspace));
  registry.Add(MakeBashTool(workspace, background, session_id, cancel));
  registry.Add(MakeGrepTool(workspace));
  registry.Add(MakeGlobTool(workspace));
}

}  // namespace mcode::agent_tools
