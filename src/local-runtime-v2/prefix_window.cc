#include "local-runtime-v2/prefix_window.h"

#include <algorithm>
#include <memory>
#include <set>
#include <utility>

#include <nlohmann/json.hpp>

namespace mcode::app {
namespace {

// Stands in for a tool that is no longer available in the Session. Declared (inline) placeholders
// keep the frozen definition; a deferred one accepts any arguments, so the call reaches this error.
class UnavailableTool final : public agent_core::Tool {
 public:
  explicit UnavailableTool(const FrozenTool& frozen) {
    definition_.name = frozen.name;
    definition_.description = frozen.description;
    definition_.schema = nlohmann::json::parse(frozen.schema, nullptr, false);
    if (definition_.schema.is_discarded()) definition_.schema = nlohmann::json::object();
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const nlohmann::json&) override {
    return {definition_.name, definition_.name + " is not available in this session right now.",
            true, false, {}};
  }

 private:
  agent_core::ToolDefinition definition_;
};

std::string Join(const std::vector<std::string>& names) {
  std::string joined;
  for (const std::string& name : names) {
    if (!joined.empty()) joined += ", ";
    joined += name;
  }
  return joined;
}

// The notice a Turn's user message carries: the complete deviation from the window, so it replaces
// any earlier notice of the window.
std::string RenderWindowNotice(const std::vector<std::string>& added,
                               const std::vector<std::string>& removed,
                               const std::vector<std::string>& changed) {
  std::string text =
      "<system-reminder>\n<tool-availability-update>\n"
      "The tools available in this session differ from your tool list, which is unchanged. "
      "This update states the complete difference and replaces any earlier one.\n";
  if (!added.empty()) {
    text += "Tools added (not in your tool list: find them with `tool_search`, then call them with "
            "`mcp_invoke`): " +
            Join(added) + ".\n";
  }
  if (!removed.empty()) {
    text += "Tools no longer available in this session right now (a call returns an error): " +
            Join(removed) + ".\n";
  }
  if (!changed.empty()) {
    text += "Tools whose definition changed (they stay in the catalog: load the current definition "
            "with `tool_search` before calling them): " +
            Join(changed) + ".\n";
  }
  text += "</tool-availability-update>\n</system-reminder>";
  return text;
}

}  // namespace

FrozenTool FreezeTool(const agent_core::ToolDefinition& definition) {
  return FrozenTool{definition.name, definition.description, definition.schema.dump()};
}

bool SameDefinition(const FrozenTool& frozen, const agent_core::ToolDefinition& definition) {
  return frozen.description == definition.description &&
         frozen.schema == definition.schema.dump();
}

std::optional<PrefixWindow> PrefixWindowRegistry::Find(const std::string& session_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto found = windows_.find(session_id);
  if (found == windows_.end()) return std::nullopt;
  return found->second;
}

void PrefixWindowRegistry::Store(const std::string& session_id, PrefixWindow window) {
  std::lock_guard<std::mutex> lock(mutex_);
  windows_[session_id] = std::move(window);
}

void PrefixWindowRegistry::Reset(const std::string& session_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  windows_.erase(session_id);
}

PrefixWindow StartPrefixWindow(const std::string& fingerprint,
                               const std::vector<agent_core::Tool*>& candidates, bool defer,
                               const std::string& catalog) {
  PrefixWindow window;
  window.fingerprint = fingerprint;
  window.gateways = defer;
  window.catalog = defer ? catalog : std::string();
  for (const agent_core::Tool* tool : candidates) {
    const agent_core::ToolDefinition& definition = tool->Definition();
    if (defer) {
      window.deferred_tools[definition.name] = FreezeTool(definition);
    } else {
      window.inline_tools[definition.name] = FreezeTool(definition);
    }
  }
  return window;
}

bool CanContinuePrefixWindow(const PrefixWindow& window,
                             const std::vector<agent_core::Tool*>& candidates) {
  for (const agent_core::Tool* tool : candidates) {
    const agent_core::ToolDefinition& definition = tool->Definition();
    const auto declared = window.inline_tools.find(definition.name);
    if (declared != window.inline_tools.end()) {
      // Keeping the old declaration while the tool runs a new schema would have the model build
      // arguments for parameters that no longer exist: the window ends (one cache miss).
      if (!SameDefinition(declared->second, definition)) return false;
      continue;
    }
    if (window.deferred_tools.count(definition.name) == 0 && !window.gateways) return false;
  }
  return true;
}

WindowDeclaration DeclarePrefixWindowTools(const PrefixWindow& window,
                                           const std::vector<agent_core::Tool*>& candidates,
                                           agent_core::ToolRegistry& tools) {
  WindowDeclaration declaration;
  std::set<std::string> present;
  std::vector<std::string> added;
  std::vector<std::string> removed;
  std::vector<std::string> changed;

  for (agent_core::Tool* tool : candidates) {
    const agent_core::ToolDefinition& definition = tool->Definition();
    present.insert(definition.name);
    if (window.inline_tools.count(definition.name) != 0) continue;
    // Not declared: reached through the gateways only.
    tools.SetModelVisibility(definition.name, false);
    declaration.searchable.push_back(tool);
    declaration.gateway_targets.push_back(tool);
    const auto frozen = window.deferred_tools.find(definition.name);
    if (frozen == window.deferred_tools.end()) {
      added.push_back(definition.name);
    } else if (!SameDefinition(frozen->second, definition)) {
      changed.push_back(definition.name);
    }
  }

  for (const auto& [name, frozen] : window.inline_tools) {
    if (present.count(name) != 0) continue;
    // Declared, so the placeholder keeps the frozen definition and stays in the declarations.
    tools.Add(std::make_unique<UnavailableTool>(frozen));
    removed.push_back(name);
  }
  for (const auto& [name, frozen] : window.deferred_tools) {
    if (present.count(name) != 0) continue;
    auto placeholder = std::make_unique<UnavailableTool>(frozen);
    agent_core::Tool* target = placeholder.get();
    tools.Add(std::move(placeholder));
    tools.SetModelVisibility(name, false);
    declaration.gateway_targets.push_back(target);
    removed.push_back(name);
  }

  std::sort(added.begin(), added.end());
  std::sort(removed.begin(), removed.end());
  std::sort(changed.begin(), changed.end());
  if (!added.empty() || !removed.empty() || !changed.empty()) {
    declaration.notice = RenderWindowNotice(added, removed, changed);
  }
  return declaration;
}

}  // namespace mcode::app
