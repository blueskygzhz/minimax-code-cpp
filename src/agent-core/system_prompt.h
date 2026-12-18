#pragma once

// System prompt assembly for one Run: identity for the selected prompt mode,
// workspace/date/model environment, global and project instructions (AGENTS.md
// or CLAUDE.md) and the launch-scoped replacements/appends of
// --system-prompt / --append-system-prompt.

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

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
  // The PTC section of this Turn (RenderPtcSection); empty when PTC is off. Placed after the
  // identity prompt, and the identity then no longer names the tools PTC hides.
  std::string ptc_section;
  // The Session has an archived pre-image of a compaction: the history section tells the model
  // that `history_search` retrieves it. Off when the Session has no archive.
  bool history_search = false;
};

std::string BuildSystemPrompt(const SystemPromptOptions& options);

// Base identity prompt for a prompt mode. `ptc` drops the sentence that names file tools,
// since PTC hides them behind run_code.
std::string IdentityPrompt(protocol::PromptMode mode, bool ptc = false);

// The PTC section (upstream _v2/PTC_TOOL_CALLS.md.hbs) for the run_code children of this Turn.
// Only the built-in tools among `child_tool_names` are named, as the upstream template does.
std::string RenderPtcSection(const std::vector<std::string>& child_tool_names);

}  // namespace mcode::agent_core
