#pragma once

// `toolOutputBudgetExtension` and `webSearchContentBudgetExtension`: externalize
// oversized textual tool output and replace it with a recovery receipt. Mirror
// packages/agent-extension/src/tool-output-budget.ts.
//
// The host owns artifact storage: `write_artifact` stores the full text and
// returns the reference the model can read back. When it is absent or fails,
// the adapter keeps a bounded head/tail preview instead.

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>

#include "agent-extension/api.h"

namespace mcode::agent_extension {

struct ToolOutputArtifact {
  // Reference the model reads from, e.g. `file:/path/to/artifact.txt`.
  std::string reference;
  // Artifact metadata the receipt reads. `chunked_jsonl_v1` adds the instruction
  // to concatenate each chunk row's `text` field; empty for a plain text file.
  std::string read_format;
};

struct ToolOutputArtifactInput {
  TurnCtx turn;
  std::string tool_call_id;
  std::string tool_name;
  nlohmann::json args;
  std::string text;
  std::int64_t original_bytes = 0;
  bool sensitive = false;
  // One of several artifacts of the same tool call (for example `result-01`).
  std::string part;
};

struct ToolOutputBudgetExtensionOptions {
  std::int64_t max_inline_bytes = 20000;
  // Live host-owned override; invalid or throwing values keep max_inline_bytes.
  std::function<std::optional<std::int64_t>()> get_max_inline_bytes;
  // Head/tail bytes kept only when artifact persistence fails. Unset: the smaller
  // of max_inline_bytes and 2048.
  std::optional<std::int64_t> fallback_preview_bytes;
  // Per-tool inline limits; a tool listed here ignores the live and default limit.
  std::map<std::string, std::int64_t> per_tool_max_inline_bytes;
  // Tools whose artifacts are marked sensitive.
  std::set<std::string> sensitive_tools;
  // A receipt is only given when this Turn projects `read` to open the artifact.
  bool read_tool_available = true;
  std::function<std::optional<ToolOutputArtifact>(const ToolOutputArtifactInput&)> write_artifact;
  std::function<void(const std::string&, const ToolOutputArtifactInput&)> on_artifact_error;
  std::string id = "tool-output-budget";
  std::string description =
      "Externalize oversized textual tool results and replace them with a recovery receipt.";
};

// The receipt that replaces an externalized result.
std::string RenderExternalizedReceipt(const ToolOutputArtifact& artifact,
                                      const std::string& tool_name,
                                      const nlohmann::json& args, bool is_error);

// Head/tail preview used when the artifact cannot be persisted: ceil(budget/2)
// bytes of head, the notice, floor(budget/2) bytes of tail, both cut on UTF-8
// code point boundaries.
std::string HeadTailPreview(const std::string& text, std::int64_t budget_bytes,
                            const std::string& notice);

AgentExtension ToolOutputBudgetExtension(ToolOutputBudgetExtensionOptions options);

/** Head plus tail bytes of one page `content` kept in the model-visible result. */
inline constexpr std::int64_t kWebSearchContentInlineBytes = 4 * 1024;

struct WebSearchContentBudgetExtensionOptions {
  // Head plus tail bytes kept inline per page.
  std::int64_t max_content_bytes = kWebSearchContentInlineBytes;
  // Whether this Turn projects `read` (see ToolOutputBudgetExtensionOptions).
  bool read_tool_available = true;
  // Persists one page's full `content`; `input.part` names the page (`result-01`, ...).
  std::function<std::optional<ToolOutputArtifact>(const ToolOutputArtifactInput&)> write_artifact;
  std::function<void(const std::string&, const ToolOutputArtifactInput&)> on_artifact_error;
};

// The web_search rule of the output budget: bounds each page once, before the
// result enters History and before the tool-output budget measures it. Every
// page `content` is written to its own artifact, named by `content_file`; a
// `content` above the limit keeps its head and tail around a marker. The result
// is left alone when the search failed, when the Turn cannot read artifacts, or
// when a write fails. The current core has no web_search tool, so this stays
// inert until one is registered.
AgentExtension WebSearchContentBudgetExtension(WebSearchContentBudgetExtensionOptions options);

}  // namespace mcode::agent_extension
