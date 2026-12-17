#pragma once

// Argument and invocation resolution for `mcode exec`. Mirrors
// packages/tui/src/cli/contract.ts and headless/invocation.ts: one positional
// prompt or --input -, explicit cwd, model/effort, session selection,
// permission policy, timeout, step limit, output format, output schema and
// last-message path.

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent-runtime/model_resolver.h"
#include "local-runtime-v2/turn_service.h"
#include "protocol/local.h"
#include "protocol/runtime.h"
#include "shared/error.h"
#include "tui/headless/output.h"

namespace mcode::tui {

struct RawExecOptions {
  std::optional<std::string> input;
  std::string input_format = "text";
  std::optional<std::string> cwd;
  std::vector<std::string> files;
  std::optional<std::string> model;
  std::optional<std::string> effort;
  std::optional<std::string> mode;
  std::string prompt_mode = "tui";
  std::optional<std::string> session;
  bool continue_session = false;
  std::optional<bool> ptc_enabled;
  std::optional<std::string> config;
  std::string permission = "smart";
  std::optional<std::string> timeout;
  std::optional<std::string> max_steps;
  std::optional<std::string> output_format;
  std::optional<std::string> output_schema;
  std::optional<std::string> output_last_message;
  std::optional<std::string> diagnostics_dir;
  std::optional<std::string> profile;
  std::optional<std::string> system_prompt;
  std::optional<std::string> system_prompt_file;
  std::optional<std::string> append_system_prompt;
  std::optional<std::string> append_system_prompt_file;
  // Session commands (see app::SessionCommand): none of them runs a Turn.
  bool compact = false;
  bool reset_context = false;
  bool check_idle = false;
  std::optional<std::string> idle_timeout;
  std::vector<std::string> prompt_words;
};

struct ResolvedInvocation {
  std::string prompt;
  std::filesystem::path workspace;
  std::filesystem::path data_dir;
  std::optional<std::filesystem::path> config_path;
  std::optional<std::string> session_id;
  bool continue_session = false;
  std::optional<bool> ptc_enabled;
  protocol::PermissionMode permission = protocol::PermissionMode::kSmart;
  protocol::ContextMode context_mode = protocol::ContextMode::kStandard;
  protocol::PromptMode prompt_mode = protocol::PromptMode::kTui;
  std::optional<std::int64_t> timeout_ms;
  int max_steps = 50;
  OutputFormat format = OutputFormat::kText;
  std::optional<nlohmann::json> output_schema;
  std::optional<std::filesystem::path> output_last_message;
  std::optional<std::filesystem::path> diagnostics_dir;
  agent_runtime::ModelReference model;
  std::string effort;
  std::optional<std::string> system_prompt;
  std::string append_system_prompt;
  std::vector<std::filesystem::path> attachments;
  // The Session command this invocation runs; kPrompt runs the Turn.
  app::SessionCommand command = app::SessionCommand::kPrompt;
  std::int64_t idle_timeout_ms = 0;
};

// Parses the flags. Returns a config-category error for invalid input.
bool ParseExecArgs(const std::vector<std::string>& args, RawExecOptions& out,
                   shared::Error& error);

// Reads stdin when `input` is "-", resolves paths and validates enum values.
// `config` is the effective config used to pick the default model.
bool ResolveInvocation(const RawExecOptions& raw, const std::string& stdin_text,
                       const std::string& default_model, ResolvedInvocation& out,
                       shared::Error& error);

}  // namespace mcode::tui
