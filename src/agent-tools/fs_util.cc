#include "agent-tools/fs_util.h"

#include <algorithm>
#include <cstdint>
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

bool StartsWithBytes(const std::string& text, unsigned char first, unsigned char second) {
  return text.size() >= 2 && static_cast<unsigned char>(text[0]) == first &&
         static_cast<unsigned char>(text[1]) == second;
}

void AppendUtf8(std::string& out, char32_t code_point) {
  if (code_point <= 0x7f) {
    out.push_back(static_cast<char>(code_point));
  } else if (code_point <= 0x7ff) {
    out.push_back(static_cast<char>(0xc0 | (code_point >> 6)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
  } else if (code_point <= 0xffff) {
    out.push_back(static_cast<char>(0xe0 | (code_point >> 12)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3f)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
  } else {
    out.push_back(static_cast<char>(0xf0 | (code_point >> 18)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3f)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3f)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
  }
}

std::optional<std::string> DecodeUtf16Le(const std::string& bytes) {
  if ((bytes.size() - 2) % 2 != 0) return std::nullopt;
  std::string text;
  text.reserve(bytes.size() - 2);
  std::size_t offset = 2;
  const auto read_unit = [&bytes](std::size_t at) {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[at])) |
           static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[at + 1]) << 8);
  };
  while (offset < bytes.size()) {
    const std::uint16_t first = read_unit(offset);
    offset += 2;
    char32_t code_point = first;
    if (first >= 0xd800 && first <= 0xdbff) {
      if (offset >= bytes.size()) return std::nullopt;
      const std::uint16_t second = read_unit(offset);
      if (second < 0xdc00 || second > 0xdfff) return std::nullopt;
      offset += 2;
      code_point = 0x10000 + ((first - 0xd800) << 10) + (second - 0xdc00);
    } else if (first >= 0xdc00 && first <= 0xdfff) {
      return std::nullopt;
    }
    AppendUtf8(text, code_point);
  }
  return text;
}

bool IsObviousBinaryText(const std::string& text) {
  std::size_t control_chars = 0;
  for (unsigned char byte : text) {
    if (byte == 0) return true;
    // Allow horizontal tab and line endings; high bytes are UTF-8 data.
    if ((byte < 0x20 && byte != '\t' && byte != '\n' && byte != '\r') || byte == 0x7f) {
      ++control_chars;
    }
  }
  return !text.empty() && static_cast<double>(control_chars) / text.size() > 0.3;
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

std::optional<std::string> DecodeReadText(const std::string& bytes) {
  if (StartsWithBytes(bytes, 0xfe, 0xff)) return std::nullopt;  // UTF-16BE

  std::string text;
  if (StartsWithBytes(bytes, 0xff, 0xfe)) {
    std::optional<std::string> decoded = DecodeUtf16Le(bytes);
    if (!decoded) return std::nullopt;
    text = *decoded;
  } else {
    text = bytes;
    if (text.compare(0, 3, "\xef\xbb\xbf", 3) == 0) text.erase(0, 3);
  }

  if (IsObviousBinaryText(text)) return std::nullopt;
  return text;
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
