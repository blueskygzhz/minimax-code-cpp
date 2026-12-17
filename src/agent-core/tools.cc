#include "agent-core/tools.h"

namespace mcode::agent_core {

void ToolRegistry::Add(std::unique_ptr<Tool> tool) {
  if (!tool) return;
  by_name_[tool->Definition().name] = tool.get();
  tools_.push_back(std::move(tool));
}

void ToolRegistry::SetModelVisibility(const std::string& name, bool visible) {
  if (visible) {
    hidden_from_model_.erase(name);
  } else {
    hidden_from_model_.insert(name);
  }
}

void ToolRegistry::SetAllModelVisibility(bool visible) {
  hidden_from_model_.clear();
  if (!visible) {
    for (const auto& tool : tools_) hidden_from_model_.insert(tool->Definition().name);
  }
}

Tool* ToolRegistry::Find(const std::string& name) const {
  auto it = by_name_.find(name);
  return it == by_name_.end() ? nullptr : it->second;
}

std::vector<Tool*> ToolRegistry::All() const {
  std::vector<Tool*> tools;
  tools.reserve(tools_.size());
  for (const auto& tool : tools_) tools.push_back(tool.get());
  return tools;
}

std::vector<agent_runtime::ToolSpec> ToolRegistry::Specs() const {
  std::vector<agent_runtime::ToolSpec> specs;
  specs.reserve(tools_.size());
  for (const auto& tool : tools_) {
    const ToolDefinition& definition = tool->Definition();
    if (hidden_from_model_.count(definition.name) != 0) continue;
    specs.push_back(agent_runtime::ToolSpec{definition.name, definition.description,
                                            definition.schema});
  }
  return specs;
}

}  // namespace mcode::agent_core
