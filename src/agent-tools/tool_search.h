#pragma once

// Tool Search deferral (upstream packages/agent-tools/src/mcp-disclosure): MCP tools whose
// definitions would crowd the request stay out of the model's tool list. `tool_search` finds them
// by BM25 keyword search and returns their full definitions; `mcp_invoke` calls one by name. The
// target of an `mcp_invoke` call is authorized and hooked as if the model had called it directly.

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent-core/tools.h"

namespace mcode::agent_tools {

// Upstream DEFAULT_DEFER_BUDGET_TOKENS and MAX_INLINE_CONFIGURED_TOOLS.
inline constexpr std::int64_t kDefaultDeferBudgetTokens = 27500;
inline constexpr std::size_t kMaxInlineConfiguredTools = 64;
// Upstream maxSchemaTextLen default: a schema longer than this is cut in tool_search results.
inline constexpr std::size_t kDefaultMaxSchemaTextLen = 4096;

// Estimated tokens of one definition: about four ASCII characters per token, plus one per other
// code point (upstream estimateToolDefinitionTokens).
std::int64_t EstimateToolDefinitionTokens(const agent_core::ToolDefinition& definition);

struct ToolSearchSettings {
  bool enabled = true;
  // A fixed budget applies only when no ratio is configured (upstream resolveMcpDisclosureOptions).
  std::optional<double> threshold_pct;
  int min_defer_count = 1;
  int top_k_default = 5;
  int top_k_max = 20;
};

// Decides whether the MCP tools of this Turn are deferred. `candidates` are the deferrable tools,
// `context_window` the model's window (0 when unknown). Mirrors planMcpDisclosure for a non-PTC
// Turn without a prefix window.
bool ShouldDeferMcpTools(const std::vector<const agent_core::Tool*>& candidates,
                         std::int64_t context_window, const ToolSearchSettings& settings);

// `tool_search` over the deferred tools: `query` (BM25 keywords) and/or `regex`; `top_k` caps the
// results. Each result carries its name, description and input schema.
std::unique_ptr<agent_core::Tool> MakeToolSearchTool(std::vector<agent_core::Tool*> deferred,
                                                     const ToolSearchSettings& settings);

// `mcp_invoke`, the gateway to the deferred tools. The turn runner resolves its calls with
// ResolveMcpInvoke and runs the target through the ordinary path; the tool itself only reports
// why a call did not resolve, and never runs a target.
std::unique_ptr<agent_core::Tool> MakeMcpInvokeTool(std::vector<agent_core::Tool*> deferred);

struct McpInvokeTarget {
  std::string name;
  nlohmann::json arguments;
};

// Resolves an `mcp_invoke` call (`tool_name` plus `arguments` or `arguments_json`) to one of the
// deferred tools. On failure returns nullopt and sets `error` to the text the model receives.
std::optional<McpInvokeTarget> ResolveMcpInvoke(const nlohmann::json& arguments,
                                                const std::vector<agent_core::Tool*>& deferred,
                                                std::string& error);

// The deferred tool catalog: the names the model may call through `mcp_invoke`, with a hint on
// how to find their definitions. Empty when nothing is deferred.
std::string RenderDeferredToolCatalog(const std::vector<const agent_core::Tool*>& deferred);

}  // namespace mcode::agent_tools
