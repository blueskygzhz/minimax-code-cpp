#pragma once

// Reminder provider contract. Mirrors packages/agent-modules/system-reminder/
// src/types.ts for the headless subset.

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace mcode::agent_modules::system_reminder {

enum class Role { kUser, kAgent };

struct SessionInfo {
  std::string session_id;
  std::string agent_name = "MiniMax Code";
  std::string workspace_dir;
  std::string permission_mode;
  std::string context_mode;
};

struct ReminderInput {
  SessionInfo session;
  int turn_index = 1;
  std::string message;
};

using ProviderFn = std::function<std::optional<std::string>(const ReminderInput&)>;

struct NamedProvider {
  std::string name;
  ProviderFn fn;
  bool critical = false;
};

}  // namespace mcode::agent_modules::system_reminder
