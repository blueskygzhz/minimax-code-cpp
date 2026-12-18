#include "agent-core/tools.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace mcode::agent_core {

namespace {

bool ParseWholeNumber(const std::string& text, double& out) {
  if (text.empty()) return false;
  char* end = nullptr;
  out = std::strtod(text.c_str(), &end);
  return end == text.c_str() + text.size() && std::isfinite(out);
}

}  // namespace

nlohmann::json RepairToolArguments(const nlohmann::json& schema, const nlohmann::json& arguments) {
  if (!arguments.is_object() || !schema.is_object() || !schema.contains("properties") ||
      !schema["properties"].is_object()) {
    return arguments;
  }
  nlohmann::json repaired = arguments;
  for (auto it = repaired.begin(); it != repaired.end(); ++it) {
    const auto property = schema["properties"].find(it.key());
    if (property == schema["properties"].end() || !property->is_object()) continue;
    const std::string type = property->value("type", std::string());
    nlohmann::json& value = it.value();
    if ((type == "number" || type == "integer") && value.is_string()) {
      double number = 0;
      if (!ParseWholeNumber(value.get<std::string>(), number)) continue;
      if (type == "integer") {
        if (std::floor(number) != number) continue;
        value = static_cast<std::int64_t>(number);
      } else {
        value = number;
      }
    } else if (type == "boolean" && value.is_string()) {
      const std::string text = value.get<std::string>();
      if (text == "true") value = true;
      if (text == "false") value = false;
    } else if (type == "array") {
      if (value.is_object() && value.size() == 1 && value.contains("item") &&
          value["item"].is_array()) {
        value = value["item"];
      } else if (value.is_string()) {
        const nlohmann::json parsed = nlohmann::json::parse(value.get<std::string>(), nullptr, false);
        if (parsed.is_array()) value = parsed;
      }
    }
  }
  return repaired;
}

std::string RenderDirectCallReminder(const std::vector<std::string>& names) {
  const std::set<std::string> unique(names.begin(), names.end());
  if (unique.empty()) return {};
  const std::vector<std::string> sorted(unique.begin(), unique.end());
  std::string joined;
  if (sorted.size() == 1) {
    joined = sorted.front();
  } else {
    for (std::size_t i = 0; i + 1 < sorted.size(); ++i) {
      if (i != 0) joined += ", ";
      joined += sorted[i];
    }
    joined += " and " + sorted.back();
  }
  const std::string& first = sorted.front();
  const std::string example =
      first == "bash" && sorted.size() == 1
          ? "await tools.bash({ command: ... })"
          : "await tools[" + nlohmann::json(first).dump() + "]({ ... })";
  const std::string pronoun = sorted.size() == 1 ? "it" : "them";
  return "<system-reminder>\nDo not call " + joined + " directly in this turn. Call " + pronoun +
         " inside run_code: " + example +
         ". Put your next tool calls in one run_code program.\n</system-reminder>";
}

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

void ToolRegistry::SortByName() {
  std::stable_sort(tools_.begin(), tools_.end(),
                   [](const std::unique_ptr<Tool>& a, const std::unique_ptr<Tool>& b) {
                     return a->Definition().name < b->Definition().name;
                   });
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
