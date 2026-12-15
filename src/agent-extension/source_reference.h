#pragma once

// `sourceReferenceExtension`: standardizes tool provenance after each call.
// Mirrors packages/agent-extension/src/source-reference.ts (the adapter and
// reference model; the citation-alias protocol and its bounded retry are not
// ported because this core has no citation consumer).
//
// References are collected per Tool call and exposed to the host; nothing here
// changes the model-visible text.
//
// Not mounted by the local host: the reference mounts its runtime source-reference
// extension only behind isLocalSourceProvenanceEnabled, which is false in every
// environment (packages/shared/src/source-provenance.ts).

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent-extension/api.h"

namespace mcode::agent_extension {

inline constexpr const char* kSourceReferenceDetailsKey = "source_references";
inline constexpr const char* kSourceReferenceMarkerTag = "source_reference";

struct ToolSourceReference {
  int version = 1;
  std::string type;  // "file" | "web" | "mcp" | "app"
  std::string source_id;
  std::string name;
  std::string tool_call_id;
  std::string tool_name;
  std::string result_path = "$";
  std::string provider;
  std::string url;
  std::string path;
  std::string citation_mode;
};

struct ToolSourceAdapterInput {
  std::string tool_call_id;
  std::string tool_name;
  nlohmann::json args;
  std::string result_text;
  bool is_error = false;
  TurnCtx turn;
};

using ToolSourceAdapter = std::function<std::vector<ToolSourceReference>(const ToolSourceAdapterInput&)>;

// file: a `read` argument or a path named in a bash command.
ToolSourceAdapter FileSourceAdapter();
// web: http(s) URLs from web search / fetch arguments and results.
ToolSourceAdapter WebSourceAdapter();
// mcp: an `mcp__server__tool` call.
ToolSourceAdapter McpSourceAdapter();

struct SourceReferenceExtensionOptions {
  std::vector<ToolSourceAdapter> adapters;
  // Receives every reference a tool call produced, in adapter order.
  std::function<void(const std::vector<ToolSourceReference>&)> on_references;
  std::string id = "source-reference";
  std::string description =
      "Standardize tool-provided source references after each tool call.";
};

AgentExtension SourceReferenceExtension(SourceReferenceExtensionOptions options);

// The default adapter set: file, web, mcp.
std::vector<ToolSourceAdapter> DefaultSourceAdapters();

}  // namespace mcode::agent_extension
