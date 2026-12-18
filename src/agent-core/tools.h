#pragma once

// Tool contract of the agent core. Mirrors packages/agent-core/src/tools.ts:
// a definition (name, description, JSON schema, execution mode) plus an
// implementation. Hosts own the registry; the turn runner only executes calls
// through the injected authorizer and registry.

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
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
  // Optional source-owned structured code for observers. Not inferred from text. A failure code
  // is set on failed results; bash also sets EXIT_<n> on a completed command, so the exit status
  // is available to the PTC child projection.
  std::string error_code;
  // Set by a tool whose text is a tail of its output (the tool's own cut, not a guess from text).
  bool output_truncated = false;
  // Optional structured details for the host. run_code puts its PTC envelope here
  // ({"ptc": {"version", "child_calls", "retained_facts"}}). Null when absent.
  nlohmann::json details;
  // Optional media of the result: [{"mime": string, "data_base64": string}]. Null when absent.
  nlohmann::json media;
};

class Tool {
 public:
  virtual ~Tool() = default;
  virtual const ToolDefinition& Definition() const = 0;
  // Invalid arguments and runtime failures are returned as an error result,
  // never thrown.
  virtual ToolResult Execute(const nlohmann::json& arguments) = 0;
};

// Upstream repairRuntimeToolInput, for the top-level properties of a schema. A run_code child
// called directly is not declared in the request, so the model types its arguments without the
// schema: numbers and booleans arrive as strings and arrays as {"item": [...]}.
nlohmann::json RepairToolArguments(const nlohmann::json& schema, const nlohmann::json& arguments);

// Upstream renderDirectCallReminder: the reminder that follows the last direct call of a PTC
// reply, naming every run_code child it called. Empty when `names` is empty.
std::string RenderDirectCallReminder(const std::vector<std::string>& names);

// One child call of a nested tool (upstream PtcSubcallScheduler task), as the host decides it.
//
// `settled` is set when the call is decided on the host thread and no child runs: not found,
// refused, blocked, or a test double. Otherwise `execute` runs the child, possibly on a worker
// thread, so it may touch only the child tool and its own arguments; `complete` then runs on the
// host thread with that result, for the after-tool hooks, the events and the projection.
struct NestedCall {
  NestedCall() = default;
  NestedCall(nlohmann::json value) : settled(std::move(value)) {}  // NOLINT: settled results
  std::optional<nlohmann::json> settled;
  // The id the child runs under: the turn runner's toolCallId, which a failure also reports.
  std::string tool_call_id;
  ToolExecutionMode mode = ToolExecutionMode::kParallel;
  std::function<ToolResult()> execute;
  std::function<nlohmann::json(const ToolResult&)> complete;
};

using NestedToolExecutor = std::function<NestedCall(const std::string&, const nlohmann::json&)>;

class NestedTool {
 public:
  virtual ~NestedTool() = default;
  virtual void SetNestedToolExecutor(NestedToolExecutor executor) = 0;
  // The assistant reply the following nested calls belong to. The run_code calls of one reply
  // share one program clock (upstream keys the batch by AssistantMessage). 0 means no reply.
  virtual void SetNestedToolReply(std::uint64_t reply_key) { (void)reply_key; }
  // Brackets the admission of one nested call: the permission gate, approvals and BeforeToolCall
  // hooks. The program clock stands still while it is open (upstream pauseClockDuringAdmission).
  // Each Begin is paired with one End, in order.
  virtual void BeginNestedAdmission() {}
  virtual void EndNestedAdmission() {}
  // A nested call that is admitted and about to run. A foreground bash with an explicit timeout_ms
  // longer than the program has left extends the program clock (upstream extendForChildTimeout).
  virtual void ExtendNestedDeadline(const std::string& name, const nlohmann::json& arguments) {
    (void)name;
    (void)arguments;
  }
};

class ToolRegistry {
 public:
  void Add(std::unique_ptr<Tool> tool);
  void SetModelVisibility(const std::string& name, bool visible);
  void SetAllModelVisibility(bool visible);
  // Orders the tools by name, the order Specs() lists them in.
  void SortByName();
  Tool* Find(const std::string& name) const;
  std::vector<Tool*> All() const;
  std::vector<agent_runtime::ToolSpec> Specs() const;
  bool empty() const { return tools_.empty(); }

 private:
  std::vector<std::unique_ptr<Tool>> tools_;
  std::map<std::string, Tool*> by_name_;
  std::set<std::string> hidden_from_model_;
};

// Returns true when the call may run. `deny_reason` is shown to the model as
// the tool error.
using ToolAuthorizer = std::function<bool(const ToolDefinition&, const nlohmann::json&,
                                          std::string& deny_reason)>;

}  // namespace mcode::agent_core
