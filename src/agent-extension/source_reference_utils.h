#pragma once

// Small helpers shared by the source-reference adapters. Mirrors
// packages/agent-extension/src/source-reference-utils.ts.

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace mcode::agent_extension {

const nlohmann::json* ReadRecord(const nlohmann::json& value);
std::optional<std::string> ReadNonEmptyString(const nlohmann::json& value);
std::optional<std::string> SafeHttpUrl(const std::string& value);
std::string EscapeMarkdownLabel(const std::string& value);
std::optional<std::string> InvokedToolName(const nlohmann::json& args);
std::string NormalizeToolName(const std::string& value);

struct McpToolName {
  std::string server;
  std::string tool;
};
std::optional<McpToolName> ParseMcpToolName(const std::string& value);

// base64url without padding, as the reference builds opaque source ids.
std::string Base64Url(const std::string& value);

}  // namespace mcode::agent_extension
