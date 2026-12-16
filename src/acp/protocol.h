#pragma once

// ACP wire vocabulary: method names, session updates and the mapping from the
// core's tool calls onto ACP tool kinds. Mirrors the constants and projectors
// of packages/tui/src/acp (protocol.ts, updates.ts, interactions.ts) for the
// subset a local, single-client ACP server needs.

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace mcode::acp {

inline constexpr int kProtocolVersion = 1;

namespace method {
inline constexpr const char* kInitialize = "initialize";
inline constexpr const char* kAuthenticate = "authenticate";
inline constexpr const char* kSessionNew = "session/new";
inline constexpr const char* kSessionLoad = "session/load";
inline constexpr const char* kSessionResume = "session/resume";
inline constexpr const char* kSessionList = "session/list";
inline constexpr const char* kSessionClose = "session/close";
inline constexpr const char* kSessionSetMode = "session/set_mode";
inline constexpr const char* kSessionSetModel = "session/set_model";
inline constexpr const char* kSessionSetConfigOption = "session/set_config_option";
inline constexpr const char* kSessionPrompt = "session/prompt";
inline constexpr const char* kSessionCancel = "session/cancel";
inline constexpr const char* kSessionUpdate = "session/update";

inline constexpr const char* kRequestPermission = "session/request_permission";
inline constexpr const char* kReadTextFile = "fs/read_text_file";
inline constexpr const char* kWriteTextFile = "fs/write_text_file";
}  // namespace method

// ACP tool kinds (packages/tui/src/acp/updates.ts, tuiAcpToolKind).
std::string ToolKind(const std::string& tool_name);

// `status` for tool_call / tool_call_update from a completed core tool result.
const char* ToolStatus(bool is_error);

// Decodes `prompt` content blocks into one prompt string. Only text blocks are
// supported; image/audio parts are reported in `unsupported`.
std::string DecodePrompt(const nlohmann::json& blocks, std::vector<std::string>& unsupported);

// PromptResponse.stopReason values.
const char* StopReasonEndTurn();
const char* StopReasonCancelled();
const char* StopReasonMaxTurnRequests();
const char* StopReasonRefusal();

nlohmann::json TextContent(const std::string& text);
nlohmann::json MessageChunk(const std::string& text);
nlohmann::json ThoughtChunk(const std::string& text);

nlohmann::json ToolCallStart(const std::string& tool_call_id, const std::string& tool_name,
                             const nlohmann::json& input);
nlohmann::json ToolCallUpdate(const std::string& tool_call_id, const std::string& tool_name,
                              const std::string& output, bool is_error);
nlohmann::json PermissionRequestParams(const std::string& session_id,
                                       const std::string& tool_call_id,
                                       const std::string& tool_name,
                                       const std::string& tool_description,
                                       const nlohmann::json& input,
                                       bool allow_always_supported);
nlohmann::json CurrentModeUpdate(const std::string& mode_id);

}  // namespace mcode::acp
