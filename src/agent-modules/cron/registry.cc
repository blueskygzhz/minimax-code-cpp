#include "agent-modules/cron/registry.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <system_error>

#include <nlohmann/json.hpp>

#include "agent-modules/cron/schedule.h"
#include "agent-runtime/types.h"
#include "shared/uuid.h"

namespace mcode::agent_modules::cron {
namespace fs = std::filesystem;

namespace {

nlohmann::json ToJson(const Entry& entry) {
  return nlohmann::json{{"id", entry.id},
                        {"schedule", entry.schedule},
                        {"prompt", entry.prompt},
                        {"sessionMode", SessionModeName(entry.session_mode)},
                        {"sessionId", entry.session_id},
                        {"keepSessions", entry.keep_sessions},
                        {"enabled", entry.enabled},
                        {"workspace", entry.workspace},
                        {"createdAt", entry.created_at},
                        {"updatedAt", entry.updated_at},
                        {"lastRunAt", entry.last_run_at}};
}

Entry FromJson(const nlohmann::json& value) {
  Entry entry;
  entry.id = value.value("id", std::string());
  entry.schedule = value.value("schedule", std::string());
  entry.prompt = value.value("prompt", std::string());
  ParseSessionMode(value.value("sessionMode", std::string("new")), entry.session_mode);
  entry.session_id = value.value("sessionId", std::string());
  entry.keep_sessions = value.value("keepSessions", 3);
  entry.enabled = value.value("enabled", true);
  entry.workspace = value.value("workspace", std::string());
  entry.created_at = value.value("createdAt", std::int64_t{0});
  entry.updated_at = value.value("updatedAt", std::int64_t{0});
  entry.last_run_at = value.value("lastRunAt", std::int64_t{0});
  return entry;
}

}  // namespace

const char* SessionModeName(SessionMode mode) {
  switch (mode) {
    case SessionMode::kRoot:
      return "root";
    case SessionMode::kSessionId:
      return "sessionId";
    case SessionMode::kNew:
      return "new";
  }
  return "new";
}

bool ParseSessionMode(const std::string& text, SessionMode& out) {
  // The legacy on-disk alias `main` normalizes to `root`.
  if (text == "root" || text == "main") return out = SessionMode::kRoot, true;
  if (text == "sessionId") return out = SessionMode::kSessionId, true;
  if (text == "new") return out = SessionMode::kNew, true;
  return false;
}

std::string NewEntryId() { return "cron_" + shared::NewUuid(); }

Registry::Registry(fs::path file) : file_(std::move(file)) {}

bool Registry::Load(std::vector<Entry>& out, std::string& error) const {
  out.clear();
  std::error_code ec;
  if (!fs::exists(file_, ec)) return true;
  std::ifstream in(file_, std::ios::binary);
  if (!in) {
    error = "cannot read " + file_.string();
    return false;
  }
  nlohmann::json document = nlohmann::json::parse(in, nullptr, false);
  if (document.is_discarded() || !document.is_array()) {
    error = file_.string() + ": expected a JSON array of cron entries";
    return false;
  }
  for (const nlohmann::json& item : document) {
    if (item.is_object()) out.push_back(FromJson(item));
  }
  return true;
}

bool Registry::Save(const std::vector<Entry>& entries, std::string& error) const {
  std::error_code ec;
  fs::create_directories(file_.parent_path(), ec);
  nlohmann::json document = nlohmann::json::array();
  for (const Entry& entry : entries) document.push_back(ToJson(entry));
  const fs::path temp = file_.parent_path() / (file_.filename().string() + ".tmp");
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
      error = "cannot write " + temp.string();
      return false;
    }
    out << document.dump(2) << "\n";
  }
  fs::rename(temp, file_, ec);
  if (ec) {
    error = "cannot replace " + file_.string() + ": " + ec.message();
    return false;
  }
  return true;
}

bool Registry::Upsert(const Entry& entry, std::string& error) {
  std::vector<Entry> entries;
  if (!Load(entries, error)) return false;
  Entry updated = entry;
  const std::int64_t now = agent_runtime::NowMillis();
  if (updated.created_at == 0) updated.created_at = now;
  updated.updated_at = now;
  if (updated.id.empty()) updated.id = NewEntryId();
  bool replaced = false;
  for (Entry& existing : entries) {
    if (existing.id == updated.id) {
      updated.created_at = existing.created_at;
      updated.last_run_at = existing.last_run_at;
      existing = updated;
      replaced = true;
      break;
    }
  }
  if (!replaced) entries.push_back(updated);
  return Save(entries, error);
}

bool Registry::Remove(const std::string& id, std::string& error) {
  std::vector<Entry> entries;
  if (!Load(entries, error)) return false;
  const std::size_t before = entries.size();
  entries.erase(std::remove_if(entries.begin(), entries.end(),
                               [&id](const Entry& entry) { return entry.id == id; }),
                entries.end());
  if (entries.size() == before) {
    error = "unknown cron task " + id;
    return false;
  }
  return Save(entries, error);
}

bool Registry::SetEnabled(const std::string& id, bool enabled, std::string& error) {
  std::vector<Entry> entries;
  if (!Load(entries, error)) return false;
  for (Entry& entry : entries) {
    if (entry.id != id) continue;
    entry.enabled = enabled;
    entry.updated_at = agent_runtime::NowMillis();
    return Save(entries, error);
  }
  error = "unknown cron task " + id;
  return false;
}

bool Registry::Due(std::int64_t now_ms, std::vector<Entry>& out, std::string& error) const {
  out.clear();
  std::vector<Entry> entries;
  if (!Load(entries, error)) return false;
  constexpr std::int64_t kMinute = 60 * 1000;
  for (const Entry& entry : entries) {
    if (!entry.enabled) continue;
    Schedule schedule;
    std::string parse_error;
    if (!ParseSchedule(entry.schedule, schedule, parse_error)) continue;
    const std::int64_t anchor = std::max(entry.last_run_at, entry.created_at);
    std::optional<std::int64_t> next = NextRunAfter(schedule, anchor);
    if (!next || *next > now_ms) continue;
    if (entry.last_run_at != 0 && now_ms - entry.last_run_at < kMinute) continue;
    out.push_back(entry);
  }
  return true;
}

}  // namespace mcode::agent_modules::cron
