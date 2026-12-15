#include "agent-extension/source_reference_utils.h"

#include "shared/strings.h"

namespace mcode::agent_extension {

const nlohmann::json* ReadRecord(const nlohmann::json& value) {
  return value.is_object() ? &value : nullptr;
}

std::optional<std::string> ReadNonEmptyString(const nlohmann::json& value) {
  if (!value.is_string()) return std::nullopt;
  const std::string text = shared::Trim(value.get<std::string>());
  if (text.empty()) return std::nullopt;
  return text;
}

std::optional<std::string> SafeHttpUrl(const std::string& value) {
  if (value.rfind("http://", 0) != 0 && value.rfind("https://", 0) != 0) return std::nullopt;
  if (value.size() <= 8) return std::nullopt;
  return value;
}

std::string EscapeMarkdownLabel(const std::string& value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    if (c == '\\' || c == '[' || c == ']') out.push_back('\\');
    out.push_back(c);
  }
  return out;
}

std::optional<std::string> InvokedToolName(const nlohmann::json& args) {
  if (!args.is_object()) return std::nullopt;
  for (const char* key : {"tool", "tool_name", "toolName"}) {
    if (!args.contains(key)) continue;
    if (std::optional<std::string> value = ReadNonEmptyString(args[key])) return value;
  }
  return std::nullopt;
}

std::string NormalizeToolName(const std::string& value) {
  const std::string trimmed = shared::ToLower(shared::Trim(value));
  std::string out;
  out.reserve(trimmed.size());
  bool last_separator = false;
  for (char c : trimmed) {
    if (c == ' ' || c == '-' || c == '\t') {
      if (!last_separator) out.push_back('_');
      last_separator = true;
      continue;
    }
    out.push_back(c);
    last_separator = false;
  }
  return out;
}

std::optional<McpToolName> ParseMcpToolName(const std::string& value) {
  const std::string trimmed = shared::Trim(value);
  const std::string prefix = "mcp__";
  if (trimmed.rfind(prefix, 0) != 0) return std::nullopt;
  const std::size_t split = trimmed.find("__", prefix.size());
  if (split == std::string::npos) return std::nullopt;
  const std::string server = shared::Trim(trimmed.substr(prefix.size(), split - prefix.size()));
  const std::string tool = shared::Trim(trimmed.substr(split + 2));
  if (server.empty() || tool.empty()) return std::nullopt;
  return McpToolName{server, tool};
}

std::string Base64Url(const std::string& value) {
  static const char* kAlphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  int buffer = 0;
  int bits = 0;
  for (unsigned char c : value) {
    buffer = (buffer << 8) | c;
    bits += 8;
    while (bits >= 6) {
      bits -= 6;
      out.push_back(kAlphabet[(buffer >> bits) & 0x3F]);
    }
  }
  if (bits > 0) out.push_back(kAlphabet[(buffer << (6 - bits)) & 0x3F]);
  return out;
}

}  // namespace mcode::agent_extension
