#include "agent-modules/skills/registry.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>

#include "shared/strings.h"

namespace mcode::agent_modules::skills {
namespace fs = std::filesystem;

namespace {

std::string Trim(const std::string& text) { return shared::Trim(text); }

std::string Unquote(const std::string& text) {
  if (text.size() >= 2 && (text.front() == '"' || text.front() == '\'') &&
      text.back() == text.front()) {
    return text.substr(1, text.size() - 2);
  }
  return text;
}

std::string Lower(const std::string& text) { return shared::ToLower(text); }

bool ReadFile(const fs::path& path, std::string& out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::ostringstream buffer;
  buffer << in.rdbuf();
  out = buffer.str();
  return true;
}

std::string FirstLine(const std::string& text) {
  const std::size_t end = text.find('\n');
  return end == std::string::npos ? text : text.substr(0, end);
}

// `firstNonEmptyLine` of the reference: the first line with text, trimmed.
std::string FirstNonEmptyLine(const std::string& text) {
  std::size_t cursor = 0;
  while (cursor <= text.size()) {
    std::size_t end = text.find('\n', cursor);
    if (end == std::string::npos) end = text.size();
    const std::string line = Trim(text.substr(cursor, end - cursor));
    if (!line.empty()) return line;
    cursor = end + 1;
  }
  return "";
}

// Base directory name for a skill directory; the frontmatter `name` wins.
std::string SkillName(const fs::path& dir, const std::map<std::string, std::string>& front) {
  auto it = front.find("name");
  if (it != front.end() && !it->second.empty()) return it->second;
  return dir.filename().string();
}

}  // namespace

const char* SourceKindName(SourceKind kind) {
  switch (kind) {
    case SourceKind::kProject:
      return "project";
    case SourceKind::kWorkspace:
      return "workspace";
    case SourceKind::kAgent:
      return "agent";
    case SourceKind::kGlobal:
      return "global";
    case SourceKind::kUser:
      return "user";
    case SourceKind::kBuiltin:
      return "builtin";
  }
  return "workspace";
}

int SourceRank(SourceKind kind) {
  switch (kind) {
    case SourceKind::kProject:
      return 0;
    case SourceKind::kWorkspace:
      return 1;
    case SourceKind::kAgent:
      return 2;
    case SourceKind::kGlobal:
      return 3;
    case SourceKind::kUser:
      return 4;
    case SourceKind::kBuiltin:
      return 5;
  }
  return 5;
}

bool SplitFrontmatter(const std::string& text, std::map<std::string, std::string>& out,
                      std::string& body, std::string& error) {
  out.clear();
  body = text;
  if (!text.empty() && text.front() == '\xEF') {
    // Strip a UTF-8 BOM.
    body = text.substr(3);
  }
  const std::string first = FirstLine(body);
  if (Trim(first) != "---") {
    error = "SKILL.md must start with a --- frontmatter fence.";
    return false;
  }
  const std::size_t start = body.find('\n');
  if (start == std::string::npos) {
    error = "unterminated frontmatter.";
    return false;
  }
  std::size_t cursor = start + 1;
  for (;;) {
    const std::size_t end = body.find('\n', cursor);
    const std::string line =
        end == std::string::npos ? body.substr(cursor) : body.substr(cursor, end - cursor);
    if (Trim(line) == "---") {
      body = end == std::string::npos ? "" : body.substr(end + 1);
      return true;
    }
    if (end == std::string::npos) {
      error = "unterminated frontmatter.";
      return false;
    }
    const std::size_t colon = line.find(':');
    if (colon != std::string::npos && !line.empty() && line[0] != ' ' && line[0] != '\t') {
      out[Lower(Trim(line.substr(0, colon)))] = Unquote(Trim(line.substr(colon + 1)));
    }
    cursor = end + 1;
  }
}

std::string ResolveContentVariables(const std::string& content, const std::string& data_dir) {
  if (data_dir.empty()) return content;
  return shared::ReplaceAll(content, "{{DATA_DIR}}", data_dir);
}

Registry::Registry(std::vector<SourceRoot> roots) : roots_(std::move(roots)) {}

Snapshot Registry::Refresh() {
  Snapshot snapshot;
  snapshot.roots = roots_;
  snapshot.version = snapshot_.version + 1;

  for (const SourceRoot& root : roots_) {
    std::error_code ec;
    if (!fs::is_directory(root.root_path, ec)) continue;
    const fs::path skills_dir = root.root_path / "skills";
    if (!fs::is_directory(skills_dir, ec)) continue;

    for (const fs::directory_entry& child : fs::directory_iterator(skills_dir, ec)) {
      if (ec) break;
      if (!child.is_directory(ec)) continue;
      const fs::path file = child.path() / "SKILL.md";
      if (!fs::is_regular_file(file, ec)) continue;

      std::string text;
      if (!ReadFile(file, text)) {
        snapshot.diagnostics.push_back(
            {"warning", "read-failed", "cannot read " + file.string(), root.id, file.string()});
        continue;
      }
      Entry entry;
      std::string body;
      std::string error;
      if (!SplitFrontmatter(text, entry.frontmatter, body, error)) {
        snapshot.diagnostics.push_back(
            {"warning", "invalid-frontmatter", error, root.id, file.string()});
        continue;
      }
      entry.name = SkillName(child.path(), entry.frontmatter);
      if (entry.name.empty()) {
        snapshot.diagnostics.push_back(
            {"warning", "missing-name", "skill has no name.", root.id, file.string()});
        continue;
      }
      auto title = entry.frontmatter.find("title");
      auto description = entry.frontmatter.find("description");
      entry.title = title != entry.frontmatter.end() ? title->second : entry.name;
      const char* data_dir = std::getenv("MINIMAX_DATA_DIR");
      const std::string data_dir_value = data_dir != nullptr ? data_dir : "";
      entry.description = ResolveContentVariables(
          description != entry.frontmatter.end() ? description->second : "", data_dir_value);
      entry.first_description_line = FirstNonEmptyLine(entry.description);
      entry.content = ResolveContentVariables(body, data_dir_value);
      entry.location = file;
      entry.skill_dir = child.path();
      entry.root_id = root.id;
      entry.root_kind = root.kind;
      entry.root_priority = root.priority;
      entry.id = std::string(SourceKindName(root.kind)) + ":" + entry.name;
      entry.size = fs::file_size(file, ec);
      snapshot.entries.push_back(std::move(entry));
    }
  }

  auto compare = [](const Entry& left, const Entry& right) {
    const int rank = SourceRank(left.root_kind) - SourceRank(right.root_kind);
    if (rank != 0) return rank < 0;
    if (left.root_priority != right.root_priority) return left.root_priority > right.root_priority;
    if (left.name != right.name) return left.name < right.name;
    return left.location.generic_string() < right.location.generic_string();
  };
  std::sort(snapshot.entries.begin(), snapshot.entries.end(), compare);

  std::map<std::string, std::size_t> winner_index;
  for (const Entry& entry : snapshot.entries) {
    auto it = winner_index.find(entry.name);
    if (it == winner_index.end()) {
      winner_index[entry.name] = snapshot.winners.size();
      snapshot.winners.push_back(Winner{entry, {}});
      continue;
    }
    snapshot.winners[it->second].losers.push_back(entry);
    snapshot.losers.push_back(entry);
  }
  std::sort(snapshot.winners.begin(), snapshot.winners.end(),
            [&](const Winner& left, const Winner& right) { return compare(left.entry, right.entry); });

  snapshot_ = std::move(snapshot);
  loaded_ = true;
  return snapshot_;
}

const Snapshot& Registry::Current() {
  if (!loaded_) Refresh();
  return snapshot_;
}

const Entry* Registry::Find(const std::string& name) const {
  if (!loaded_) return nullptr;
  for (const Winner& winner : snapshot_.winners) {
    if (winner.entry.name == name) return &winner.entry;
  }
  return nullptr;
}

}  // namespace mcode::agent_modules::skills
