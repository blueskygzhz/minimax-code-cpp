#include "agent-modules/mcp/tool.h"

namespace mcode::agent_modules::mcp {

namespace {

void AppendText(std::string& out, const std::string& text) {
  if (!out.empty()) out += "\n";
  out += text;
}

}  // namespace

std::string RenderResult(const nlohmann::json& result) {
  if (!result.is_object()) return "(no output)";
  std::string text;
  if (result.contains("content") && result["content"].is_array()) {
    for (const nlohmann::json& block : result["content"]) {
      if (!block.is_object()) continue;
      const std::string type = block.value("type", std::string());
      if (type == "text" && block.contains("text") && block["text"].is_string()) {
        AppendText(text, block["text"].get<std::string>());
      } else if (type == "image") {
        AppendText(text, "[image content omitted]");
      } else {
        AppendText(text, block.dump());
      }
    }
  }
  if (result.contains("structuredContent") && !result.contains("content")) {
    AppendText(text, result["structuredContent"].dump(2));
  }
  if (text.empty()) {
    AppendText(text, result.value("isError", false) ? "(no output)" : "(no output)");
  }
  return text;
}

ServerTool::ServerTool(std::shared_ptr<StdioClient> client, std::string runtime_name,
                       ToolDefinition definition, const std::atomic<bool>* cancel)
    : client_(std::move(client)),
      runtime_name_(std::move(runtime_name)),
      server_tool_(std::move(definition)),
      cancel_(cancel) {
  projected_.name = runtime_name_;
  projected_.description = server_tool_.description;
  projected_.schema = server_tool_.input_schema.is_object() ? server_tool_.input_schema
                                                           : nlohmann::json{{"type", "object"}};
  projected_.execution_mode = agent_core::ToolExecutionMode::kSequential;
}

agent_core::ToolResult ServerTool::Execute(const nlohmann::json& arguments) {
  if (!client_) return {projected_.name, "The MCP server is not running.", true};
  nlohmann::json result;
  std::string error;
  if (!client_->CallTool(server_tool_.name, arguments, result, error, cancel_)) {
    if (error == kCancelledError) return {projected_.name, "MCP call cancelled.", true};
    return {projected_.name, "MCP call failed: " + error, true};
  }
  const bool is_error = result.is_object() && result.value("isError", false);
  return {projected_.name, RenderResult(result), is_error};
}

}  // namespace mcode::agent_modules::mcp
