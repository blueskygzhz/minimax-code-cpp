#include "config/data_dir.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>

namespace mcode::config {
namespace fs = std::filesystem;

namespace {

fs::path HomeDir() {
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
    return fs::path(home);
  }
  return fs::path();
}

}  // namespace

bool ValidateProfileName(const std::string& profile, std::string& error) {
  const auto is_alnum = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
  };
  bool valid = !profile.empty() && profile.size() <= 64 && is_alnum(profile.front());
  for (char c : profile) {
    if (!(is_alnum(c) || c == '.' || c == '_' || c == '-')) valid = false;
  }
  if (profile.find("..") != std::string::npos || (!profile.empty() && profile.back() == '.')) {
    valid = false;
  }
  if (!valid) {
    error =
        "use 1-64 letters, numbers, dot, underscore, or hyphen (must start "
        "with a letter or "
        "number).";
    return false;
  }

  std::string lower = profile;
  for (char& c : lower) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  const std::size_t dot = lower.find('.');
  const std::string stem = lower.substr(0, dot);
  if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
      (stem.size() == 4 && (stem.compare(0, 3, "com") == 0 || stem.compare(0, 3, "lpt") == 0) &&
       stem[3] >= '1' && stem[3] <= '9')) {
    error = "that name is reserved on Windows.";
    return false;
  }
  error.clear();
  return true;
}

fs::path ResolveDataDir(const std::optional<std::string>& profile, std::string& error) {
  error.clear();
  std::optional<std::string> effective_profile;
  if (profile.has_value()) {
    effective_profile = *profile;
    std::string validation_error;
    if (!ValidateProfileName(*effective_profile, validation_error)) {
      error = "invalid --profile: " + validation_error;
      return fs::path();
    }
  }

  if (const char* explicit_dir = std::getenv("MINIMAX_DATA_DIR");
      explicit_dir != nullptr && *explicit_dir != '\0') {
    return fs::path(explicit_dir);
  }
  if (!profile.has_value()) {
    if (const char* env_profile = std::getenv("MINIMAX_PROFILE");
        env_profile != nullptr && *env_profile != '\0') {
      effective_profile = env_profile;
      std::string validation_error;
      if (!ValidateProfileName(*effective_profile, validation_error)) {
        error = "invalid MINIMAX_PROFILE: " + validation_error;
        return fs::path();
      }
    }
  }
  fs::path home = HomeDir();
  if (home.empty()) {
    error = "cannot resolve the home directory; set MINIMAX_DATA_DIR";
    return fs::path();
  }
  std::string basename = kDataDirBasename;
  if (effective_profile && *effective_profile != "default") {
    basename += "-" + *effective_profile;
  }
  return home / basename;
}

RuntimePaths ResolveRuntimePaths(const fs::path& data_dir) {
  RuntimePaths paths;
  paths.root = data_dir / "v2";
  paths.sessions = paths.root / "sessions";
  paths.sqlite = paths.root / "sqlite";
  paths.observability = paths.root / "observability";
  paths.logs = paths.observability / "logs";
  paths.events = paths.observability / "events";
  paths.diagnostics = paths.observability / "diagnostics";
  return paths;
}

std::string DatedSegments(std::int64_t epoch_ms) {
  std::time_t seconds = static_cast<std::time_t>(epoch_ms / 1000);
  std::tm local{};
  localtime_r(&seconds, &local);
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%04d/%02d/%02d", local.tm_year + 1900,
                local.tm_mon + 1, local.tm_mday);
  return buffer;
}

fs::path SessionDir(const RuntimePaths& paths, std::int64_t epoch_ms,
                    const std::string& session_id) {
  return paths.sessions / DatedSegments(epoch_ms) / session_id;
}

}  // namespace mcode::config
