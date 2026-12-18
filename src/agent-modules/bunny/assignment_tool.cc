#include "agent-modules/bunny/assignment_tool.h"

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent-modules/bunny/assignment_queue.h"
#include "agent-modules/bunny/assignment_store.h"
#include "shared/error.h"
#include "shared/strings.h"

namespace mcode::agent_modules::bunny {
namespace {

using json = nlohmann::json;

constexpr const char* kToolName = "assignment_create";
// The longest goal the tool takes, counted in characters (UTF-8 code points) of the trimmed goal.
constexpr std::size_t kMaxGoalCharacters = 4096;

// The characters of UTF-8 text: every byte that does not continue a multi-byte sequence starts one.
std::size_t CountCharacters(const std::string& text) {
  std::size_t count = 0;
  for (const char c : text) {
    if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++count;
  }
  return count;
}

// A refused call: nothing was dispatched, and the code is also set for observers.
agent_core::ToolResult Refusal(const std::string& code, const std::string& message) {
  agent_core::ToolResult result;
  result.tool_name = kToolName;
  result.text = code + ": " + message;
  result.is_error = true;
  result.error_code = code;
  return result;
}

const char* Description() {
  return "Dispatch a task that runs in its own Session. Returns the assignment id and the Session "
         "at once, without waiting for the task to finish. The task receives only the goal and the "
         "done-when criteria, not this conversation, so write the goal in full. Unless reportBack "
         "is false, the task's final answer is reported to this Session when it finishes. Tasks "
         "beyond the concurrency limit wait in a queue, and the result then gives the queue "
         "position.";
}

json Schema() {
  return json{
      {"type", "object"},
      {"properties",
       json{
           {"goal",
            json{{"type", "string"},
                 {"minLength", 1},
                 {"maxLength", kMaxGoalCharacters},
                 {"description",
                  "What the task must do, in full. The task does not see this conversation."}}},
           {"doneWhen",
            json{{"type", "array"},
                 {"items", json{{"type", "string"}}},
                 {"description", "Criteria that mark the task done, one per item. Optional."}}},
           {"reportBack",
            json{{"type", "boolean"},
                 {"description",
                  "Whether the task's final answer is reported to this Session when it finishes. "
                  "Defaults to true."}}},
       }},
      {"required", json::array({"goal"})},
      {"additionalProperties", false},
  };
}

class AssignmentCreateTool final : public agent_core::Tool {
 public:
  AssignmentCreateTool(AssignmentQueue& queue, std::string assigner_session_id)
      : queue_(queue), assigner_session_id_(std::move(assigner_session_id)) {}

  const agent_core::ToolDefinition& Definition() const override {
    static const agent_core::ToolDefinition definition = [] {
      agent_core::ToolDefinition value;
      value.name = kToolName;
      value.description = Description();
      value.schema = Schema();
      // Calls of one reply dispatch in the order the model wrote them, which is the queue's order.
      value.execution_mode = agent_core::ToolExecutionMode::kSequential;
      return value;
    }();
    return definition;
  }

  agent_core::ToolResult Execute(const json& arguments) override {
    if (!arguments.is_object()) return Refusal("INVALID_ARGUMENT", "arguments must be an object.");
    for (const auto& item : arguments.items()) {
      const std::string& key = item.key();
      if (key == "model") {
        return Refusal("INVALID_ARGUMENT",
                       "model is not a parameter of assignment_create: the task runs on the model "
                       "chosen in the user's settings.");
      }
      if (key != "goal" && key != "doneWhen" && key != "reportBack") {
        return Refusal("INVALID_ARGUMENT", "unknown parameter " + key + ".");
      }
    }

    if (!arguments.contains("goal") || !arguments["goal"].is_string()) {
      return Refusal("INVALID_ARGUMENT", "goal must be a string.");
    }
    const std::string goal = shared::Trim(arguments["goal"].get<std::string>());
    if (goal.empty()) return Refusal("INVALID_ARGUMENT", "goal must not be blank.");
    if (CountCharacters(goal) > kMaxGoalCharacters) {
      return Refusal("INVALID_ARGUMENT", "goal must be at most 4096 characters.");
    }

    // The RPC's rules for doneWhen and reportBack: an absent or null value means the default.
    std::vector<std::string> done_when;
    if (arguments.contains("doneWhen") && !arguments["doneWhen"].is_null()) {
      const json& items = arguments["doneWhen"];
      if (!items.is_array()) {
        return Refusal("INVALID_ARGUMENT", "doneWhen must be an array of strings.");
      }
      for (const json& item : items) {
        const std::string criterion = item.is_string() ? shared::Trim(item.get<std::string>()) : "";
        if (criterion.empty()) {
          return Refusal("INVALID_ARGUMENT", "doneWhen entries must be non-empty strings.");
        }
        done_when.push_back(criterion);
      }
    }
    bool report_back = true;
    if (arguments.contains("reportBack") && !arguments["reportBack"].is_null()) {
      if (!arguments["reportBack"].is_boolean()) {
        return Refusal("INVALID_ARGUMENT", "reportBack must be a boolean.");
      }
      report_back = arguments["reportBack"].get<bool>();
    }

    // The RPC's own dispatch: the same queue call, with the same admission, start and report.
    AssignmentRecord record;
    shared::Error failure;
    int queue_position = -1;
    if (!queue_.Dispatch(assigner_session_id_, goal, done_when, "", record, failure, report_back,
                         &queue_position)) {
      return Refusal(failure.code.empty() ? "DISPATCH_FAILED" : failure.code, failure.message);
    }

    agent_core::ToolResult result;
    result.tool_name = kToolName;
    result.text = "assignment " + record.assignment_id + " dispatched in session " +
                  record.session_id + ", state " + AssignmentStateName(record.state);
    if (queue_position > 0) result.text += ", queue position " + std::to_string(queue_position);
    return result;
  }

 private:
  AssignmentQueue& queue_;
  const std::string assigner_session_id_;
};

}  // namespace

std::unique_ptr<agent_core::Tool> MakeAssignmentCreateTool(AssignmentQueue& queue,
                                                           const std::string& assigner_session_id) {
  return std::make_unique<AssignmentCreateTool>(queue, assigner_session_id);
}

}  // namespace mcode::agent_modules::bunny
