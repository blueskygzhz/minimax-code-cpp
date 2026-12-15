#pragma once

// One goal per Session, persisted as JSON. Mirrors the codex-style
// `thread_goals` row of packages/agent-modules/goal/src/store-port.ts:
// `create_goal` replaces the previous goal only when it is complete.

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>

#include "agent-modules/goal/goal.h"

namespace mcode::agent_modules::goal {

class Store {
 public:
  explicit Store(std::filesystem::path file);

  bool Get(const std::string& session_id, Goal& out, std::string& error) const;
  bool Put(const Goal& goal, std::string& error);

  // A new goal replaces the stored one only when the stored goal is complete.
  bool Create(const std::string& session_id, const std::string& objective,
              std::int64_t token_budget, Goal& out, std::string& error_code,
              std::string& error);

  // Applies `action` to the session's goal and persists the result.
  bool Apply(const std::string& session_id, Action action, std::int64_t token_delta,
             Goal& out, std::string& error_code, std::string& error);

  bool Clear(const std::string& session_id, std::string& error);

  const std::filesystem::path& file() const { return file_; }

 private:
  bool Load(std::map<std::string, Goal>& out, std::string& error) const;
  bool Save(const std::map<std::string, Goal>& goals, std::string& error) const;

  std::filesystem::path file_;
};

std::string NewGoalId();

}  // namespace mcode::agent_modules::goal
