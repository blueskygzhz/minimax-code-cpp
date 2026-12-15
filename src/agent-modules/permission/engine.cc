#include "agent-modules/permission/engine.h"

#include <algorithm>
#include <system_error>

#include "agent-modules/permission/bash_safety.h"
#include "agent-modules/permission/rule_model.h"
#include "shared/strings.h"

namespace mcode::agent_modules::permission {
namespace fs = std::filesystem;

namespace {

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

fs::path ResolvePath(const fs::path& workspace, const std::string& path) {
  fs::path candidate(path);
  if (candidate.is_absolute()) return candidate.lexically_normal();
  return (workspace / candidate).lexically_normal();
}

std::string PathArgument(const nlohmann::json& input) {
  if (!input.is_object()) return "";
  for (const char* key : {"path", "file_path", "filePath"}) {
    if (input.contains(key) && input[key].is_string()) {
      return input[key].get<std::string>();
    }
  }
  return "";
}

bool IsFsTool(const std::string& tool) {
  return tool == "read" || tool == "write" || tool == "edit" || tool == "apply_patch" ||
         tool == "glob" || tool == "grep" || tool == "list";
}

bool IsWriteTool(const std::string& tool) {
  return tool == "write" || tool == "edit" || tool == "apply_patch";
}

Decision Make(Behavior behavior, const std::string& type, const std::string& reason,
              bool bypass_immune = false) {
  Decision decision;
  decision.behavior = behavior;
  decision.reason_type = type;
  decision.reason = reason;
  decision.bypass_immune = bypass_immune;
  return decision;
}

}  // namespace

Engine::Engine(std::vector<Rule> rules, Context context)
    : rules_(std::move(rules)), context_(std::move(context)) {}

Mode ModeFromPolicy(const std::string& policy) {
  if (policy == "smart" || policy == "auto") return Mode::kAuto;
  if (policy == "full" || policy == "bypassPermissions") return Mode::kBypassPermissions;
  if (policy == "off") return Mode::kOff;
  if (policy == "default" || policy == "ask") return Mode::kDefault;
  if (policy == "acceptEdits") return Mode::kAcceptEdits;
  if (policy == "dontAsk") return Mode::kDontAsk;
  return Mode::kAuto;
}

std::string AskRefusal(const Decision& decision) {
  std::string text = "Permission denied";
  if (!decision.reason.empty()) text += ": " + decision.reason;
  text += ". Approval requires an interactive host; run with --permission full to override.";
  return text;
}

Decision Engine::Check(const std::string& tool_name, const nlohmann::json& input) const {
  const Rule* rule = SelectMatchingRule(rules_, tool_name, input, context_.working_directory);
  if (rule != nullptr && rule->behavior == Behavior::kDeny) {
    return Make(Behavior::kDeny, "rule",
                std::string("Denied by ") + RuleSourceName(rule->source) + " permission rule " +
                    SerializeRuleValue(rule->value),
                true);
  }
  if (context_.mode == Mode::kOff) {
    return Make(Behavior::kAllow, "mode", "Permission checks are off.");
  }
  if (rule != nullptr && rule->behavior == Behavior::kAsk) {
    return Make(Behavior::kAsk, "rule",
                std::string("Matched ") + RuleSourceName(rule->source) + " permission rule " +
                    SerializeRuleValue(rule->value));
  }
  if (context_.mode == Mode::kBypassPermissions) {
    return Make(Behavior::kAllow, "mode", "Permission mode bypassPermissions allows the call.");
  }
  if (rule != nullptr && rule->behavior == Behavior::kAllow) {
    return Make(Behavior::kAllow, "rule",
                std::string("Matched ") + RuleSourceName(rule->source) + " permission rule " +
                    SerializeRuleValue(rule->value));
  }

  if (IsFsTool(tool_name)) return CheckFs(tool_name, input);
  if (tool_name == "bash") return CheckBash(input);
  return CheckGeneric(tool_name);
}

Decision Engine::CheckFs(const std::string& tool_name, const nlohmann::json& input) const {
  const std::string raw = PathArgument(input);
  if (raw.empty()) {
    // grep/glob without a path search the workspace.
    return Make(Behavior::kAllow, "pathValidation", "No path argument.");
  }
  if (IsSensitivePath(raw) || IsSensitivePath(ResolvePath(context_.working_directory, raw).generic_string())) {
    return Make(Behavior::kDeny, "sensitivePath",
                "The path matches the sensitive-file deny list: " + raw, true);
  }
  const fs::path resolved = ResolvePath(context_.working_directory, raw);
  bool allowed_root = IsWithin(context_.working_directory, resolved);
  for (const fs::path& root : context_.allowed_working_paths) {
    if (IsWithin(root, resolved)) allowed_root = true;
  }
  if (IsWriteTool(tool_name)) {
    if (IsDangerousFile(raw)) {
      return Make(Behavior::kAsk, "safetyCheck",
                  "Writing " + raw + " requires explicit approval (shell or credential file).");
    }
    if (!allowed_root) {
      return Make(Behavior::kAsk, "pathValidation",
                  raw + " is outside the workspace.");
    }
    return Make(Behavior::kAllow, "pathValidation", "Write is inside the workspace.");
  }
  // Reads outside the workspace are allowed unless sensitive; the reference
  // asks, but a headless Run cannot approve and read-only access is bounded by
  // the sensitive list.
  return Make(Behavior::kAllow, "pathValidation", "Read is allowed.");
}

Decision Engine::CheckBash(const nlohmann::json& input) const {
  std::string command;
  if (input.is_object() && input.contains("command") && input["command"].is_string()) {
    command = input["command"].get<std::string>();
  }
  if (shared::Trim(command).empty()) {
    return Make(Behavior::kAllow, "safetyCheck", "Empty command.");
  }
  if (IsDangerousCommand(command)) {
    return Make(Behavior::kDeny, "safetyCheck",
                "The command matches the destructive-command deny list.", true);
  }
  for (const std::string& target : WriteTargets(command)) {
    if (target.empty() || target == "/dev/null") continue;
    if (IsSensitivePath(target)) {
      return Make(Behavior::kDeny, "sensitivePath",
                  "The command writes to a sensitive path: " + target, true);
    }
    const fs::path resolved = ResolvePath(context_.working_directory, target);
    bool allowed_root = IsWithin(context_.working_directory, resolved);
    for (const fs::path& root : context_.allowed_working_paths) {
      if (IsWithin(root, resolved)) allowed_root = true;
    }
    if (!allowed_root) {
      return Make(Behavior::kAsk, "pathValidation",
                  "The command writes outside the workspace: " + target);
    }
  }

  const std::string first = FirstCommandWord(command);
  const bool safe = IsSafeFirstWord(first);
  if (context_.mode == Mode::kDefault || context_.mode == Mode::kAcceptEdits ||
      context_.mode == Mode::kDontAsk) {
    if (!safe) {
      return Make(Behavior::kAsk, "safetyCheck",
                  "The command \"" + first + "\" is not on the read-only allow list.");
    }
  }
  // The auto policy is a deterministic approximation of the reference
  // classifier: destructive commands are denied above, everything else runs.
  return Make(Behavior::kAllow, "mode",
              safe ? "Read-only command on the safe list." : "Auto policy allows the command.");
}

Decision Engine::CheckGeneric(const std::string& tool_name) const {
  if (context_.mode == Mode::kDefault || context_.mode == Mode::kAcceptEdits ||
      context_.mode == Mode::kDontAsk) {
    return Make(Behavior::kAsk, "safetyCheck",
                "No permission checker is registered for " + tool_name + ".");
  }
  return Make(Behavior::kAllow, "mode", "No local permission checker for " + tool_name + ".");
}

}  // namespace mcode::agent_modules::permission
