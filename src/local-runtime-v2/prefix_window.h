#pragma once

// Prefix window (upstream packages/agent-tools/src/mcp-disclosure/window.ts, P15). From a Session's
// first Turn, or the first Turn after a committed compaction, up to the next compaction, the MCP
// tools are frozen: which ones are declared inline and which the deferred catalog lists. Every Turn
// of the window declares the same tools and system prompt, so the provider's prompt cache keeps
// hitting. A change in between does not change the declarations: the Turn's user message states
// it (RenderWindowNotice), except that an inline tool whose definition changed ends the window.
// Native and builtin tools are not candidates: they are listed as the Turn finds them.
// The windows live in process memory only.

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "agent-core/tools.h"

namespace mcode::app {

// A candidate tool as the window froze it: the texts a declaration or the catalog shows.
struct FrozenTool {
  std::string name;
  std::string description;
  std::string schema;  // the input schema as JSON text
};

FrozenTool FreezeTool(const agent_core::ToolDefinition& definition);

// Whether the definition still reads as frozen (description and schema text).
bool SameDefinition(const FrozenTool& frozen, const agent_core::ToolDefinition& definition);

struct PrefixWindow {
  // Model, prompt, PTC and Tool Search options; any change starts a new window.
  std::string fingerprint;
  // Candidates declared inline at the window start, by name.
  std::map<std::string, FrozenTool> inline_tools;
  // Candidates the catalog lists (not declared), by name, with the definitions then.
  std::map<std::string, FrozenTool> deferred_tools;
  // tool_search and mcp_invoke are declared.
  bool gateways = false;
  // The deferred catalog text the window froze (empty when nothing is deferred).
  std::string catalog;
  // The system prompt the window froze on its first Turn.
  std::string system_prompt;
};

// The windows of the Sessions of one process, keyed by Session id.
class PrefixWindowRegistry {
 public:
  std::optional<PrefixWindow> Find(const std::string& session_id) const;
  void Store(const std::string& session_id, PrefixWindow window);
  void Reset(const std::string& session_id);

 private:
  mutable std::mutex mutex_;
  std::map<std::string, PrefixWindow> windows_;
};

// Freezes a window from this Turn's candidates: all deferred (with the gateways and the catalog)
// or all inline.
PrefixWindow StartPrefixWindow(const std::string& fingerprint,
                               const std::vector<agent_core::Tool*>& candidates, bool defer,
                               const std::string& catalog);

// Whether `window` can declare this Turn's candidates. False when an inline candidate changed its
// definition, or a new candidate needs the gateways the window did not declare.
bool CanContinuePrefixWindow(const PrefixWindow& window,
                             const std::vector<agent_core::Tool*>& candidates);

// What a Turn declares of its window: the deferred tools the gateways reach and the notice.
struct WindowDeclaration {
  // Deferred tools `mcp_invoke` may reach: the present ones and the removed ones, whose
  // placeholders answer that they are not available.
  std::vector<agent_core::Tool*> gateway_targets;
  // The present deferred tools `tool_search` searches.
  std::vector<agent_core::Tool*> searchable;
  // The user-message notice of this Turn; empty when the Turn deviates from the window in nothing.
  std::string notice;
};

// Declares the window's tools on `tools`, the Turn's registry with `candidates` in it. Expects a
// window that CanContinuePrefixWindow accepted (or one just started). Candidates that are not
// declared inline are hidden; a removed inline candidate is kept as a visible placeholder with its
// frozen definition, a removed deferred one as a hidden target of `mcp_invoke`.
WindowDeclaration DeclarePrefixWindowTools(const PrefixWindow& window,
                                           const std::vector<agent_core::Tool*>& candidates,
                                           agent_core::ToolRegistry& tools);

}  // namespace mcode::app
