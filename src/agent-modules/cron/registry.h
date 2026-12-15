#pragma once

// Cron task records and their JSON-file registry. Mirrors the persisted
// shape of packages/agent-modules/cron/src/registry.ts for the headless
// subset: one entry per scheduled prompt, at most one goal-free run each.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace mcode::agent_modules::cron {

enum class SessionMode { kRoot, kSessionId, kNew };

const char* SessionModeName(SessionMode mode);
bool ParseSessionMode(const std::string& text, SessionMode& out);

struct Entry {
  std::string id;
  std::string schedule;          // five-field cron expression
  std::string prompt;
  SessionMode session_mode = SessionMode::kNew;
  std::string session_id;        // when session_mode == kSessionId
  int keep_sessions = 3;         // when session_mode == kNew; -1 keeps all
  bool enabled = true;
  std::string workspace;
  std::int64_t created_at = 0;
  std::int64_t updated_at = 0;
  std::int64_t last_run_at = 0;
};

class Registry {
 public:
  explicit Registry(std::filesystem::path file);

  // Reads every entry; a missing file is empty, a corrupt file fails.
  bool Load(std::vector<Entry>& out, std::string& error) const;
  bool Save(const std::vector<Entry>& entries, std::string& error) const;

  bool Upsert(const Entry& entry, std::string& error);
  bool Remove(const std::string& id, std::string& error);
  bool SetEnabled(const std::string& id, bool enabled, std::string& error);

  // Entries whose first run after `now_ms` is already due. A task never runs
  // twice in the same minute.
  bool Due(std::int64_t now_ms, std::vector<Entry>& out, std::string& error) const;

  const std::filesystem::path& file() const { return file_; }

 private:
  std::filesystem::path file_;
};

std::string NewEntryId();

}  // namespace mcode::agent_modules::cron
