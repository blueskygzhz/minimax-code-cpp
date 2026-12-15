#include "agent-core/tools.h"

namespace mcode::agent_core {

void ToolRegistry::Add(std::unique_ptr<Tool> tool) {
  if (!tool) return;
  by_name_[tool->Definition().name] = tool.get();
  tools_.push_back(std::move(tool));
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
    specs.push_back(agent_runtime::ToolSpec{definition.name, definition.description,
                                            definition.schema});
  }
  return specs;
}

}  // namespace mcode::agent_core
