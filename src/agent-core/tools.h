#pragma once

// Tool contract of the agent core. Mirrors packages/agent-core/src/tools.ts:
// a definition (name, description, JSON schema, execution mode) plus an
// implementation. Hosts own the registry; the turn runner only executes calls
// through the injected authorizer and registry.

#include <map>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent-runtime/types.h"

namespace mcode::agent_core {

enum class ToolExecutionMode { kParallel, kSequential };

struct ToolDefinition {
  std::string name;
  std::string description;
  nlohmann::json schema;  // JSON Schema object
  ToolExecutionMode execution_mode = ToolExecutionMode::kParallel;
};

struct ToolResult {
  std::string tool_name;
  std::string text;
  bool is_error = false;
  // Set by a lifecycle tool (EnterPlanMode / ExitPlanMode / wrap_up): the Turn
  // ends as soon as this result is recorded.
  bool terminate = false;
  // Optional source-owned structured failure code for observers. Not inferred from text.
  std::string error_code;
};

class Tool {
 public:
  virtual ~Tool() = default;
  virtual const ToolDefinition& Definition() const = 0;
  // Invalid arguments and runtime failures are returned as an error result,
  // never thrown.
  virtual ToolResult Execute(const nlohmann::json& arguments) = 0;
};

class ToolRegistry {
 public:
  void Add(std::unique_ptr<Tool> tool);
  Tool* Find(const std::string& name) const;
  std::vector<Tool*> All() const;
  std::vector<agent_runtime::ToolSpec> Specs() const;
  bool empty() const { return tools_.empty(); }

 private:
  std::vector<std::unique_ptr<Tool>> tools_;
  std::map<std::string, Tool*> by_name_;
};

// Returns true when the call may run. `deny_reason` is shown to the model as
// the tool error.
using ToolAuthorizer = std::function<bool(const ToolDefinition&, const nlohmann::json&,
                                          std::string& deny_reason)>;

}  // namespace mcode::agent_core
