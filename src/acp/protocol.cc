#include "acp/protocol.h"

namespace mcode::acp {

std::string ToolKind(const std::string& tool_name) {
  if (tool_name == "read") return "read";
  if (tool_name == "write" || tool_name == "edit" || tool_name == "apply_patch") return "edit";
  if (tool_name == "bash") return "execute";
  if (tool_name == "glob" || tool_name == "grep" || tool_name == "list") return "search";
  if (tool_name.rfind("mcp__", 0) == 0) return "other";
  return "other";
}

const char* ToolStatus(bool is_error) { return is_error ? "failed" : "completed"; }

std::string DecodePrompt(const nlohmann::json& blocks, std::vector<std::string>& unsupported) {
  unsupported.clear();
  if (blocks.is_string()) return blocks.get<std::string>();
  if (!blocks.is_array()) return "";
  std::string text;
  for (const nlohmann::json& block : blocks) {
    if (!block.is_object()) continue;
    const std::string type = block.value("type", std::string());
    if (type == "text") {
      const std::string part = block.value("text", std::string());
      if (!text.empty() && !part.empty()) text += "\n\n";
      text += part;
      continue;
    }
    if (type == "resource_link") {
      const std::string uri = block.value("uri", std::string());
      if (!text.empty()) text += "\n\n";
      text += "[resource] " + uri;
      continue;
    }
    unsupported.push_back(type.empty() ? "unknown" : type);
  }
  return text;
}

const char* StopReasonEndTurn() { return "end_turn"; }
const char* StopReasonCancelled() { return "cancelled"; }
const char* StopReasonMaxTurnRequests() { return "max_turn_requests"; }
const char* StopReasonRefusal() { return "refusal"; }

nlohmann::json TextContent(const std::string& text) {
  return nlohmann::json{{"type", "text"}, {"text", text}};
}

nlohmann::json MessageChunk(const std::string& text) {
  return nlohmann::json{{"sessionUpdate", "agent_message_chunk"}, {"content", TextContent(text)}};
}

nlohmann::json ThoughtChunk(const std::string& text) {
  return nlohmann::json{{"sessionUpdate", "agent_thought_chunk"}, {"content", TextContent(text)}};
}

nlohmann::json ToolCallStart(const std::string& tool_call_id, const std::string& tool_name,
                             const nlohmann::json& input) {
  return nlohmann::json{{"sessionUpdate", "tool_call"},
                        {"toolCallId", tool_call_id},
                        {"title", tool_name},
                        {"name", tool_name},
                        {"kind", ToolKind(tool_name)},
                        {"status", "in_progress"},
                        {"rawInput", input}};
}

nlohmann::json ToolCallUpdate(const std::string& tool_call_id, const std::string& tool_name,
                              const std::string& output, bool is_error) {
  nlohmann::json update{{"sessionUpdate", "tool_call_update"},
                        {"toolCallId", tool_call_id},
                        {"status", ToolStatus(is_error)},
                        {"content", nlohmann::json::array({nlohmann::json{
                                        {"type", "content"},
                                        {"content", TextContent(output)}}})}};
  if (is_error) update["rawOutput"] = nlohmann::json{{"error", output}};
  else update["rawOutput"] = nlohmann::json{{"name", tool_name}, {"text", output}};
  return update;
}

nlohmann::json CurrentModeUpdate(const std::string& mode_id) {
  return nlohmann::json{{"sessionUpdate", "current_mode_update"}, {"currentModeId", mode_id}};
}

}  // namespace mcode::acp
