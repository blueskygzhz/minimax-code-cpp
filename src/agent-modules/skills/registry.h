#pragma once

// Skill discovery. Mirrors packages/agent-modules/skills/src/registry.ts for
// the headless subset: scan each root for `<dir>/SKILL.md`, parse the
// frontmatter, resolve `{{DATA_DIR}}`, and keep one winner per skill name by
// source tier and priority.

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mcode::agent_modules::skills {

enum class SourceKind { kProject, kWorkspace, kAgent, kGlobal, kUser, kBuiltin };

const char* SourceKindName(SourceKind kind);

// Lower rank wins. project > workspace > agent > global > user > builtin.
int SourceRank(SourceKind kind);

struct SourceRoot {
  std::string id;
  SourceKind kind = SourceKind::kWorkspace;
  std::filesystem::path root_path;
  int priority = 0;
};

struct Entry {
  std::string id;
  std::string name;
  std::string title;
  std::string description;
  std::string first_description_line;
  std::string content;
  std::filesystem::path location;
  std::filesystem::path skill_dir;
  std::string root_id;
  SourceKind root_kind = SourceKind::kWorkspace;
  int root_priority = 0;
  std::map<std::string, std::string> frontmatter;
  std::uintmax_t size = 0;
};

struct Diagnostic {
  std::string level;  // "warning" | "error"
  std::string code;
  std::string message;
  std::string root_id;
  std::string location;
};

struct Winner {
  Entry entry;
  std::vector<Entry> losers;
};

struct Snapshot {
  int version = 0;
  std::vector<SourceRoot> roots;
  std::vector<Entry> entries;
  std::vector<Winner> winners;
  std::vector<Entry> losers;
  std::vector<Diagnostic> diagnostics;
};

class Registry {
 public:
  explicit Registry(std::vector<SourceRoot> roots);

  // Re-scans every root. Missing roots are fine and produce no diagnostic.
  Snapshot Refresh();

  // The latest snapshot, refreshing on first use.
  const Snapshot& Current();

  // Winner by skill name.
  const Entry* Find(const std::string& name) const;

 private:
  std::vector<SourceRoot> roots_;
  Snapshot snapshot_;
  bool loaded_ = false;
};

// Replaces {{DATA_DIR}} with the configured data directory (when set).
std::string ResolveContentVariables(const std::string& content,
                                    const std::string& data_dir);

// Parses `key: value` frontmatter between leading `---` fences; body is the
// remainder of the file.
bool SplitFrontmatter(const std::string& text, std::map<std::string, std::string>& out,
                      std::string& body, std::string& error);

}  // namespace mcode::agent_modules::skills
