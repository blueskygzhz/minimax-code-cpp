#include "agent-modules/acp-tool/acp_tool.h"

#include <optional>
#include <string>
#include <utility>

namespace mcode::agent_modules::acp_tool {
namespace {

void AppendAttribute(std::string& out, const char* name, const std::string& value) {
  if (value.empty()) return;
  std::string escaped;
  escaped.reserve(value.size());
  for (const char c : value) {
    switch (c) {
      case '&':
        escaped += "&amp;";
        break;
      case '<':
        escaped += "&lt;";
        break;
      case '>':
        escaped += "&gt;";
        break;
      case '"':
        escaped += "&quot;";
        break;
      case '\'':
        escaped += "&#39;";
        break;
      default:
        escaped.push_back(c);
    }
  }
  out += " ";
  out += name;
  out += "=\"";
  out += escaped;
  out += "\"";
}

std::string RequireString(const nlohmann::json& value) {
  return value.is_string() ? value.get<std::string>() : std::string();
}

const char* RunStatusName(AcpCallStatus status) {
  switch (status) {
    case AcpCallStatus::kCompleted:
      return "succeeded";
    case AcpCallStatus::kStopped:
      return "aborted";
    case AcpCallStatus::kQueued:
    case AcpCallStatus::kRunning:
    case AcpCallStatus::kFailed:
      break;
  }
  return "failed";
}

std::string AcpErrorEnvelope(const std::string& agent_name, const std::string& code,
                             const std::string& message) {
  std::string tag = "<acp_error";
  AppendAttribute(tag, "agent_name", agent_name);
  AppendAttribute(tag, "code", code);
  return tag + ">" + message + "</acp_error>";
}

nlohmann::json AcpSchema() {
  return nlohmann::json{
      {"type", "object"},
      {"properties",
       nlohmann::json{
           {"description",
            nlohmann::json{
                {"type", "string"},
                {"minLength", 1},
                {"description",
                 "Short title for this call shown to the user, separate from the prompt."}}},
           {"prompt",
            nlohmann::json{
                {"type", "string"},
                {"minLength", 1},
                {"description",
                 "Self-contained message for the ACP agent: objective, relevant facts, scope, "
                 "and the deliverable or response format you expect back."}}},
           {"agent_name",
            nlohmann::json{
                {"type", "string"},
                {"minLength", 1},
                {"description",
                 "Name of a configured ACP agent (from the `acpAgents` configuration) to call."}}},
       }},
      {"required", nlohmann::json::array({"description", "prompt", "agent_name"})},
      {"additionalProperties", false},
  };
}

class AcpToolImpl : public agent_core::Tool {
 public:
  AcpToolImpl(AcpRuntime* runtime, std::string workspace, const std::atomic<bool>* cancel)
      : runtime_(runtime), workspace_(std::move(workspace)), cancel_(cancel) {
    definition_.name = "acp";
    definition_.description = AcpToolDescription();
    if (runtime_ != nullptr) {
      std::string names;
      for (const AcpAgent& agent : runtime_->agents()) {
        if (!names.empty()) names += ", ";
        names += agent.name;
      }
      if (!names.empty()) {
        definition_.description += "\n\nConfigured ACP agents: " + names + ".";
      }
    }
    definition_.schema = AcpSchema();
    definition_.execution_mode = agent_core::ToolExecutionMode::kSequential;
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const nlohmann::json& arguments) override {
    const nlohmann::json& input = arguments.is_object() ? arguments : nlohmann::json::object();
    const std::string description = RequireString(input.value("description", nlohmann::json()));
    const std::string prompt = RequireString(input.value("prompt", nlohmann::json()));
    const std::string agent_name = RequireString(input.value("agent_name", nlohmann::json()));

    agent_core::ToolResult result;
    result.tool_name = "acp";
    if (runtime_ == nullptr) {
      result.text = AcpErrorEnvelope(agent_name, "ACP_UNAVAILABLE", "The ACP tool is not configured.");
      result.is_error = true;
      return result;
    }
    if (description.empty()) {
      result.text = AcpErrorEnvelope(agent_name, "", "description is required.");
      result.is_error = true;
      return result;
    }
    if (prompt.empty()) {
      result.text = AcpErrorEnvelope(agent_name, "", "prompt is required.");
      result.is_error = true;
      return result;
    }
    if (agent_name.empty()) {
      result.text = AcpErrorEnvelope("", "AGENT_NAME_REQUIRED", "Agent name is required.");
      result.is_error = true;
      return result;
    }

    std::string error;
    std::string error_code;
    const std::string call_id = runtime_->Start(agent_name, prompt, workspace_, error, &error_code);
    if (call_id.empty()) {
      result.text = AcpErrorEnvelope(agent_name, error_code, error);
      result.is_error = true;
      return result;
    }

    // The call runs in the foreground, stopped when the Turn is cancelled.
    for (;;) {
      if (runtime_->WaitFor(call_id, 50)) break;
      if (cancel_ != nullptr && cancel_->load()) {
        runtime_->Cancel(call_id);
        break;
      }
    }

    const std::optional<AcpCallOutcome> outcome = runtime_->OutcomeOf(call_id);
    if (!outcome) {
      result.text =
          AcpErrorEnvelope(agent_name, "ACP_CALL_LOST", "The ACP call outcome was lost.");
      result.is_error = true;
      return result;
    }
    const std::string report = "run_status: " + std::string(RunStatusName(outcome->status)) + "\n" +
                               "final_text:\n" + outcome->final_text + "\n" +
                               "error_message: " + outcome->error_message;
    if (outcome->status == AcpCallStatus::kCompleted) {
      std::string tag = "<acp_result";
      AppendAttribute(tag, "call_id", call_id);
      AppendAttribute(tag, "agent_name", agent_name);
      AppendAttribute(tag, "session_id", outcome->session_id);
      result.text = tag + ">\n" + report + "\n</acp_result>";
      return result;
    }
    std::string tag = "<acp_error";
    AppendAttribute(tag, "call_id", call_id);
    AppendAttribute(tag, "agent_name", agent_name);
    AppendAttribute(tag, "session_id", outcome->session_id);
    AppendAttribute(tag, "code", outcome->error_code);
    result.text = tag + ">\n" + report + "\n</acp_error>";
    result.is_error = true;
    return result;
  }

 private:
  AcpRuntime* runtime_;
  std::string workspace_;
  const std::atomic<bool>* cancel_;
  agent_core::ToolDefinition definition_;
};

}  // namespace

const char* AcpToolDescription() {
  return R"ACP_TOOL(Send one self-contained prompt to a configured external ACP agent and return its final answer.

Use this tool to delegate a bounded task to another ACP-compatible agent listed under `acpAgents` in config.yaml. Each call launches a fresh agent process, starts a new ACP session in the current workspace, sends the prompt as one text message, waits for the agent's turn to finish, and returns the streamed final text.

The call runs in the foreground. The remote agent uses its own tools and permission policy; permission requests it sends are denied because this tool has no user to prompt.)ACP_TOOL";
}

std::unique_ptr<agent_core::Tool> MakeAcpTool(AcpRuntime* runtime, const std::string& workspace,
                                              const std::atomic<bool>* cancel) {
  return std::unique_ptr<agent_core::Tool>(new AcpToolImpl(runtime, workspace, cancel));
}

}  // namespace mcode::agent_modules::acp_tool
