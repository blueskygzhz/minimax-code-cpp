#pragma once

// Profile data directory and the V2 durable-storage layout. Mirrors
// packages/shared/src/local-runtime-paths.ts and packages/config/src/data-dir.ts:
//   <dataDir>/v2/sessions/<YYYY>/<MM>/<DD>/<sessionId>/{manifest.json,ledger.jsonl,...}

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace mcode::config {

inline constexpr const char* kDataDirBasename = ".minimax";
inline constexpr const char* kLegacyDataDirBasename = ".mavis";

struct RuntimePaths {
  std::filesystem::path root;       // <dataDir>/v2
  std::filesystem::path sessions;   // <root>/sessions
  std::filesystem::path sqlite;     // <root>/sqlite
  std::filesystem::path observability;
  std::filesystem::path logs;
  std::filesystem::path events;
  std::filesystem::path diagnostics;
};

// Validates the profile segment used by ~/.minimax-<profile>.
bool ValidateProfileName(const std::string& profile, std::string& error);

// Resolves the profile data directory: MINIMAX_DATA_DIR wins, then
// ~/.minimax[-<profile>]. MINIMAX_PROFILE is used when `profile` is absent.
// Returns an empty path and sets `error` on failure.
std::filesystem::path ResolveDataDir(const std::optional<std::string>& profile,
                                     std::string& error);

RuntimePaths ResolveRuntimePaths(const std::filesystem::path& data_dir);

// <sessions>/YYYY/MM/DD/<sessionId>
std::filesystem::path SessionDir(const RuntimePaths& paths, std::int64_t epoch_ms,
                                 const std::string& session_id);

// "YYYY/MM/DD" for the given epoch, in local time.
std::string DatedSegments(std::int64_t epoch_ms);

}  // namespace mcode::config
