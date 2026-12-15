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

fs::path ResolveDataDir(const std::optional<std::string>& profile, std::string& error) {
  if (const char* explicit_dir = std::getenv("MINIMAX_DATA_DIR");
      explicit_dir != nullptr && *explicit_dir != '\0') {
    return fs::path(explicit_dir);
  }
  fs::path home = HomeDir();
  if (home.empty()) {
    error = "cannot resolve the home directory; set MINIMAX_DATA_DIR";
    return fs::path();
  }
  std::string basename = kDataDirBasename;
  if (profile && !profile->empty()) {
    basename += "-" + *profile;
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
