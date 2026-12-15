#include "agent-core/system_prompt.h"

#include <ctime>
#include <fstream>
#include <sstream>

#include "shared/strings.h"

namespace mcode::agent_core {
namespace fs = std::filesystem;
namespace {

std::string Today() {
  std::time_t now = std::time(nullptr);
  std::tm local{};
  localtime_r(&now, &local);
  char buffer[32];
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%d", &local);
  return buffer;
}

std::optional<std::string> ReadProjectInstructions(const fs::path& workspace) {
  for (const char* name : {"AGENTS.md", "CLAUDE.md"}) {
    fs::path path = workspace / name;
    std::ifstream in(path, std::ios::binary);
    if (!in) continue;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    std::string text = buffer.str();
    if (shared::Trim(text).empty()) continue;
    return std::string("Project instructions from ") + name + ":\n\n" + text;
  }
  return std::nullopt;
}

}  // namespace

std::string IdentityPrompt(protocol::PromptMode mode) {
  if (mode == protocol::PromptMode::kWork) {
    return "You are MiniMax Code, an AI assistant that helps users with knowledge work: "
           "research, documents, analysis and planning. Be concise and accurate. Use the tools "
           "to inspect the workspace before relying on assumptions about its contents.";
  }
  return "You are MiniMax Code, an expert coding assistant. You help users with coding tasks "
         "by reading files, editing code, and running commands in the workspace. Be concise. "
         "Use `read`, `grep`, and `glob` to inspect the project before changing it, and prefer "
         "the dedicated file tools over shell commands for file operations.";
}

std::string BuildSystemPrompt(const SystemPromptOptions& options) {
  std::string prompt = options.replace ? *options.replace : IdentityPrompt(options.mode);
  if (!options.append.empty()) {
    if (!prompt.empty()) prompt += "\n\n";
    prompt += options.append;
  }

  std::string environment = "# Environment\n";
  environment += "- Workspace: " + options.workspace.string() + "\n";
  const char* platform =
#if defined(__APPLE__)
      "darwin";
#elif defined(_WIN32)
      "windows";
#else
      "linux";
#endif
  environment += std::string("- Platform: ") + platform + "\n";
  environment += "- Today: " + Today() + "\n";
  if (!options.model_reference.empty()) {
    environment += "- Model: " + options.model_reference + "\n";
  }

  if (!prompt.empty()) prompt += "\n\n";
  prompt += environment;

  if (auto instructions = ReadProjectInstructions(options.workspace)) {
    prompt += "\n\n" + *instructions;
  }
  if (!options.additional_context.empty()) {
    prompt += "\n\n" + options.additional_context;
  }
  return prompt;
}

}  // namespace mcode::agent_core
