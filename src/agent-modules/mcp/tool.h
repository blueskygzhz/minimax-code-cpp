#pragma once

// Adapter that exposes one MCP server tool as a core Tool. Mirrors the tool
// projection of packages/agent-modules/mcp/src/runtime/types.ts: the
// model-facing name is rewritten but calls route with the original identity.

#include <memory>
#include <string>

#include "agent-core/tools.h"
#include "agent-modules/mcp/client.h"

namespace mcode::agent_modules::mcp {

class ServerTool : public agent_core::Tool {
 public:
  ServerTool(std::shared_ptr<StdioClient> client, std::string runtime_name,
             ToolDefinition definition);

  const agent_core::ToolDefinition& Definition() const override { return projected_; }
  agent_core::ToolResult Execute(const nlohmann::json& arguments) override;

 private:
  std::shared_ptr<StdioClient> client_;
  std::string runtime_name_;
  ToolDefinition server_tool_;
  agent_core::ToolDefinition projected_;
};

// Renders a tools/call result's content blocks as text.
std::string RenderResult(const nlohmann::json& result);

}  // namespace mcode::agent_modules::mcp
