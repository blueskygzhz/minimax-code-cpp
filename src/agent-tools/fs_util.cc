#include "agent-tools/fs_util.h"

#include <algorithm>
#include <fnmatch.h>
#include <fstream>
#include <set>
#include <sstream>
#include <system_error>

namespace mcode::agent_tools {
namespace fs = std::filesystem;
namespace {

const std::set<std::string> kSkippedDirectories = {
    ".git",    "node_modules", ".svn",     ".hg",   ".bzr",  ".jj",
    ".venv",   "venv",         "dist",     "build", "target", ".next",
    ".cache",  "coverage",     "__pycache__"};

std::vector<std::string> SplitSegments(const std::string& text, char sep) {
  std::vector<std::string> parts;
  std::string current;
  for (char c : text) {
    if (c == sep) {
      parts.push_back(current);
      current.clear();
    } else {
      current.push_back(c);
    }
  }
  parts.push_back(current);
  return parts;
}

bool MatchSegments(const std::vector<std::string>& pattern, std::size_t p,
                   const std::vector<std::string>& path, std::size_t s) {
  if (p == pattern.size()) return s == path.size();
  if (pattern[p] == "**") {
    for (std::size_t skip = s; skip <= path.size(); ++skip) {
      if (MatchSegments(pattern, p + 1, path, skip)) return true;
    }
    return false;
  }
  if (s == path.size()) return false;
  if (fnmatch(pattern[p].c_str(), path[s].c_str(), 0) != 0) return false;
  return MatchSegments(pattern, p + 1, path, s + 1);
}

}  // namespace

fs::path ResolvePath(const fs::path& cwd, const std::string& path) {
  fs::path candidate(path);
  if (candidate.is_absolute()) return candidate.lexically_normal();
  return (cwd / candidate).lexically_normal();
}

std::vector<std::string> SplitLines(const std::string& text) {
  std::vector<std::string> lines = SplitSegments(text, '\n');
  if (!lines.empty() && lines.back().empty()) lines.pop_back();
  return lines;
}

std::string JoinLines(const std::vector<std::string>& lines, std::size_t begin, std::size_t end) {
  std::string out;
  for (std::size_t i = begin; i < end && i < lines.size(); ++i) {
    if (i > begin) out += '\n';
    out += lines[i];
  }
  return out;
}

Truncated TruncateHead(const std::string& text, std::size_t max_lines, std::size_t max_bytes) {
  std::vector<std::string> lines = SplitLines(text);
  Truncated result;
  std::size_t bytes = 0;
  while (result.lines < lines.size()) {
    std::size_t next = lines[result.lines].size() + 1;
    if (result.lines + 1 > max_lines || bytes + next > max_bytes) {
      result.truncated = true;
      break;
    }
    bytes += next;
    ++result.lines;
  }
  result.text = JoinLines(lines, 0, result.lines);
  return result;
}

Truncated TruncateTail(const std::string& text, std::size_t max_lines, std::size_t max_bytes) {
  std::vector<std::string> lines = SplitLines(text);
  Truncated result;
  std::size_t bytes = 0;
  while (result.lines < lines.size()) {
    std::size_t index = lines.size() - 1 - result.lines;
    std::size_t next = lines[index].size() + 1;
    if (result.lines + 1 > max_lines || bytes + next > max_bytes) {
      result.truncated = true;
      break;
    }
    bytes += next;
    ++result.lines;
  }
  result.text = JoinLines(lines, lines.size() - result.lines, lines.size());
  return result;
}

ReadFileKind GetReadFileKind(const fs::path& path) {
  std::error_code ec;
  const fs::file_status status = fs::status(path, ec);  // follows symlinks
  if (ec || status.type() == fs::file_type::not_found ||
      status.type() == fs::file_type::none) {
    return ReadFileKind::kUnavailable;
  }
  if (fs::is_regular_file(status)) return ReadFileKind::kRegular;
  if (fs::is_directory(status)) return ReadFileKind::kDirectory;
  return ReadFileKind::kOther;
}

std::optional<std::string> ReadFileBytes(const fs::path& path) {
  if (GetReadFileKind(path) != ReadFileKind::kRegular) return std::nullopt;
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

bool GlobMatch(const std::string& pattern, const std::string& relative_path) {
  if (pattern.find('/') == std::string::npos) {
    std::string name = fs::path(relative_path).filename().string();
    return fnmatch(pattern.c_str(), name.c_str(), 0) == 0;
  }
  std::string normalized = pattern;
  if (normalized.rfind("./", 0) == 0) normalized = normalized.substr(2);
  return MatchSegments(SplitSegments(normalized, '/'), 0, SplitSegments(relative_path, '/'), 0);
}

std::vector<fs::path> WalkTree(const fs::path& root, std::size_t max_entries,
                               bool include_ignored) {
  std::vector<fs::path> entries;
  std::error_code ec;
  std::vector<fs::path> stack = {root};
  while (!stack.empty() && entries.size() < max_entries) {
    fs::path dir = stack.back();
    stack.pop_back();
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
      const fs::path& child = it->path();
      std::string name = child.filename().string();
      bool is_dir = it->is_directory(ec);
      if (is_dir && !include_ignored && kSkippedDirectories.count(name) > 0) continue;
      entries.push_back(child.lexically_relative(root));
      if (is_dir) stack.push_back(child);
      if (entries.size() >= max_entries) break;
    }
  }
  std::sort(entries.begin(), entries.end());
  return entries;
}

std::string ToPosix(const fs::path& path) { return path.generic_string(); }

bool IsWithin(const fs::path& root, const fs::path& path) {
  const fs::path normalized_root = root.lexically_normal();
  const fs::path normalized_path = path.lexically_normal();
  auto root_it = normalized_root.begin();
  auto path_it = normalized_path.begin();
  for (; root_it != normalized_root.end(); ++root_it, ++path_it) {
    if (path_it == normalized_path.end() || *root_it != *path_it) return false;
  }
  return true;
}

std::string ReadRequiredString(const nlohmann::json& args, const char* key, std::string& out) {
  if (!args.is_object() || !args.contains(key) || !args[key].is_string()) {
    return std::string("Missing or invalid string argument \"") + key + "\"";
  }
  out = args[key].get<std::string>();
  return "";
}

std::string ReadOptionalString(const nlohmann::json& args, const char* key, std::string& out) {
  if (!args.is_object() || !args.contains(key) || args[key].is_null()) return "";
  if (!args[key].is_string()) return std::string("Argument \"") + key + "\" must be a string";
  out = args[key].get<std::string>();
  return "";
}

std::optional<std::int64_t> ReadOptionalInt(const nlohmann::json& args, const char* key) {
  if (!args.is_object() || !args.contains(key) || !args[key].is_number()) return std::nullopt;
  return static_cast<std::int64_t>(args[key].get<double>());
}

bool ReadOptionalBool(const nlohmann::json& args, const char* key, bool fallback) {
  if (!args.is_object() || !args.contains(key) || !args[key].is_boolean()) return fallback;
  return args[key].get<bool>();
}

}  // namespace mcode::agent_tools
