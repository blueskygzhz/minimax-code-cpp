#pragma once

// Minimal stdio MCP client: one child process speaking newline-delimited
// JSON-RPC 2.0 on stdin/stdout. Mirrors the stdio transport of
// packages/agent-modules/mcp/src/runtime/transport for the headless subset:
// initialize, tools/list and tools/call.

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace mcode::agent_modules::mcp {

struct ToolDefinition {
  std::string name;         // original tool name from the server
  std::string description;
  nlohmann::json input_schema;  // JSON Schema object
};

struct ServerConfig {
  std::string name;
  std::string command;
  std::vector<std::string> args;
  std::map<std::string, std::string> env;
  std::string cwd;
  int timeout_ms = 30000;
};

class StdioClient {
 public:
  StdioClient() = default;
  ~StdioClient();

  StdioClient(const StdioClient&) = delete;
  StdioClient& operator=(const StdioClient&) = delete;

  bool Start(const ServerConfig& config, std::string& error);
  bool Initialize(std::string& error);
  bool ListTools(std::vector<ToolDefinition>& out, std::string& error);
  bool CallTool(const std::string& name, const nlohmann::json& arguments,
                nlohmann::json& result, std::string& error);

  bool running() const { return pid_ > 0; }
  const std::string& server_name() const { return server_name_; }

 private:
  bool Request(const std::string& method, const nlohmann::json& params, nlohmann::json& result,
               std::string& error);
  bool Send(const nlohmann::json& message, std::string& error);
  bool Receive(nlohmann::json& message, std::string& error);

  std::string server_name_;
  std::int64_t pid_ = 0;
  int to_child_ = -1;
  int from_child_ = -1;
  int next_id_ = 1;
  int timeout_ms_ = 30000;
  std::string buffer_;
};

}  // namespace mcode::agent_modules::mcp
