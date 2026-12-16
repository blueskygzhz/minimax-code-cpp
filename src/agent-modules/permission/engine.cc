#include "agent-modules/permission/engine.h"

#include <algorithm>
#include <system_error>
#include <vector>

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

bool CanonicalizePath(const fs::path &path, fs::path &canonical) {
  std::error_code ec;
  canonical = fs::weakly_canonical(path, ec);
  return !ec;
}

bool ResolvePathIdentities(const fs::path &path,
                           std::vector<fs::path> &identities) {
  identities = {path.lexically_normal()};
  fs::path current = identities.front();
  for (std::size_t hop = 0; hop < 40; ++hop) {
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(current, ec);
    if (ec || !fs::is_symlink(status))
      break;

    const fs::path target = fs::read_symlink(current, ec);
    if (ec)
      return false;
    current = (target.is_absolute() ? target : current.parent_path() / target)
                  .lexically_normal();
    if (std::find(identities.begin(), identities.end(), current) !=
        identities.end())
      return false;
    identities.push_back(current);
  }

  std::error_code ec;
  const fs::file_status status = fs::symlink_status(current, ec);
  if (!ec && fs::is_symlink(status))
    return false;

  fs::path canonical;
  if (!CanonicalizePath(path, canonical))
    return false;
  if (std::find(identities.begin(), identities.end(), canonical) ==
      identities.end()) {
    identities.push_back(std::move(canonical));
  }
  return true;
}

bool IsWithinAnyAllowedRoot(const fs::path &path, const Context &context) {
  std::vector<fs::path> roots;
  if (!context.working_directory.empty())
    roots.push_back(context.working_directory);
  for (const fs::path &root : context.allowed_working_paths) {
    if (!root.empty())
      roots.push_back(root);
  }
  for (const fs::path &root : roots) {
    if (IsWithin(root, path))
      return true;
    fs::path canonical_root;
    if (CanonicalizePath(root, canonical_root) &&
        IsWithin(canonical_root, path))
      return true;
  }
  return false;
}

bool AreWithinAllowedRoots(const std::vector<fs::path> &identities,
                           const Context &context) {
  return std::all_of(identities.begin(), identities.end(),
                     [&](const fs::path &identity) {
                       return IsWithinAnyAllowedRoot(identity, context);
                     });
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
  const bool has_checker = IsFsTool(tool_name) || tool_name == "bash";
  Decision checker;
  if (IsFsTool(tool_name)) {
    checker = CheckFs(tool_name, input);
  } else if (tool_name == "bash") {
    checker = CheckBash(input);
  }
  // Host-level checker denials remain authoritative even when ordinary
  // permission enforcement is disabled.
  if (has_checker && checker.behavior == Behavior::kDeny) return checker;
  if (context_.mode == Mode::kOff) {
    return Make(Behavior::kAllow, "mode", "Permission checks are off.");
  }

  if (rule != nullptr && rule->behavior == Behavior::kAsk) {
    return Make(Behavior::kAsk, "rule",
                std::string("Matched ") + RuleSourceName(rule->source) + " permission rule " +
                    SerializeRuleValue(rule->value));
  }
  if (has_checker && checker.behavior == Behavior::kAsk && checker.bypass_immune) {
    return checker;
  }
  if (has_checker && checker.behavior == Behavior::kAsk) {
    if (context_.mode == Mode::kBypassPermissions) {
      return Make(Behavior::kAllow, "mode",
                  "Permission mode bypassPermissions allows the call.");
    }
    if (rule != nullptr && rule->behavior == Behavior::kAllow &&
        rule->value.matcher.kind != MatcherKind::kTool) {
      return Make(Behavior::kAllow, "rule",
                  std::string("Matched ") + RuleSourceName(rule->source) + " permission rule " +
                      SerializeRuleValue(rule->value));
    }
    return checker;
  }
  if (context_.mode == Mode::kBypassPermissions) {
    return Make(Behavior::kAllow, "mode", "Permission mode bypassPermissions allows the call.");
  }
  if (rule != nullptr && rule->behavior == Behavior::kAllow) {
    return Make(Behavior::kAllow, "rule",
                std::string("Matched ") + RuleSourceName(rule->source) + " permission rule " +
                    SerializeRuleValue(rule->value));
  }
  if (has_checker) return checker;
  return CheckGeneric(tool_name);
}

Decision Engine::CheckFs(const std::string &tool_name,
                         const nlohmann::json &input) const {
  const std::string raw = PathArgument(input);
  if (raw.empty()) {
    // grep/glob without a path search the workspace.
    return Make(Behavior::kAllow, "pathValidation", "No path argument.");
  }

  const fs::path resolved = ResolvePath(context_.working_directory, raw);
  std::vector<fs::path> identities;
  if (!ResolvePathIdentities(resolved, identities)) {
    return Make(Behavior::kAsk, "pathValidation",
                "The path could not be resolved safely: " + raw);
  }
  for (const fs::path &identity : identities) {
    if (IsSensitivePath(identity.generic_string())) {
      return Make(Behavior::kDeny, "sensitivePath",
                  "The path matches the sensitive-file deny list: " + raw,
                  true);
    }
  }

  if (IsWriteTool(tool_name)) {
    const auto dangerous = std::find_if(
        identities.begin(), identities.end(), [](const fs::path &path) {
          return IsDangerousFile(path.generic_string());
        });
    if (dangerous != identities.end()) {
      return Make(
          Behavior::kAsk, "safetyCheck",
          "Writing " + raw +
              " requires explicit approval (shell or credential file).");
    }
    if (!AreWithinAllowedRoots(identities, context_)) {
      return Make(Behavior::kAsk, "pathValidation",
                  raw + " is outside the workspace.");
    }
    return Make(Behavior::kAllow, "pathValidation",
                "Write is inside the workspace.");
  }

  // Reads through a workspace symlink stay usable, but the real target still
  // receives sensitive-path checks above. A direct path outside every allowed
  // root requires an explicit rule or a permission mode that already allowed
  // it.
  if (IsWithinAnyAllowedRoot(resolved, context_)) {
    return Make(Behavior::kAllow, "pathValidation",
                "Read is inside the workspace.");
  }
  return Make(Behavior::kAsk, "pathValidation",
              raw + " is outside the workspace.");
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
    const fs::path resolved = ResolvePath(context_.working_directory, target);
    std::vector<fs::path> identities;
    if (!ResolvePathIdentities(resolved, identities)) {
      return Make(Behavior::kAsk, "pathValidation",
                  "The command write target could not be resolved safely: " + target);
    }
    for (const fs::path& identity : identities) {
      if (IsSensitivePath(identity.generic_string())) {
        return Make(Behavior::kDeny, "sensitivePath",
                    "The command writes to a sensitive path: " + target, true);
      }
    }
    if (!AreWithinAllowedRoots(identities, context_)) {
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
