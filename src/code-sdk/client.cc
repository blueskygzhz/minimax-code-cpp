#include "code-sdk/client.h"

#include "code-sdk/errors.h"
#include "code-sdk/exec_process.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <unistd.h>
#include <vector>

namespace mcode::sdk {

namespace {

namespace fs = std::filesystem;

// packages/code-sdk/src/version.ts MIN_CLI_VERSION.
constexpr int kMinCliVersion[3] = {0, 6, 3};

// packages/code-sdk/src/version.ts VERSION_TIMEOUT_MS.
constexpr std::int64_t kVersionTimeoutMs = 30000;

// Parses the first `major.minor.patch` in `text`.
bool ParseVersion(const std::string& text, int out[3]) {
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (!std::isdigit(static_cast<unsigned char>(text[i]))) continue;
    int parts[3] = {0, 0, 0};
    std::size_t at = i;
    for (int part = 0; part < 3; ++part) {
      if (at >= text.size() || !std::isdigit(static_cast<unsigned char>(text[at]))) break;
      int value = 0;
      while (at < text.size() && std::isdigit(static_cast<unsigned char>(text[at]))) {
        value = value * 10 + (text[at] - '0');
        ++at;
      }
      parts[part] = value;
      if (part < 2) {
        if (at >= text.size() || text[at] != '.') break;
        ++at;
      } else {
        for (int k = 0; k < 3; ++k) out[k] = parts[k];
        return true;
      }
    }
  }
  return false;
}

bool AtLeast(const int version[3], const int minimum[3]) {
  for (int k = 0; k < 3; ++k) {
    if (version[k] != minimum[k]) return version[k] > minimum[k];
  }
  return true;
}

// ---- CLI resolution (packages/code-sdk/src/cli-resolver.ts, native binaries only) ------------
//
// Order: explicit `bin` -> $MCODE_BIN -> node_modules/.bin/mcode above the working directory
// (only with resolve_from_cwd) -> `mcode` on PATH. The reference's installed-package step, the
// .cmd shims and the node runtime selection are Node-only and do not apply to a native binary.

// CLI lookup uses the supplied replacement environment, or the host environment when unset.
std::string EnvValue(const Environment& env, const char* key) {
  if (env.has_value()) {
    const auto found = env->find(key);
    return found == env->end() ? std::string() : found->second;
  }
  const char* value = std::getenv(key);
  return value == nullptr ? std::string() : std::string(value);
}

bool IsExecutableFile(const fs::path& path) {
  std::error_code ec;
  if (!fs::is_regular_file(path, ec)) return false;  // follows symbolic links
  return access(path.c_str(), X_OK) == 0;
}

std::string Absolute(const std::string& path) {
  std::error_code ec;
  const fs::path absolute = fs::absolute(path, ec);
  return ec ? path : absolute.lexically_normal().string();
}

// Like findOnPath() in the reference: empty PATH entries are skipped.
std::string FindOnPath(const std::string& name, const Environment& env) {
  const std::string path_value = EnvValue(env, "PATH");
  std::size_t start = 0;
  while (start <= path_value.size()) {
    const std::size_t end = path_value.find(':', start);
    const std::string directory =
        path_value.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (!directory.empty()) {
      const fs::path candidate = fs::path(directory) / name;
      if (IsExecutableFile(candidate)) return candidate.string();
    }
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return "";
}

// Walks from `start` up to the filesystem root looking for node_modules/.bin/mcode.
std::string FindProjectBin(const std::string& start) {
  fs::path directory = Absolute(start);
  while (true) {
    const fs::path candidate = directory / "node_modules" / ".bin" / "mcode";
    if (IsExecutableFile(candidate)) return candidate.string();
    const fs::path parent = directory.parent_path();
    if (parent.empty() || parent == directory) return "";
    directory = parent;
  }
}

// Returns the path of an executable regular file, or throws Error(kNotFound).
std::string ResolveCli(const ClientOptions& options) {
  if (!options.bin.empty()) {
    const bool is_path = options.bin.find('/') != std::string::npos;
    std::string found;
    if (is_path) {
      if (IsExecutableFile(options.bin)) found = Absolute(options.bin);
    } else {
      found = FindOnPath(options.bin, options.env);
    }
    if (found.empty()) {
      throw Error(ErrorKind::kNotFound,
                  "The configured mcode bin was not found: " + options.bin + ".");
    }
    return found;
  }

  const std::string from_env = EnvValue(options.env, "MCODE_BIN");
  if (!from_env.empty()) {
    if (!IsExecutableFile(from_env)) {
      throw Error(ErrorKind::kNotFound,
                  "mcode CLI from MCODE_BIN does not exist or is not executable: " + from_env);
    }
    return Absolute(from_env);
  }

  if (options.resolve_from_cwd) {
    std::error_code ec;
    const std::string found = FindProjectBin(fs::current_path(ec).string());
    if (!found.empty()) return found;
  }

  const std::string on_path = FindOnPath("mcode", options.env);
  if (!on_path.empty()) return on_path;

  const std::string hint = std::string("Install it with `") + kInstallHint +
                           "`, set MCODE_BIN, " +
                           (options.resolve_from_cwd
                                ? std::string()
                                : std::string("set resolve_from_cwd to search the working "
                                              "directory, ")) +
                           "or pass `bin`.";
  throw Error(ErrorKind::kNotFound,
              options.resolve_from_cwd
                  ? "Could not find the mcode CLI (no node_modules/.bin/mcode above the working "
                    "directory and no mcode on PATH). " + hint
                  : "Could not find the mcode CLI (no mcode on PATH). " + hint);
}

// Runs `bin --version` and rejects a CLI that cannot report a version or is older than the
// minimum (packages/code-sdk/src/version.ts checkCliVersion).
void CheckCliVersion(const std::string& bin, const Environment& env,
                     const EnvironmentMap& env_overrides) {
  std::string output;
  const ProcessResult probe = ExecStream(
      bin, {"--version"}, "", "", env, kVersionTimeoutMs,
      [&output](const std::string& line) {
        output += line + "\n";
        return LineAction::kContinue;
      },
      nullptr, env_overrides);
  int version[3] = {0, 0, 0};
  if (probe.exit_code != 0 || !ParseVersion(output, version)) {
    throw Error(ErrorKind::kVersion,
                "`mcode --version` failed or printed no version; cannot verify CLI "
                "compatibility.",
                probe.exit_code, probe.stderr_tail);
  }
  if (!AtLeast(version, kMinCliVersion)) {
    throw Error(ErrorKind::kVersion,
                "mcode " + std::to_string(version[0]) + "." + std::to_string(version[1]) + "." +
                    std::to_string(version[2]) + " is older than the minimum 0.6.3 required by "
                    "the SDK. Upgrade with `" + kInstallHint + "`.");
  }
}

}  // namespace

struct MCode::CliState {
  std::mutex mutex;
  std::string bin;  // set only after a successful resolution and version check
};

MCode::MCode(ClientOptions options)
    : options_(std::move(options)), state_(std::make_shared<CliState>()) {}

std::string MCode::EnsureCli(const ClientOptions& options, CliState& state) {
  std::lock_guard<std::mutex> lock(state.mutex);
  if (!state.bin.empty()) return state.bin;
  std::string bin = ResolveCli(options);
  EnvironmentMap env_overrides;
  if (!options.data_dir.empty()) env_overrides["MINIMAX_DATA_DIR"] = options.data_dir;
  CheckCliVersion(bin, options.env, env_overrides);
  state.bin = bin;
  return bin;
}

Thread MCode::NewThread(const ThreadOptions& options) {
  ThreadConfig config;
  config.resolve_bin = [options = options_, state = state_]() {
    return EnsureCli(options, *state);
  };
  config.data_dir = options_.data_dir;
  config.config_path = options_.config_path;
  config.env = options_.env;
  config.options = options;
  return Thread(std::move(config));
}

Thread MCode::ResumeThread(const std::string& session_id, const ThreadOptions& options) {
  ThreadConfig config;
  config.resolve_bin = [options = options_, state = state_]() {
    return EnsureCli(options, *state);
  };
  config.data_dir = options_.data_dir;
  config.config_path = options_.config_path;
  config.env = options_.env;
  config.options = options;
  config.session_id = session_id;
  return Thread(std::move(config));
}

}  // namespace mcode::sdk
