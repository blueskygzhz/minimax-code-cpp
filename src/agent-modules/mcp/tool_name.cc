#include "agent-modules/mcp/tool_name.h"

#include <algorithm>
#include <stdexcept>

namespace mcode::agent_modules::mcp {

namespace {

bool IsAsciiAlnum(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool HasControlCharacter(const std::string& value) {
  for (unsigned char c : value) {
    if (c < 0x20 || c == 0x7f) return true;
  }
  return false;
}

bool HasReadableCharacter(const std::string& value) {
  for (char c : value) {
    if (IsAsciiAlnum(c)) return true;
  }
  return false;
}

}  // namespace

std::string NormalizeNameSegment(const std::string& value, const char* kind) {
  if (value.empty() || HasControlCharacter(value)) {
    throw std::invalid_argument(std::string("Invalid MCP ") + kind + " name");
  }
  std::string segment;
  bool last_underscore = false;
  for (char c : value) {
    const bool allowed = IsAsciiAlnum(c) || c == '_' || c == '-';
    if (!allowed) {
      if (!last_underscore) segment.push_back('_');
      last_underscore = true;
      continue;
    }
    segment.push_back(c);
    last_underscore = false;
  }
  while (!segment.empty() && segment.front() == '_') segment.erase(segment.begin());
  while (!segment.empty() && segment.back() == '_') segment.pop_back();
  if (!HasReadableCharacter(segment)) return kind;
  return segment;
}

std::string ShortenNameSegment(const std::string& segment, std::size_t max, const char* kind) {
  if (max < 1) {
    throw std::invalid_argument(std::string("MCP ") + kind +
                                " name has no room for a readable prefix");
  }
  std::string prefix = segment.substr(0, max);
  while (!prefix.empty() && prefix.back() == '_') prefix.pop_back();
  if (!HasReadableCharacter(prefix)) {
    const std::string fallback(kind);
    prefix = fallback.substr(0, std::min(max, fallback.size()));
  }
  return prefix;
}

std::string BuildServerName(const std::string& server_name) {
  return "mcp__" + ShortenNameSegment(NormalizeNameSegment(server_name, "server"),
                                      kServerSegmentMaxLength, "server");
}

std::string BuildToolName(const std::string& server_name, const std::string& tool_name) {
  const std::string server = BuildServerName(server_name);
  const std::size_t room = kToolNameMaxLength - server.size() - 2;
  return server + "__" + ShortenNameSegment(NormalizeNameSegment(tool_name, "tool"), room, "tool");
}

}  // namespace mcode::agent_modules::mcp
