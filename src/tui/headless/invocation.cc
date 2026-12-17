#include "tui/headless/invocation.h"

#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>

#include "config/data_dir.h"
#include "shared/strings.h"

namespace mcode::tui {
namespace fs = std::filesystem;
namespace {

shared::Error InvocationError(std::string message) {
  return shared::Error{shared::ErrorCategory::kConfig, "INVALID_ARGUMENT", std::move(message),
                       false};
}

shared::Error InvalidProfileError(const std::string& source, const std::string& reason) {
  return shared::ConfigError("INVALID_PROFILE", "invalid " + source + ": " + reason);
}

bool ReadFile(const fs::path& path, std::string& out, std::string& error) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    error = "cannot read " + path.string();
    return false;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  out = buffer.str();
  return true;
}

bool ParsePositiveInteger(const std::string& text, int& out) {
  const std::string value = shared::Trim(text);
  if (value.empty()) return false;

  int parsed = 0;
  for (char c : value) {
    if (c < '0' || c > '9') return false;
    const int digit = c - '0';
    if (parsed > (std::numeric_limits<int>::max() - digit) / 10) return false;
    parsed = parsed * 10 + digit;
  }
  if (parsed < 1) return false;
  out = parsed;
  return true;
}

}  // namespace

bool ParseExecArgs(const std::vector<std::string>& args, RawExecOptions& out,
                   shared::Error& error) {
  for (std::size_t i = 0; i < args.size(); ++i) {
    std::string arg = args[i];
    std::optional<std::string> inline_value;
    if (shared::StartsWith(arg, "--")) {
      const std::size_t eq = arg.find('=');
      if (eq != std::string::npos) {
        inline_value = arg.substr(eq + 1);
        arg = arg.substr(0, eq);
      }
    }

    auto take_value = [&](std::string& value) -> bool {
      if (inline_value) {
        value = *inline_value;
        return true;
      }
      if (i + 1 >= args.size()) {
        error = InvocationError(arg + " requires a value");
        return false;
      }
      value = args[++i];
      return true;
    };

    std::string value;
    if (arg == "--input") {
      if (!take_value(value)) return false;
      if (value != "-") {
        error = InvocationError("--input currently accepts only \"-\".");
        return false;
      }
      out.input = value;
    } else if (arg == "--input-format") {
      if (!take_value(value)) return false;
      if (value != "text" && value != "json") {
        error = InvocationError("--input-format must be text or json.");
        return false;
      }
      out.input_format = value;
    } else if (arg == "--cwd") {
      if (!take_value(value)) return false;
      out.cwd = value;
    } else if (arg == "--file") {
      if (!take_value(value)) return false;
      out.files.push_back(value);
    } else if (arg == "--model") {
      if (!take_value(value)) return false;
      out.model = value;
    } else if (arg == "--effort") {
      if (!take_value(value)) return false;
      out.effort = value;
    } else if (arg == "--mode") {
      if (!take_value(value)) return false;
      out.mode = value;
    } else if (arg == "--prompt-mode") {
      if (!take_value(value)) return false;
      out.prompt_mode = value;
    } else if (arg == "--session") {
      if (!take_value(value)) return false;
      out.session = value;
    } else if (arg == "--continue") {
      out.continue_session = true;
    } else if (arg == "--ptc" || arg == "--no-ptc") {
      if (inline_value) {
        error = InvocationError(arg + " does not take a value.");
        return false;
      }
      out.ptc_enabled = arg == "--ptc";
    } else if (arg == "--config") {
      if (!take_value(value)) return false;
      out.config = value;
    } else if (arg == "--permission") {
      if (!take_value(value)) return false;
      out.permission = value;
    } else if (arg == "--timeout") {
      if (!take_value(value)) return false;
      out.timeout = value;
    } else if (arg == "--max-steps") {
      if (!take_value(value)) return false;
      out.max_steps = value;
    } else if (arg == "--output-format") {
      if (!take_value(value)) return false;
      out.output_format = value;
    } else if (arg == "--output-schema") {
      if (!take_value(value)) return false;
      out.output_schema = value;
    } else if (arg == "-o" || arg == "--output-last-message") {
      if (!take_value(value)) return false;
      out.output_last_message = value;
    } else if (arg == "--diagnostics-dir") {
      if (!take_value(value)) return false;
      out.diagnostics_dir = value;
    } else if (arg == "--profile") {
      if (!take_value(value)) return false;
      std::string profile_error;
      if (!config::ValidateProfileName(value, profile_error)) {
        error = InvalidProfileError("--profile", profile_error);
        return false;
      }
      out.profile = value;
    } else if (arg == "--system-prompt") {
      if (!take_value(value)) return false;
      out.system_prompt = value;
    } else if (arg == "--system-prompt-file") {
      if (!take_value(value)) return false;
      out.system_prompt_file = value;
    } else if (arg == "--append-system-prompt") {
      if (!take_value(value)) return false;
      out.append_system_prompt = value;
    } else if (arg == "--append-system-prompt-file") {
      if (!take_value(value)) return false;
      out.append_system_prompt_file = value;
    } else if (arg == "--compact") {
      out.compact = true;
    } else if (arg == "--reset-context") {
      out.reset_context = true;
    } else if (arg == "--check-idle") {
      out.check_idle = true;
    } else if (arg == "--idle-timeout") {
      if (!take_value(value)) return false;
      out.idle_timeout = value;
    } else if (arg == "-h" || arg == "--help") {
      error = shared::Error{shared::ErrorCategory::kInternal, "HELP", "", false};
      return false;
    } else if (shared::StartsWith(arg, "--")) {
      error = InvocationError("unknown option " + arg);
      return false;
    } else {
      out.prompt_words.push_back(args[i]);
    }
  }
  return true;
}

bool ResolveInvocation(const RawExecOptions& raw, const std::string& stdin_text,
                       const std::string& default_model, ResolvedInvocation& out,
                       shared::Error& error) {
  // Validate the selected profile before workspace canonicalization or any file
  // access. An explicit --profile takes precedence over MINIMAX_PROFILE,
  // matching the TUI resolver.
  std::string profile_error;
  if (raw.profile) {
    if (!config::ValidateProfileName(*raw.profile, profile_error)) {
      error = InvalidProfileError("--profile", profile_error);
      return false;
    }
  } else {
    const char* explicit_data_dir = std::getenv("MINIMAX_DATA_DIR");
    if (explicit_data_dir == nullptr || *explicit_data_dir == '\0') {
      const char* env_profile = std::getenv("MINIMAX_PROFILE");
      if (env_profile != nullptr && *env_profile != '\0' &&
          !config::ValidateProfileName(env_profile, profile_error)) {
        error = InvalidProfileError("MINIMAX_PROFILE", profile_error);
        return false;
      }
    }
  }

  // --- workspace ------------------------------------------------------------
  std::error_code ec;
  fs::path workspace;
  if (raw.cwd) {
    std::string cwd = shared::Trim(*raw.cwd);
    if (cwd.empty()) {
      error = InvocationError("Path value cannot be empty.");
      return false;
    }
    if (cwd == "~" || shared::StartsWith(cwd, "~/") || shared::StartsWith(cwd, "~\\")) {
      if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        workspace = cwd == "~" ? fs::path(home) : fs::path(home) / cwd.substr(2);
      } else {
        workspace = fs::path(cwd);
      }
    } else {
      workspace = fs::path(cwd);
    }
  } else {
    workspace = fs::current_path(ec);
  }
  if (ec) {
    error = InvocationError("--cwd is invalid: " + ec.message());
    return false;
  }
  out.workspace = fs::canonical(workspace, ec);
  if (ec) {
    error = InvocationError("--cwd is invalid: " + ec.message());
    return false;
  }
  const fs::file_status workspace_status = fs::status(out.workspace, ec);
  if (ec) {
    error = InvocationError("--cwd is invalid: " + ec.message());
    return false;
  }
  if (!fs::is_directory(workspace_status)) {
    error = InvocationError("--cwd must reference a directory.");
    return false;
  }

  // --- prompt ---------------------------------------------------------------
  if (raw.prompt_words.size() > 1) {
    error = InvocationError("too many arguments: quote the prompt as one argument.");
    return false;
  }
  std::string prompt;
  if (raw.input && raw.prompt_words.size() == 1) {
    error = InvocationError("The prompt argument and --input cannot be combined.");
    return false;
  }
  if (raw.input) {
    prompt = stdin_text;
  } else if (!raw.prompt_words.empty()) {
    prompt = raw.prompt_words.front();
  }
  if (raw.input_format == "json" && !prompt.empty()) {
    nlohmann::json parsed = nlohmann::json::parse(prompt, nullptr, false);
    if (parsed.is_discarded()) {
      error = InvocationError("--input-format json requires valid JSON.");
      return false;
    }
    if (parsed.is_string()) {
      prompt = parsed.get<std::string>();
    } else if (parsed.is_object() && parsed.contains("prompt") &&
               parsed["prompt"].is_string()) {
      prompt = parsed["prompt"].get<std::string>();
    } else {
      error = InvocationError(
          "--input-format json accepts a JSON string or an object with string prompt.");
      return false;
    }
  }
  if (shared::Trim(prompt).empty() && raw.files.empty() && !raw.compact && !raw.reset_context &&
      !raw.check_idle) {
    error = InvocationError("A prompt, --input -, or at least one --file is required.");
    return false;
  }

  // --- enums ----------------------------------------------------------------
  if (!protocol::ParsePermissionMode(raw.permission, out.permission)) {
    error = InvocationError("--permission must be smart, full, or off (ask requires TUI/ACP).");
    return false;
  }
  if (raw.mode && !protocol::ParseContextMode(*raw.mode, out.context_mode)) {
    error = InvocationError("--mode must be standard or lightweight.");
    return false;
  }
  if (!protocol::ParsePromptMode(raw.prompt_mode, out.prompt_mode)) {
    error = InvocationError("--prompt-mode must be tui, coding, or work.");
    return false;
  }
  if (raw.output_format) {
    if (!ParseOutputFormat(*raw.output_format, out.format)) {
      error = InvocationError("--output-format must be text, json, or stream-json.");
      return false;
    }
  }
  if (raw.session && raw.continue_session) {
    error = InvocationError("--session and --continue cannot be combined.");
    return false;
  }
  if (raw.mode && out.context_mode == protocol::ContextMode::kLightweight &&
      (raw.session || raw.continue_session)) {
    error = InvocationError("--mode lightweight requires a new Session.");
    return false;
  }

  // --- timeout / max steps --------------------------------------------------
  if (raw.timeout) {
    std::int64_t timeout_ms = 0;
    if (!shared::ParseDurationMs(*raw.timeout, timeout_ms)) {
      error = InvocationError("--timeout must be a positive duration such as 30s or 2m.");
      return false;
    }
    out.timeout_ms = timeout_ms;
  }
  if (raw.max_steps) {
    int steps = 0;
    if (!ParsePositiveInteger(*raw.max_steps, steps)) {
      error = InvocationError("--max-steps must be a positive integer.");
      return false;
    }
    out.max_steps = steps;
  }

  // --- model / effort -------------------------------------------------------
  std::string model_text = raw.model.value_or(default_model);
  if (!raw.model && model_text.find('/') == std::string::npos) {
    // A bare default (config or MINIMAX_MODEL) means the built-in MiniMax
    // provider; an explicit --model keeps the strict provider/model syntax.
    model_text = "minimax/" + model_text;
  }
  if (!agent_runtime::ParseModelReference(model_text, out.model, error.message)) {
    error.category = shared::ErrorCategory::kConfig;
    error.code = "INVALID_MODEL";
    return false;
  }
  out.effort = raw.effort.value_or("");

  // --- system prompt --------------------------------------------------------
  if (raw.system_prompt && raw.system_prompt_file) {
    error = InvocationError("--system-prompt and --system-prompt-file cannot be combined.");
    return false;
  }
  if (raw.append_system_prompt && raw.append_system_prompt_file) {
    error = InvocationError(
        "--append-system-prompt and --append-system-prompt-file cannot be combined.");
    return false;
  }
  auto read_prompt_file = [&](const std::string& path, std::optional<std::string>& out_value) {
    std::string text;
    std::string read_error;
    if (!ReadFile(path, text, read_error)) {
      error = InvocationError(read_error);
      return false;
    }
    out_value = text;
    return true;
  };
  if (raw.system_prompt) out.system_prompt = *raw.system_prompt;
  if (raw.system_prompt_file &&
      !read_prompt_file(*raw.system_prompt_file, out.system_prompt)) {
    return false;
  }
  if (raw.append_system_prompt) out.append_system_prompt = *raw.append_system_prompt;
  if (raw.append_system_prompt_file) {
    std::optional<std::string> text;
    if (!read_prompt_file(*raw.append_system_prompt_file, text)) return false;
    out.append_system_prompt = *text;
  }

  // --- attachments ----------------------------------------------------------
  for (const std::string& file : raw.files) {
    fs::path path = fs::path(file).is_absolute() ? fs::path(file) : out.workspace / file;
    std::string content;
    std::string read_error;
    if (!ReadFile(path, content, read_error)) {
      error = InvocationError(read_error);
      return false;
    }
    if (content.find('\0') != std::string::npos) {
      error = InvocationError("unsupported binary attachment: " + file);
      return false;
    }
    out.attachments.push_back(path);
    prompt += "\n\n<attached_file path=\"" + file + "\">\n" + content + "\n</attached_file>";
  }
  out.prompt = prompt;

  // --- Session commands -----------------------------------------------------
  // `--compact`, `--reset-context` and `--check-idle` run Session commands instead of a Turn.
  // The reference runs the first two from TUI slash commands (`/compact`, `/new-bunny`) that call
  // `runtime.requestCompaction`; a headless host has no slash-command surface, so they become
  // flags. The idle trace is a timer inside the reference runtime, so the host polls it: with a
  // prompt the Turn runs first and the poll follows it, alone it only polls.
  out.command = app::SessionCommand::kPrompt;
  out.idle_timeout_ms = 0;
  if (raw.compact || raw.reset_context || raw.check_idle) {
    if ((raw.compact && raw.reset_context) || (raw.check_idle && (raw.compact || raw.reset_context))) {
      error = InvocationError(
          "--compact, --reset-context and --check-idle are separate commands.");
      return false;
    }
    if ((raw.compact || raw.reset_context) && (!prompt.empty() || !raw.files.empty())) {
      error = InvocationError("--compact and --reset-context take no prompt or --file.");
      return false;
    }
    if ((raw.compact || raw.reset_context) && !raw.session && !raw.continue_session) {
      error = InvocationError("--compact and --reset-context need --session <id> or --continue.");
      return false;
    }
    if (raw.reset_context) out.command = app::SessionCommand::kResetContext;
    if (raw.compact) out.command = app::SessionCommand::kCompact;
    if (raw.check_idle) out.command = app::SessionCommand::kCheckIdle;
    if (raw.idle_timeout) {
      std::int64_t idle_ms = 0;
      if (!shared::ParseDurationMs(*raw.idle_timeout, idle_ms)) {
        error = InvocationError("--idle-timeout must be a positive duration such as 30s or 2m.");
        return false;
      }
      out.idle_timeout_ms = idle_ms;
    }
  }

  // --- paths ----------------------------------------------------------------
  if (raw.session) out.session_id = raw.session;
  out.continue_session = raw.continue_session;
  out.ptc_enabled = raw.ptc_enabled;
  if (raw.config) out.config_path = fs::path(*raw.config);
  if (raw.output_last_message) out.output_last_message = fs::path(*raw.output_last_message);
  if (raw.diagnostics_dir) out.diagnostics_dir = fs::path(*raw.diagnostics_dir);

  // --- output schema --------------------------------------------------------
  if (raw.output_schema) {
    const std::string& text = *raw.output_schema;
    nlohmann::json schema = nlohmann::json::parse(text, nullptr, false);
    if (schema.is_discarded()) {
      std::string file_text;
      std::string read_error;
      if (!ReadFile(text, file_text, read_error)) {
        error = InvocationError("--output-schema must be a JSON object or a schema file: " +
                                read_error);
        return false;
      }
      schema = nlohmann::json::parse(file_text, nullptr, false);
      if (schema.is_discarded()) {
        error = InvocationError("--output-schema is not valid JSON.");
        return false;
      }
    }
    if (!schema.is_object()) {
      error = InvocationError("--output-schema must be a JSON object.");
      return false;
    }
    out.output_schema = schema;
  }
  return true;
}

}  // namespace mcode::tui
