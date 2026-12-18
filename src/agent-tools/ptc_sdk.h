#pragma once

// The `declare const tools` block of run_code's description: one TypeScript signature per child
// tool, rendered from its JSON Schema. A port of renderPtcToolSdk and its helpers in
// packages/harness/src/agent-host/runner/ptc/tool-sdk.ts. The schema is read in its own key order,
// because the reference prints the properties in source order.

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace mcode::agent_tools {

struct PtcSdkTool {
  std::string name;
  std::string description;
  nlohmann::ordered_json schema;  // JSON Schema object, keys in declaration order
};

// Renders the SDK for `tools` in the given order. No child has a native data type, so every
// signature returns Promise<ToolResult>, as the reference does for a child without one.
std::string RenderPtcToolSdk(const std::vector<PtcSdkTool>& tools);

}  // namespace mcode::agent_tools
