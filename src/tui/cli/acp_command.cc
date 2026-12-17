#include "tui/cli/acp_command.h"

#include <algorithm>
#include <cctype>
#include <csignal>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <optional>

#include "acp/server.h"
#include "config/config.h"
#include "config/data_dir.h"
#include "local-runtime-v2/session_store.h"
#include "shared/strings.h"
#include "tui/headless/exit_policy.h"
#include "version.h"

namespace mcode::tui {
namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_acp_cancel{false};

// packages/code-acp `validateBootstrapProfileName`: 1 to 64 characters from
// letters, digits, dot, underscore and dash, starting with a letter or digit,
// with no ".." and no trailing dot. A name whose stem before the first dot is a
// Windows device name is refused, as `^(?:con|...)(?:\..*)?$` does.
bool ValidProfileName(const std::string& name, std::string& error) {
  auto is_alnum = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
  };
  std::string lower = name;
  for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const std::size_t dot = lower.find('.');
  const std::string stem = dot == std::string::npos ? lower : lower.substr(0, dot);
  static const std::vector<std::string> kReserved = {"con", "prn", "aux", "nul", "com1", "com2",
                                                     "com3", "com4", "com5", "com6", "com7", "com8",
                                                     "com9", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5",
                                                     "lpt6", "lpt7", "lpt8", "lpt9"};
  if (std::find(kReserved.begin(), kReserved.end(), stem) != kReserved.end()) {
    error = "that name is reserved on Windows.";
    return false;
  }

  bool valid = !name.empty() && name.size() <= 64 && is_alnum(name.front());
  for (char c : name) {
    if (!(is_alnum(c) || c == '.' || c == '_' || c == '-')) valid = false;
  }
  if (name.find("..") != std::string::npos || (!name.empty() && name.back() == '.')) {
    valid = false;
  }
  if (!valid) {
    error =
        "use 1-64 letters, numbers, dot, underscore, or hyphen (must start with a letter or "
        "number).";
    return false;
  }
  return true;
}

void HandleAcpSignal(int) { g_acp_cancel.store(true); }

}  // namespace

void PrintAcpUsage(std::ostream& out) {
  out << "Usage: minimax-code-cpp acp [options]\n"
         "\n"
         "Serve the Agent Client Protocol over stdio for one client connection.\n"
         "\n"
         "Options:\n"
         "  --config <path>   explicit config.yaml\n"
         "  --profile <name>  profile data directory ~/.minimax-<name>\n"
         "  --system-prompt <text>             replace the main Agent identity prompt\n"
         "  --system-prompt-file <path>        read the replacement prompt from a file\n"
         "  --append-system-prompt <text>      append text after the identity prompt\n"
         "  --append-system-prompt-file <path> read the appended text from a file\n"
         "  --ptc / --no-ptc                   enable or disable PTC for this server\n"
         "  -h, --help        show this help\n";
}

int ServeAcp(const std::string& profile, const std::string& config_path, std::istream& in,
             std::ostream& out, std::ostream& err, const std::atomic<bool>* cancel) {
  return ServeAcpWithPrompts(profile, config_path, "", "", in, out, err, cancel);
}

int ServeAcpWithPrompts(const std::string& profile, const std::string& config_path,
                        const std::string& system_prompt, const std::string& append_system_prompt,
                        std::istream& in, std::ostream& out, std::ostream& err,
                        const std::atomic<bool>* cancel, std::optional<bool> ptc_enabled) {
  std::string data_dir_error;
  // `default` is the unnamed profile: ~/.minimax, as in packages/config data-dir.
  const std::optional<std::string> profile_option =
      profile.empty() || profile == "default" ? std::nullopt : std::optional<std::string>(profile);
  const fs::path data_dir = config::ResolveDataDir(profile_option, data_dir_error);
  if (data_dir.empty()) {
    err << "mcode acp failed: " << data_dir_error << "\n";
    return kExitConfig;
  }

  config::Config runtime_config;
  std::optional<fs::path> explicit_config;
  if (!config_path.empty()) explicit_config = fs::path(config_path);
  std::string error;
  if (!config::LoadConfig(data_dir, explicit_config, runtime_config, error)) {
    err << "mcode acp failed: " << error << "\n";
    return kExitConfig;
  }
  if (ptc_enabled) runtime_config.ptc_enabled = *ptc_enabled;

  app::SessionStore store(config::ResolveRuntimePaths(data_dir));
  acp::ServerOptions options;
  options.version = mcode::kVersion;
  options.profile_label = profile.empty() ? "default" : profile;
  options.explicit_profile = profile;
  options.goals_enabled = acp::ReadThreadGoalEnabled(data_dir);
  options.system_prompt = system_prompt;
  options.append_system_prompt = append_system_prompt;
  acp::Server server(std::move(runtime_config), store, std::move(options));
  return server.Serve(in, out, cancel);
}

int RunAcpCommand(const std::vector<std::string>& args, std::istream& in, std::ostream& out,
                  std::ostream& err) {
  std::string profile;
  bool profile_given = false;
  std::string config_path;
  std::string system_prompt;
  std::string system_prompt_file;
  std::string append_system_prompt;
  std::string append_system_prompt_file;
  std::optional<bool> ptc_enabled;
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
    auto take = [&](std::string& value) -> bool {
      if (inline_value) {
        value = *inline_value;
        return true;
      }
      if (i + 1 >= args.size()) {
        err << "mcode acp failed: " << arg << " requires a value\n";
        return false;
      }
      value = args[++i];
      return true;
    };
    if (arg == "-h" || arg == "--help") {
      PrintAcpUsage(out);
      return kExitSuccess;
    }
    if (arg == "--profile") {
      if (!take(profile)) return kExitInvocation;
      profile_given = true;
      continue;
    }
    if (arg == "--config") {
      if (!take(config_path)) return kExitInvocation;
      continue;
    }
    if (arg == "--system-prompt") {
      if (!take(system_prompt)) return kExitInvocation;
      continue;
    }
    if (arg == "--system-prompt-file") {
      if (!take(system_prompt_file)) return kExitInvocation;
      continue;
    }
    if (arg == "--append-system-prompt") {
      if (!take(append_system_prompt)) return kExitInvocation;
      continue;
    }
    if (arg == "--append-system-prompt-file") {
      if (!take(append_system_prompt_file)) return kExitInvocation;
      continue;
    }
    if (arg == "--ptc" || arg == "--no-ptc") {
      if (inline_value) {
        err << "mcode acp failed: " << arg << " does not take a value\n";
        return kExitInvocation;
      }
      ptc_enabled = arg == "--ptc";
      continue;
    }
    err << "mcode acp failed: unknown option " << arg << "\n";
    return kExitInvocation;
  }

  if (profile_given) {
    std::string profile_error;
    if (!ValidProfileName(profile, profile_error)) {
      err << "mcode acp failed: invalid --profile \"" << profile << "\": " << profile_error
          << "\n";
      return kExitInvocation;
    }
  }
  if (!system_prompt.empty() && !system_prompt_file.empty()) {
    err << "mcode acp failed: --system-prompt and --system-prompt-file cannot be combined\n";
    return kExitInvocation;
  }
  if (!append_system_prompt.empty() && !append_system_prompt_file.empty()) {
    err << "mcode acp failed: --append-system-prompt and --append-system-prompt-file cannot be "
           "combined\n";
    return kExitInvocation;
  }
  auto read_prompt_file = [&](const std::string& path, std::string& out_text) -> bool {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
      err << "mcode acp failed: cannot read " << path << "\n";
      return false;
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    out_text = buffer.str();
    return true;
  };
  if (!system_prompt_file.empty() && !read_prompt_file(system_prompt_file, system_prompt)) {
    return kExitInvocation;
  }
  if (!append_system_prompt_file.empty() &&
      !read_prompt_file(append_system_prompt_file, append_system_prompt)) {
    return kExitInvocation;
  }

  std::signal(SIGINT, HandleAcpSignal);
  std::signal(SIGTERM, HandleAcpSignal);
  return ServeAcpWithPrompts(profile, config_path, system_prompt, append_system_prompt, in, out,
                             err, &g_acp_cancel, ptc_enabled);
}

}  // namespace mcode::tui
