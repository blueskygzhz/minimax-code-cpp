#pragma once

// Adapter that exposes one MCP server tool as a core Tool. Mirrors the tool
// projection of packages/agent-modules/mcp/src/runtime/types.ts: the
// model-facing name is rewritten but calls route with the original identity.

#include <atomic>
#include <memory>
#include <string>

#include "agent-core/tools.h"
#include "agent-modules/mcp/client.h"

namespace mcode::agent_modules::mcp {

class ServerTool : public agent_core::Tool {
 public:
  // `cancel` is the Turn's cancellation flag (nullptr: never cancelled). A call still waiting for
  // the server when it is set ends at once with an error result.
  ServerTool(std::shared_ptr<StdioClient> client, std::string runtime_name,
             ToolDefinition definition, const std::atomic<bool>* cancel = nullptr);

  const agent_core::ToolDefinition& Definition() const override { return projected_; }
  agent_core::ToolResult Execute(const nlohmann::json& arguments) override;

 private:
  std::shared_ptr<StdioClient> client_;
  std::string runtime_name_;
  ToolDefinition server_tool_;
  agent_core::ToolDefinition projected_;
  const std::atomic<bool>* cancel_;
};

// Renders a tools/call result's content blocks as text.
std::string RenderResult(const nlohmann::json& result);

}  // namespace mcode::agent_modules::mcp
