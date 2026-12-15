#pragma once

// System prompt assembly for one Run: identity for the selected prompt mode,
// workspace/date/model environment, global and project instructions (AGENTS.md
// or CLAUDE.md) and the launch-scoped replacements/appends of
// --system-prompt / --append-system-prompt.

#include <filesystem>
#include <optional>
#include <string>

#include "protocol/local.h"

namespace mcode::agent_core {

struct SystemPromptOptions {
  protocol::PromptMode mode = protocol::PromptMode::kTui;
  std::filesystem::path workspace;
  std::optional<std::filesystem::path> project_root;
  std::filesystem::path data_dir;
  std::string model_reference;  // "provider/model"
  std::optional<std::string> replace;  // replaces the identity prompt
  std::string append;                  // appended after the identity prompt
  std::string additional_context;      // e.g. hook-provided context
};

std::string BuildSystemPrompt(const SystemPromptOptions& options);

// Base identity prompt for a prompt mode.
std::string IdentityPrompt(protocol::PromptMode mode);

}  // namespace mcode::agent_core
