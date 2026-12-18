#include "agent-modules/bunny/workline_store.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string_view>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "shared/jsonl.h"
#include "shared/strings.h"
#include "shared/uuid.h"

namespace mcode::agent_modules::bunny {
namespace fs = std::filesystem;

namespace {

constexpr const char* kIndexFile = "index.json";
constexpr const char* kContextFile = "context.md";
constexpr std::string_view kGoalOpen = "<goal>";
constexpr std::string_view kGoalClose = "</goal>";
constexpr std::string_view kRevisionOpen = "<revision>";
constexpr std::string_view kRevisionClose = "</revision>";
constexpr std::string_view kSummaryOpen = "<summary>";
constexpr std::string_view kSummaryClose = "</summary>";

// Every WorklineStore of the process reads and rewrites the same files, so each public operation
// holds this lock for its whole read-modify-write.
std::mutex& StoreMutex() {
  static std::mutex mutex;
  return mutex;
}

shared::Error Fail(const char* code, std::string message) {
  return shared::RuntimeError(code, std::move(message));
}

bool IsBlank(const std::string& value) { return shared::Trim(value).empty(); }

// The space id is a UUID in the 8-4-4-4-12 hex form; it is also the directory name, so anything
// that could leave the spaces directory ("..", "/", "\\") is refused by the same check.
bool IsValidSpaceId(const std::string& id) {
  if (id.size() != 36) return false;
  for (std::size_t i = 0; i < id.size(); ++i) {
    const char c = id[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') return false;
    } else if (!std::isxdigit(static_cast<unsigned char>(c))) {
      return false;
    }
  }
  return true;
}

// Free text stored in context.md: C0 control characters are refused except newline and tab, and
// the closing tag of the block is refused because it would end the block early.
bool CheckText(const char* field, const std::string& value, std::string_view closing_tag,
               shared::Error& error) {
  for (char c : value) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 && c != '\n' && c != '\t') {
      error = Fail("INVALID_ARGUMENT", std::string(field) + " contains a control character");
      return false;
    }
  }
  if (value.find(closing_tag) != std::string::npos) {
    error = Fail("INVALID_ARGUMENT",
                 std::string(field) + " must not contain " + std::string(closing_tag));
    return false;
  }
  return true;
}

// <tag>\n<body>\n</tag>, or <tag></tag> for an empty body.
std::string Wrap(std::string_view open, std::string_view close, const std::string& body) {
  if (body.empty()) return std::string(open) + std::string(close);
  return std::string(open) + "\n" + body + "\n" + std::string(close);
}

// Removes the single line break Wrap added on each side; the body itself is kept as written.
std::string Unwrap(const std::string& inner) {
  std::string out = inner;
  if (!out.empty() && out.front() == '\n') out.erase(0, 1);
  if (!out.empty() && out.back() == '\n') out.pop_back();
  return out;
}

std::string RenderContext(const WorklineContext& context) {
  return Wrap(kGoalOpen, kGoalClose, context.goal) + "\n" + std::string(kRevisionOpen) +
         std::to_string(context.revision) + std::string(kRevisionClose) + "\n" +
         Wrap(kSummaryOpen, kSummaryClose, context.summary) + "\n";
}

bool ParseContext(const std::string& text, WorklineContext& out, shared::Error& error) {
  const auto corrupt = [&error](std::string_view what) {
    error = Fail("CONTEXT_CORRUPT", "context.md has no readable " + std::string(what));
    return false;
  };
  const std::size_t goal_open = text.find(kGoalOpen);
  if (goal_open == std::string::npos) return corrupt("<goal>");
  const std::size_t goal_start = goal_open + kGoalOpen.size();
  const std::size_t goal_close = text.find(kGoalClose, goal_start);
  if (goal_close == std::string::npos) return corrupt("</goal>");
  const std::size_t revision_open =
      text.find(kRevisionOpen, goal_close + kGoalClose.size());
  if (revision_open == std::string::npos) return corrupt("<revision>");
  const std::size_t revision_start =
      revision_open + kRevisionOpen.size();
  const std::size_t revision_close = text.find(kRevisionClose, revision_start);
  if (revision_close == std::string::npos) return corrupt("</revision>");
  const std::string revision_text =
      shared::Trim(text.substr(revision_start, revision_close - revision_start));
  if (revision_text.empty() || revision_text.size() > 18 ||
      !std::all_of(revision_text.begin(), revision_text.end(),
                   [](char c) { return c >= '0' && c <= '9'; })) {
    error = Fail("CONTEXT_CORRUPT", "context.md has an invalid revision");
    return false;
  }
  const std::size_t summary_open =
      text.find(kSummaryOpen, revision_close + kRevisionClose.size());
  if (summary_open == std::string::npos) return corrupt("<summary>");
  const std::size_t summary_start = summary_open + kSummaryOpen.size();
  const std::size_t summary_close = text.find(kSummaryClose, summary_start);
  if (summary_close == std::string::npos) return corrupt("</summary>");

  out.goal = Unwrap(text.substr(goal_start, goal_close - goal_start));
  out.revision = std::stoll(revision_text);
  out.summary = Unwrap(text.substr(summary_start, summary_close - summary_start));
  return true;
}

bool ReadFileText(const fs::path& file, std::string& out) {
  std::ifstream in(file, std::ios::binary);
  if (!in) return false;
  out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return !in.bad();
}

// Reads index.json; a missing index is an empty store.
bool ReadIndex(const fs::path& root, std::vector<WorklineSummary>& out, shared::Error& error) {
  out.clear();
  const fs::path file = root / kIndexFile;
  std::error_code ec;
  const bool present = fs::exists(file, ec);
  if (ec) {
    error = Fail("STORAGE_ERROR", "cannot inspect " + file.string() + ": " + ec.message());
    return false;
  }
  if (!present) return true;

  std::string text;
  if (!ReadFileText(file, text)) {
    error = Fail("STORAGE_ERROR", "cannot read " + file.string());
    return false;
  }
  const nlohmann::json document = nlohmann::json::parse(text, nullptr, false);
  if (document.is_discarded() || !document.is_object() || !document.contains("spaces") ||
      !document["spaces"].is_array()) {
    error = Fail("INDEX_CORRUPT", file.string() + " is not a space index");
    return false;
  }
  for (const auto& entry : document["spaces"]) {
    if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_string() ||
        !entry.contains("name") || !entry["name"].is_string() ||
        !IsValidSpaceId(entry["id"].get<std::string>())) {
      error = Fail("INDEX_CORRUPT", file.string() + " has an invalid space entry");
      return false;
    }
    out.push_back(WorklineSummary{entry["id"].get<std::string>(), entry["name"].get<std::string>()});
  }
  return true;
}

bool WriteIndex(const fs::path& root, const std::vector<WorklineSummary>& spaces,
                shared::Error& error) {
  nlohmann::json entries = nlohmann::json::array();
  for (const WorklineSummary& space : spaces) {
    entries.push_back({{"id", space.id}, {"name", space.name}});
  }
  const nlohmann::json document{{"version", 1}, {"spaces", entries}};
  std::string message;
  if (!shared::WriteFileAtomic(root / kIndexFile, document.dump(2) + "\n", message)) {
    error = Fail("STORAGE_ERROR", message);
    return false;
  }
  return true;
}

bool FindSpace(const std::vector<WorklineSummary>& spaces, const std::string& id) {
  return std::any_of(spaces.begin(), spaces.end(),
                     [&id](const WorklineSummary& space) { return space.id == id; });
}

// Reads the space's context.md; the space must be listed in the index.
bool LoadContext(const fs::path& root, const std::string& id, WorklineContext& out,
                 shared::Error& error) {
  if (!IsValidSpaceId(id)) {
    error = Fail("INVALID_ARGUMENT", "space id must be a UUID");
    return false;
  }
  std::vector<WorklineSummary> spaces;
  if (!ReadIndex(root, spaces, error)) return false;
  if (!FindSpace(spaces, id)) {
    error = Fail("NOT_FOUND", "no space " + id);
    return false;
  }
  std::string text;
  const fs::path file = root / id / kContextFile;
  if (!ReadFileText(file, text)) {
    error = Fail("CONTEXT_UNREADABLE", "cannot read " + file.string());
    return false;
  }
  return ParseContext(text, out, error);
}

}  // namespace

WorklineStore::WorklineStore(fs::path root) : root_(std::move(root)) {}

bool WorklineStore::Create(const std::string& name, const std::string& goal, std::string& out_id,
                           shared::Error& error) {
  if (IsBlank(name)) {
    error = Fail("INVALID_ARGUMENT", "space name must not be blank");
    return false;
  }
  if (IsBlank(goal)) {
    error = Fail("INVALID_ARGUMENT", "space goal must not be blank");
    return false;
  }
  if (!CheckText("goal", goal, kGoalClose, error)) return false;

  std::lock_guard<std::mutex> lock(StoreMutex());
  std::vector<WorklineSummary> spaces;
  if (!ReadIndex(root_, spaces, error)) return false;

  std::error_code ec;
  fs::create_directories(root_, ec);
  if (ec) {
    error = Fail("STORAGE_ERROR", "cannot create " + root_.string() + ": " + ec.message());
    return false;
  }

  // A fresh UUID names a fresh directory; a collision is retried rather than reused.
  std::string id;
  fs::path directory;
  for (int attempt = 0; attempt < 8 && directory.empty(); ++attempt) {
    const std::string candidate = shared::NewUuid();
    const fs::path path = root_ / candidate;
    ec.clear();
    const bool created = fs::create_directory(path, ec);
    if (ec) {
      error = Fail("STORAGE_ERROR", "cannot create " + path.string() + ": " + ec.message());
      return false;
    }
    if (created) {
      id = candidate;
      directory = path;
    }
  }
  if (directory.empty()) {
    error = Fail("STORAGE_ERROR", "cannot allocate a new space directory");
    return false;
  }

  WorklineContext context;
  context.goal = goal;
  context.revision = 0;
  std::string message;
  if (!shared::WriteFileAtomic(directory / kContextFile, RenderContext(context), message)) {
    fs::remove_all(directory, ec);
    error = Fail("STORAGE_ERROR", message);
    return false;
  }

  // The space exists only once the index lists it, so a failed index write removes the directory.
  spaces.push_back(WorklineSummary{id, name});
  if (!WriteIndex(root_, spaces, error)) {
    fs::remove_all(directory, ec);
    return false;
  }
  out_id = id;
  return true;
}

bool WorklineStore::ReadContext(const std::string& id, WorklineContext& out,
                                shared::Error& error) const {
  std::lock_guard<std::mutex> lock(StoreMutex());
  return LoadContext(root_, id, out, error);
}

bool WorklineStore::WriteContext(const std::string& id, std::int64_t expected_revision,
                                 const std::string& summary, std::int64_t& out_revision,
                                 shared::Error& error) {
  if (!CheckText("summary", summary, kSummaryClose, error)) return false;

  std::lock_guard<std::mutex> lock(StoreMutex());
  WorklineContext context;
  if (!LoadContext(root_, id, context, error)) return false;
  if (context.revision != expected_revision) {
    error = Fail("REVISION_CONFLICT",
                 "space " + id + " is at revision " + std::to_string(context.revision) +
                     ", the write expected " + std::to_string(expected_revision));
    return false;
  }
  context.summary = summary;
  context.revision += 1;
  std::string message;
  if (!shared::WriteFileAtomic(root_ / id / kContextFile, RenderContext(context), message)) {
    error = Fail("STORAGE_ERROR", message);
    return false;
  }
  out_revision = context.revision;
  return true;
}

bool WorklineStore::List(std::vector<WorklineSummary>& out, shared::Error& error) const {
  std::lock_guard<std::mutex> lock(StoreMutex());
  return ReadIndex(root_, out, error);
}

}  // namespace mcode::agent_modules::bunny
