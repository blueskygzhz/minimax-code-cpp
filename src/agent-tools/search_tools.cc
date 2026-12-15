#include "agent-tools/builtin_tools.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <regex>
#include <set>
#include <system_error>

#include "agent-tools/fs_util.h"
#include "agent-tools/permission.h"

namespace mcode::agent_tools {
namespace fs = std::filesystem;
namespace {

using json = nlohmann::json;

constexpr std::size_t kDefaultGrepLimit = 100;
constexpr std::size_t kDefaultGlobLimit = 200;
constexpr std::size_t kMaxGrepLineChars = 500;
constexpr std::uintmax_t kMaxGrepFileBytes = 2 * 1024 * 1024;
constexpr std::size_t kWalkCap = 200000;

std::string EscapeRegex(const std::string& literal) {
  std::string out;
  for (char c : literal) {
    if (std::strchr("\\^$.|?*+()[]{}", c) != nullptr) out.push_back('\\');
    out.push_back(c);
  }
  return out;
}

bool LooksBinary(const std::string& bytes) {
  const std::size_t probe = std::min<std::size_t>(bytes.size(), 8192);
  const std::size_t nul = bytes.find('\0');
  return nul != std::string::npos && nul < probe;
}

// Paths are reported relative to the workspace when they live inside it.
std::string DisplayPath(const fs::path& workspace, const fs::path& path) {
  if (IsWithin(workspace, path)) return ToPosix(path.lexically_relative(workspace));
  return ToPosix(path);
}

class GrepTool : public agent_core::Tool {
 public:
  explicit GrepTool(fs::path workspace) : workspace_(std::move(workspace)) {
    definition_.name = "grep";
    definition_.execution_mode = agent_core::ToolExecutionMode::kParallel;
    definition_.description =
        "Search local file contents. ALWAYS use this tool for content search instead of invoking "
        "`grep`/`rg` via bash. `pattern` is a regular expression by default; use `literal=true` "
        "for exact code or text. Returns only the paths of matching files by default "
        "(`output_mode=\"files_with_matches\"`); set `output_mode=\"content\"` for matching "
        "lines or \"count\" for per-file match counts. Project ignore rules and common "
        "dependency, environment, build, and cache directories are excluded by default. "
        "Sensitive files (.env, keys, ssh configs) remain excluded.";
    definition_.schema = {
        {"type", "object"},
        {"properties",
         {{"pattern", {{"type", "string"}, {"description", "Regular expression, or a literal string when literal=true."}}},
          {"path", {{"type", "string"}, {"description", "Directory or file to search. Defaults to the workspace."}}},
          {"glob", {{"type", "string"}, {"description", "File-glob filter, e.g. '*.ts' or '**/*.spec.ts'."}}},
          {"output_mode", {{"type", "string"}, {"enum", json::array({"files_with_matches", "content", "count"})}, {"description", "Output shape."}}},
          {"ignoreCase", {{"type", "boolean"}, {"description", "Case-insensitive search."}}},
          {"literal", {{"type", "boolean"}, {"description", "Treat the entire pattern as one literal string instead of regex."}}},
          {"context", {{"type", "number"}, {"description", "Lines of context before and after each match. Only applies to output_mode=\"content\"."}}},
          {"limit", {{"type", "number"}, {"description", "Maximum number of results to return."}}},
          {"offset", {{"type", "number"}, {"description", "Skip the first N results. Use with `limit` to page."}}}}},
        {"required", json::array({"pattern"})}};
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const json& args) override {
    std::string pattern;
    if (std::string error = ReadRequiredString(args, "pattern", pattern); !error.empty()) {
      return {definition_.name, error, true};
    }
    std::string path_text = ".";
    std::string glob;
    std::string output_mode = "files_with_matches";
    if (std::string error = ReadOptionalString(args, "path", path_text); !error.empty()) {
      return {definition_.name, error, true};
    }
    if (std::string error = ReadOptionalString(args, "glob", glob); !error.empty()) {
      return {definition_.name, error, true};
    }
    ReadOptionalString(args, "output_mode", output_mode);
    if (output_mode != "files_with_matches" && output_mode != "content" &&
        output_mode != "count") {
      return {definition_.name,
              "output_mode must be \"files_with_matches\", \"content\" or \"count\"", true};
    }

    const bool ignore_case = ReadOptionalBool(args, "ignoreCase", false);
    const bool literal = ReadOptionalBool(args, "literal", false);
    const std::size_t context =
        static_cast<std::size_t>(ReadOptionalInt(args, "context").value_or(0));
    const std::size_t limit =
        static_cast<std::size_t>(ReadOptionalInt(args, "limit").value_or(kDefaultGrepLimit));
    const std::size_t offset =
        static_cast<std::size_t>(ReadOptionalInt(args, "offset").value_or(0));

    std::regex regex;
    try {
      auto flags = std::regex::ECMAScript;
      if (ignore_case) flags |= std::regex::icase;
      regex = std::regex(literal ? EscapeRegex(pattern) : pattern, flags);
    } catch (const std::regex_error& error) {
      return {definition_.name, "Invalid pattern: " + std::string(error.what()), true};
    }

    fs::path root = ResolvePath(workspace_, path_text);
    std::error_code ec;
    if (!fs::exists(root, ec)) {
      return {definition_.name, "Path not found: " + path_text, true};
    }
    if (PermissionGate::IsSensitivePath(DisplayPath(workspace_, root))) {
      return {definition_.name, "Refusing to search a sensitive path: " + path_text, true};
    }

    std::vector<fs::path> files;
    fs::path search_root = root;
    if (fs::is_regular_file(root, ec)) {
      files.push_back(root.filename());
      search_root = root.parent_path();
    } else {
      for (const fs::path& rel : WalkTree(root, kWalkCap)) {
        if (fs::is_regular_file(root / rel, ec)) files.push_back(rel);
      }
    }

    std::string out;
    std::size_t emitted = 0;   // results after the offset, counting files or matches
    std::size_t matched = 0;   // results before the offset
    bool limit_reached = false;
    for (const fs::path& rel : files) {
      if (limit_reached) break;
      const std::string rel_text = ToPosix(rel);
      if (!glob.empty() && !GlobMatch(glob, rel_text)) continue;
      if (PermissionGate::IsSensitivePath(rel_text)) continue;

      fs::path full = search_root / rel;
      if (fs::file_size(full, ec) > kMaxGrepFileBytes) continue;
      std::optional<std::string> bytes = ReadFileBytes(full);
      if (!bytes || LooksBinary(*bytes)) continue;

      std::vector<std::string> lines = SplitLines(*bytes);
      std::vector<std::size_t> hits;
      for (std::size_t i = 0; i < lines.size(); ++i) {
        if (std::regex_search(lines[i], regex)) hits.push_back(i);
      }
      if (hits.empty()) continue;
      const std::string display = DisplayPath(workspace_, full);

      if (output_mode == "files_with_matches") {
        if (matched++ < offset) continue;
        if (emitted >= limit) {
          limit_reached = true;
          break;
        }
        out += display + "\n";
        ++emitted;
        continue;
      }
      if (output_mode == "count") {
        if (matched++ < offset) continue;
        if (emitted >= limit) {
          limit_reached = true;
          break;
        }
        out += display + ":" + std::to_string(hits.size()) + "\n";
        ++emitted;
        continue;
      }

      std::set<std::size_t> shown;
      const std::set<std::size_t> match_set(hits.begin(), hits.end());
      for (std::size_t hit : hits) {
        if (matched++ < offset) continue;
        if (emitted >= limit) {
          limit_reached = true;
          break;
        }
        ++emitted;
        const std::size_t lo = hit >= context ? hit - context : 0;
        const std::size_t hi = std::min(lines.size() - 1, hit + context);
        for (std::size_t i = lo; i <= hi; ++i) shown.insert(i);
      }
      std::size_t previous = 0;
      bool first = true;
      for (std::size_t index : shown) {
        if (!first && context > 0 && index != previous + 1) out += "--\n";
        const bool is_match = match_set.count(index) > 0;
        std::string line = lines[index];
        if (line.size() > kMaxGrepLineChars) line = line.substr(0, kMaxGrepLineChars) + "...";
        out += display + (is_match ? ":" : "-") + std::to_string(index + 1) +
               (is_match ? ": " : "- ") + line + "\n";
        previous = index;
        first = false;
      }
    }

    if (emitted == 0) {
      return {definition_.name,
              matched == 0 ? "No matches found" : "No matches at this offset", false};
    }

    Truncated shown = TruncateHead(out);
    std::string text = shown.text;
    if (limit_reached) {
      text += "\n\n[" + std::to_string(limit) +
              " results limit reached. Use offset=" + std::to_string(offset + emitted) +
              " to continue, a higher limit, or a narrower pattern.]";
    }
    if (shown.truncated) text += "\n\n[Output truncated to 2000 lines / 50KB.]";
    return {definition_.name, text, false};
  }

 private:
  fs::path workspace_;
  agent_core::ToolDefinition definition_;
};

class GlobTool : public agent_core::Tool {
 public:
  explicit GlobTool(fs::path workspace) : workspace_(std::move(workspace)) {
    definition_.name = "glob";
    definition_.execution_mode = agent_core::ToolExecutionMode::kParallel;
    definition_.description =
        "Search for local files by glob pattern. ALWAYS use this tool to find files by "
        "name/pattern instead of `find`/`ls -R` via bash. Project ignore rules plus common "
        "dependency, environment, build, cache, binary, and media noise are excluded from broad "
        "scans by default. Sensitive files (.env, keys, ssh configs) remain excluded. Returns "
        "paths relative to the search root, with a 200-path default limit; pass sort=\"modified\" "
        "to list recently changed files first.";
    definition_.schema = {
        {"type", "object"},
        {"properties",
         {{"pattern", {{"type", "string"}, {"description", "Glob pattern, e.g. '**/*.ts' or 'src/**/*.tsx'."}}},
          {"path", {{"type", "string"}, {"description", "Search root. Defaults to the workspace."}}},
          {"include_ignored", {{"type", "boolean"}, {"description", "Include files excluded by project ignore rules."}}},
          {"limit", {{"type", "number"}, {"description", "Maximum number of file paths to return."}}},
          {"offset", {{"type", "number"}, {"description", "Skip the first N matching file paths."}}},
          {"sort", {{"type", "string"}, {"enum", json::array({"none", "modified"})}, {"description", "Result ordering: \"none\" (fastest) or \"modified\" (recently changed first)."}}}}},
        {"required", json::array({"pattern"})}};
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const json& args) override {
    std::string pattern;
    if (std::string error = ReadRequiredString(args, "pattern", pattern); !error.empty()) {
      return {definition_.name, error, true};
    }
    std::string path_text = ".";
    std::string sort = "none";
    if (std::string error = ReadOptionalString(args, "path", path_text); !error.empty()) {
      return {definition_.name, error, true};
    }
    ReadOptionalString(args, "sort", sort);
    const bool include_ignored = ReadOptionalBool(args, "include_ignored", false);
    const std::size_t limit =
        static_cast<std::size_t>(ReadOptionalInt(args, "limit").value_or(kDefaultGlobLimit));
    const std::size_t offset =
        static_cast<std::size_t>(ReadOptionalInt(args, "offset").value_or(0));

    fs::path root = ResolvePath(workspace_, path_text);
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
      return {definition_.name, "Directory not found: " + path_text, true};
    }
    if (PermissionGate::IsSensitivePath(DisplayPath(workspace_, root))) {
      return {definition_.name, "Refusing to search a sensitive path: " + path_text, true};
    }

    struct Entry {
      std::string relative;
      fs::file_time_type modified;
    };
    std::vector<Entry> matches;
    for (const fs::path& rel : WalkTree(root, kWalkCap, include_ignored)) {
      if (fs::is_directory(root / rel, ec)) continue;
      const std::string rel_text = ToPosix(rel);
      if (!GlobMatch(pattern, rel_text)) continue;
      if (PermissionGate::IsSensitivePath(rel_text)) continue;
      Entry entry;
      entry.relative = DisplayPath(workspace_, root / rel);
      entry.modified = fs::last_write_time(root / rel, ec);
      matches.push_back(std::move(entry));
    }

    if (matches.empty()) return {definition_.name, "No files matched", false};
    if (sort == "modified") {
      std::sort(matches.begin(), matches.end(), [](const Entry& a, const Entry& b) {
        return a.modified > b.modified;
      });
    }

    std::string out;
    std::size_t emitted = 0;
    for (std::size_t i = offset; i < matches.size() && emitted < limit; ++i, ++emitted) {
      out += matches[i].relative + "\n";
    }
    if (offset >= matches.size()) {
      return {definition_.name, "No files matched at this offset", false};
    }
    Truncated shown = TruncateHead(out);
    std::string text = shown.text;
    const std::size_t next_offset = offset + emitted;
    if (next_offset < matches.size()) {
      text += "\n\n[" + std::to_string(matches.size()) +
              " matches. Use offset=" + std::to_string(next_offset) + " to continue.]";
    }
    return {definition_.name, text, false};
  }

 private:
  fs::path workspace_;
  agent_core::ToolDefinition definition_;
};

}  // namespace

std::unique_ptr<agent_core::Tool> MakeGrepTool(fs::path workspace) {
  return std::make_unique<GrepTool>(std::move(workspace));
}

std::unique_ptr<agent_core::Tool> MakeGlobTool(fs::path workspace) {
  return std::make_unique<GlobTool>(std::move(workspace));
}

}  // namespace mcode::agent_tools
