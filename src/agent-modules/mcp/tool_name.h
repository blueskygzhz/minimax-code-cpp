#pragma once

// Model-facing MCP tool names. Mirrors
// packages/agent-modules/mcp/src/runtime/tool-name.ts: `mcp__<server>__<tool>`
// with non-alphanumerics collapsed and the total kept within 80 characters.

#include <string>

namespace mcode::agent_modules::mcp {

inline constexpr std::size_t kToolNameMaxLength = 80;
inline constexpr std::size_t kServerSegmentMaxLength = 48;

// Throws std::invalid_argument for an empty or control-character name.
std::string NormalizeNameSegment(const std::string& value, const char* kind);

std::string ShortenNameSegment(const std::string& segment, std::size_t max, const char* kind);

std::string BuildToolName(const std::string& server_name, const std::string& tool_name);
std::string BuildServerName(const std::string& server_name);

}  // namespace mcode::agent_modules::mcp
