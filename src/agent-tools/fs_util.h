#pragma once

// Filesystem and text helpers shared by the core tools. Output limits follow
// the read/bash/grep/glob limits of minimax-code (2000 lines or 50KB).

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace mcode::agent_tools {

inline constexpr std::size_t kMaxLines = 2000;
inline constexpr std::size_t kMaxBytes = 50 * 1024;
inline constexpr std::size_t kMaxLineChars = 2000;

// Resolves `path` against `cwd`. Absolute paths are kept (normalized).
std::filesystem::path ResolvePath(const std::filesystem::path& cwd, const std::string& path);

// Splits on '\n' and drops the trailing empty piece produced by a final newline.
std::vector<std::string> SplitLines(const std::string& text);
std::string JoinLines(const std::vector<std::string>& lines, std::size_t begin, std::size_t end);

struct Truncated {
  std::string text;
  bool truncated = false;
  std::size_t lines = 0;
};

// Keeps the first lines/bytes that fit within the limits.
Truncated TruncateHead(const std::string& text, std::size_t max_lines = kMaxLines,
                       std::size_t max_bytes = kMaxBytes);
// Keeps the last lines/bytes that fit within the limits.
Truncated TruncateTail(const std::string& text, std::size_t max_lines = kMaxLines,
                       std::size_t max_bytes = kMaxBytes);

enum class ReadFileKind { kRegular, kDirectory, kOther, kUnavailable };

// Classifies the target of `path` (following symlinks). Unavailable covers
// missing paths and filesystem status errors.
ReadFileKind GetReadFileKind(const std::filesystem::path& path);

std::optional<std::string> ReadFileBytes(const std::filesystem::path& path);

// Decodes UTF-8 (stripping a leading BOM) or BOM-marked UTF-16LE text to UTF-8.
// Returns nullopt for UTF-16BE, malformed UTF-16LE, or obvious binary/control data.
std::optional<std::string> DecodeReadText(const std::string& bytes);

// Glob match with '*', '?', '[...]' and '**'. Patterns without '/' match the
// file name at any depth (ripgrep --glob semantics).
bool GlobMatch(const std::string& pattern, const std::string& relative_path);

// Recursively lists entries below `root`, skipping VCS and dependency folders
// unless `include_ignored` is set. Returns paths relative to `root`, sorted, at
// most `max_entries`.
std::vector<std::filesystem::path> WalkTree(const std::filesystem::path& root,
                                            std::size_t max_entries,
                                            bool include_ignored = false);

std::string ToPosix(const std::filesystem::path& path);

// True when `path` is `root` or lies beneath it (both normalized).
bool IsWithin(const std::filesystem::path& root, const std::filesystem::path& path);

// Argument helpers. Each returns an empty string on success or an error message.
std::string ReadRequiredString(const nlohmann::json& args, const char* key, std::string& out);
std::string ReadOptionalString(const nlohmann::json& args, const char* key, std::string& out);
std::optional<std::int64_t> ReadOptionalInt(const nlohmann::json& args, const char* key);
bool ReadOptionalBool(const nlohmann::json& args, const char* key, bool fallback);

}  // namespace mcode::agent_tools
