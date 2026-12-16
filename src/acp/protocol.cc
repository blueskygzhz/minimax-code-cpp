#include "acp/protocol.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <set>

namespace mcode::acp {
namespace {

bool IsAcpAbsolutePath(const std::string& value) {
  const std::filesystem::path path(value);
  if (value.empty()) return false;
  if (path.is_absolute()) return true;
  // Match the TUI's win32.isAbsolute check when the ACP server runs on POSIX.
  return value.size() >= 3 && std::isalpha(static_cast<unsigned char>(value[0])) &&
         value[1] == ':' && (value[2] == '/' || value[2] == '\\');
}

nlohmann::json PermissionLocations(const nlohmann::json& input) {
  if (!input.is_object()) return nlohmann::json();
  std::set<std::string> seen;
  std::vector<std::string> paths;
  for (const char* key : {"path", "filePath", "file_path"}) {
    const nlohmann::json& value = input.value(key, nlohmann::json());
    if (value.is_string()) {
      const std::string path = value.get<std::string>();
      if (IsAcpAbsolutePath(path) && seen.insert(path).second) paths.push_back(path);
    }
  }
  if (paths.empty()) return nlohmann::json();
  nlohmann::json locations = nlohmann::json::array();
  for (const std::string& path : paths) locations.push_back(nlohmann::json{{"path", path}});
  return locations;
}

}  // namespace

std::string ToolKind(const std::string& tool_name) {
  std::string normalized = tool_name;
  std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  if (normalized.find("read") != std::string::npos ||
      normalized.find("view") != std::string::npos) {
    return "read";
  }
  if (normalized.find("edit") != std::string::npos ||
      normalized.find("write") != std::string::npos ||
      normalized.find("patch") != std::string::npos) {
    return "edit";
  }
  if (normalized.find("delete") != std::string::npos ||
      normalized.find("remove") != std::string::npos) {
    return "delete";
  }
  if (normalized.find("move") != std::string::npos ||
      normalized.find("rename") != std::string::npos) {
    return "move";
  }
  if (normalized.find("search") != std::string::npos ||
      normalized.find("find") != std::string::npos ||
      normalized.find("grep") != std::string::npos) {
    return "search";
  }
  if (normalized.find("fetch") != std::string::npos ||
      normalized.find("http") != std::string::npos ||
      normalized.find("web") != std::string::npos) {
    return "fetch";
  }
  if (normalized.find("think") != std::string::npos ||
      normalized.find("plan") != std::string::npos) {
    return "think";
  }
  if (normalized.find("shell") != std::string::npos ||
      normalized.find("bash") != std::string::npos ||
      normalized.find("terminal") != std::string::npos ||
      normalized.find("exec") != std::string::npos ||
      normalized.find("command") != std::string::npos) {
    return "execute";
  }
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

nlohmann::json PermissionRequestParams(const std::string& session_id,
                                       const std::string& tool_call_id,
                                       const std::string& tool_name,
                                       const std::string& tool_description,
                                       const nlohmann::json& input,
                                       bool allow_always_supported) {
  nlohmann::json tool_call{{"toolCallId", tool_call_id},
                           {"title", tool_description.empty() ? tool_name : tool_description},
                           {"kind", ToolKind(tool_name)},
                           {"status", "pending"},
                           {"rawInput", input}};
  if (!tool_name.empty()) tool_call["name"] = tool_name;
  const nlohmann::json locations = PermissionLocations(input);
  if (!locations.is_null()) tool_call["locations"] = locations;

  nlohmann::json options = nlohmann::json::array(
      {nlohmann::json{{"optionId", "allow-once"},
                      {"name", "Allow once"},
                      {"kind", "allow_once"}}});
  if (allow_always_supported) {
    options.push_back(nlohmann::json{{"optionId", "allow-always"},
                                     {"name", "Always allow"},
                                     {"kind", "allow_always"}});
  }
  options.push_back(nlohmann::json{{"optionId", "deny"},
                                   {"name", "Deny"},
                                   {"kind", "reject_once"}});
  return nlohmann::json{{"sessionId", session_id}, {"toolCall", tool_call}, {"options", options}};
}

nlohmann::json CurrentModeUpdate(const std::string& mode_id) {
  return nlohmann::json{{"sessionUpdate", "current_mode_update"}, {"currentModeId", mode_id}};
}

}  // namespace mcode::acp
