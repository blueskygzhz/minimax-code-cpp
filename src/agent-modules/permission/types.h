#pragma once

// Permission model shared by the engine, the rule store and the tool checkers.
// Mirrors packages/agent-modules/permission/src/types.ts and
// packages/local-runtime/src/permissions/rule-model.ts.

#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace mcode::agent_modules::permission {

enum class Behavior { kAllow, kDeny, kAsk };
enum class Mode { kDefault, kAcceptEdits, kBypassPermissions, kAuto, kDontAsk, kOff };
enum class RuleSource { kGlobal, kAgent, kSession };
enum class MatcherKind { kTool, kCommand, kPath };
enum class RuleAction { kRead, kWrite, kDelete, kExecute, kNetwork };

const char* BehaviorName(Behavior behavior);
bool ParseBehavior(const std::string& text, Behavior& out);
const char* ModeName(Mode mode);
bool ParseMode(const std::string& text, Mode& out);
const char* RuleSourceName(RuleSource source);

struct Matcher {
  MatcherKind kind = MatcherKind::kTool;
  std::string pattern;
  std::vector<RuleAction> actions;
};

struct RuleValue {
  std::string tool_name;
  std::string rule_content;
  Matcher matcher;
};

struct Rule {
  RuleSource source = RuleSource::kGlobal;
  Behavior behavior = Behavior::kAllow;
  RuleValue value;
  std::string destination;  // "global", an agent name or a session id
};

// Result of one permission check. `reason` is shown to the model when the
// call is refused.
struct Decision {
  Behavior behavior = Behavior::kAsk;
  std::string reason_type;  // rule | safetyCheck | pathValidation | mode | sensitivePath
  std::string reason;
  bool bypass_immune = false;
};

struct Context {
  Mode mode = Mode::kDefault;
  std::filesystem::path working_directory;
  std::filesystem::path data_dir;
  std::filesystem::path home_dir;
  std::string agent_name = "MiniMax Code";
  std::string session_id;
  std::vector<std::filesystem::path> allowed_working_paths;
  std::vector<std::filesystem::path> trusted_write_paths;
};

// VCS metadata and secret-bearing paths shared by the fs checker, grep and
// glob (packages/shared/src/sensitive-paths.ts).
bool IsSensitivePath(const std::string& path);

// Files whose modification requires explicit approval
// (packages/agent-modules/permission/src/tools/fs-permission.ts).
bool IsDangerousFile(const std::string& path);

}  // namespace mcode::agent_modules::permission
