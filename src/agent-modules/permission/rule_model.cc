#include "agent-modules/permission/rule_model.h"

#include <algorithm>
#include <fnmatch.h>
#include <set>

#include "shared/strings.h"

namespace mcode::agent_modules::permission {
namespace {

using json = nlohmann::json;

bool IsFsTool(const std::string& tool) {
  static const std::set<std::string> tools = {"read",  "write", "edit", "apply_patch",
                                              "glob",  "grep",  "list", "fs"};
  return tools.count(tool) > 0;
}

std::vector<std::string> SplitSegments(const std::string& text, char separator) {
  return shared::Split(text, separator);
}

bool MatchSegments(const std::vector<std::string>& pattern, std::size_t p,
                   const std::vector<std::string>& path, std::size_t s) {
  if (p == pattern.size()) return s == path.size();
  if (pattern[p] == "**") {
    for (std::size_t skip = s; skip <= path.size(); ++skip) {
      if (MatchSegments(pattern, p + 1, path, skip)) return true;
    }
    return false;
  }
  if (s == path.size()) return false;
  if (fnmatch(pattern[p].c_str(), path[s].c_str(), 0) != 0) return false;
  return MatchSegments(pattern, p + 1, path, s + 1);
}

bool MatchPathPattern(const std::string& pattern, const std::string& target) {
  std::string normalized_pattern = shared::ReplaceAll(pattern, "\\", "/");
  std::string normalized_target = shared::ReplaceAll(target, "\\", "/");
  if (normalized_pattern.rfind("./", 0) == 0) normalized_pattern = normalized_pattern.substr(2);
  if (normalized_target.rfind("./", 0) == 0) normalized_target = normalized_target.substr(2);
  if (normalized_pattern == normalized_target) return true;

  if (normalized_pattern.find('/') == std::string::npos) {
    return fnmatch(normalized_pattern.c_str(),
                   std::filesystem::path(normalized_target).filename().string().c_str(), 0) == 0;
  }
  if (MatchSegments(SplitSegments(normalized_pattern, '/'), 0,
                    SplitSegments(normalized_target, '/'), 0)) {
    return true;
  }
  // An absolute target may be matched by a workspace-relative pattern.
  return false;
}

bool MatchCommandPattern(const std::string& pattern, const std::string& command) {
  if (pattern == command) return true;
  if (pattern.size() > 2 && shared::EndsWith(pattern, ":*")) {
    const std::string prefix = pattern.substr(0, pattern.size() - 2);
    return command == prefix || shared::StartsWith(command, prefix + " ");
  }
  if (!pattern.empty() && pattern.back() == '*') {
    return shared::StartsWith(command, pattern.substr(0, pattern.size() - 1));
  }
  if (pattern.find('*') != std::string::npos || pattern.find('?') != std::string::npos) {
    return fnmatch(pattern.c_str(), command.c_str(), 0) == 0;
  }
  return false;
}

MatcherKind InferMatcherKind(const std::string& tool_name) {
  if (tool_name == "bash") return MatcherKind::kCommand;
  if (IsFsTool(tool_name)) return MatcherKind::kPath;
  return MatcherKind::kCommand;
}

RuleAction ParseAction(const std::string& text) {
  if (text == "write") return RuleAction::kWrite;
  if (text == "delete") return RuleAction::kDelete;
  if (text == "execute") return RuleAction::kExecute;
  if (text == "network") return RuleAction::kNetwork;
  return RuleAction::kRead;
}

const char* ActionName(RuleAction action) {
  switch (action) {
    case RuleAction::kRead:
      return "read";
    case RuleAction::kWrite:
      return "write";
    case RuleAction::kDelete:
      return "delete";
    case RuleAction::kExecute:
      return "execute";
    case RuleAction::kNetwork:
      return "network";
  }
  return "read";
}

RuleAction ToolAction(const std::string& tool_name) {
  if (tool_name == "write" || tool_name == "edit" || tool_name == "apply_patch") {
    return RuleAction::kWrite;
  }
  if (tool_name == "bash") return RuleAction::kExecute;
  return RuleAction::kRead;
}

bool MatcherMatches(const Matcher& matcher, const std::string& tool_name,
                    const nlohmann::json& input, const std::filesystem::path& workspace) {
  if (matcher.kind == MatcherKind::kTool) return true;
  const std::string target = InputTarget(tool_name, input);
  if (target.empty()) return false;
  if (matcher.kind == MatcherKind::kCommand) {
    return MatchCommandPattern(matcher.pattern, target);
  }
  if (!matcher.actions.empty()) {
    const RuleAction action = ToolAction(tool_name);
    if (std::find(matcher.actions.begin(), matcher.actions.end(), action) ==
        matcher.actions.end()) {
      return false;
    }
  }
  if (MatchPathPattern(matcher.pattern, target)) return true;
  // Try the target relative to the workspace for absolute inputs.
  std::error_code ec;
  std::filesystem::path absolute(target);
  if (absolute.is_absolute()) {
    std::filesystem::path relative = absolute.lexically_relative(workspace);
    if (!relative.empty() && MatchPathPattern(matcher.pattern, relative.generic_string())) {
      return true;
    }
  }
  (void)ec;
  return false;
}

}  // namespace

std::string InputTarget(const std::string& tool_name, const nlohmann::json& input) {
  if (!input.is_object()) return "";
  for (const char* key : {"command", "path", "file_path", "filePath", "pattern", "url"}) {
    if (input.contains(key) && input[key].is_string()) return input[key].get<std::string>();
  }
  (void)tool_name;
  return "";
}

RuleValue ParseRuleString(const std::string& raw) {
  RuleValue value;
  const std::size_t open = raw.find('(');
  if (open == std::string::npos || open == 0 || (open > 0 && raw[open - 1] == '\\')) {
    value.tool_name = raw;
    value.matcher.kind = MatcherKind::kTool;
    return value;
  }
  const std::size_t close = raw.rfind(')');
  if (close == std::string::npos || close <= open) {
    value.tool_name = raw;
    value.matcher.kind = MatcherKind::kTool;
    return value;
  }
  value.tool_name = raw.substr(0, open);
  value.rule_content = raw.substr(open + 1, close - open - 1);
  const MatcherKind kind = InferMatcherKind(value.tool_name);
  if (value.rule_content.empty()) {
    value.matcher.kind = MatcherKind::kTool;
  } else {
    value.matcher.kind = kind;
    value.matcher.pattern = value.rule_content;
  }
  return value;
}

std::string SerializeRuleValue(const RuleValue& value) {
  if (value.matcher.kind == MatcherKind::kTool) return value.tool_name;
  return value.tool_name + "(" + value.matcher.pattern + ")";
}

bool RuleMatches(const Rule& rule, const std::string& tool_name, const nlohmann::json& input,
                 const std::filesystem::path& workspace) {
  const std::string& rule_tool = rule.value.tool_name;
  const bool tool_matches = rule_tool == "*" || rule_tool == tool_name ||
                            (rule_tool == "fs" && IsFsTool(tool_name));
  if (!tool_matches) return false;
  Matcher matcher = rule.value.matcher;
  if (matcher.kind == MatcherKind::kTool && !rule.value.rule_content.empty()) {
    matcher.kind = InferMatcherKind(rule_tool);
    matcher.pattern = rule.value.rule_content;
  }
  return MatcherMatches(matcher, tool_name, input, workspace);
}

const Rule* SelectMatchingRule(const std::vector<Rule>& rules, const std::string& tool_name,
                               const nlohmann::json& input,
                               const std::filesystem::path& workspace) {
  const Rule* ask = nullptr;
  const Rule* allow = nullptr;
  for (const Rule& rule : rules) {
    if (!RuleMatches(rule, tool_name, input, workspace)) continue;
    if (rule.behavior == Behavior::kDeny) return &rule;
    if (rule.behavior == Behavior::kAsk && ask == nullptr) ask = &rule;
    if (rule.behavior == Behavior::kAllow && allow == nullptr) allow = &rule;
  }
  return ask != nullptr ? ask : allow;
}

bool ParseRulesFile(const nlohmann::json& document, RuleSource source,
                    const std::string& destination, std::vector<Rule>& out,
                    std::string& error) {
  if (!document.is_object()) {
    error = "permission file must be a JSON object";
    return false;
  }
  auto add_rule = [&](Behavior behavior, const RuleValue& value) {
    Rule rule;
    rule.source = source;
    rule.behavior = behavior;
    rule.value = value;
    rule.destination = destination;
    out.push_back(std::move(rule));
  };

  const bool v2 = document.value("version", 0) == 2;
  for (const char* behavior_name : {"allow", "deny", "ask"}) {
    Behavior behavior;
    if (!ParseBehavior(behavior_name, behavior)) continue;
    if (!document.contains(behavior_name)) continue;
    const json& entries = document[behavior_name];
    if (!entries.is_array()) {
      error = std::string("permission.") + behavior_name + " must be an array";
      return false;
    }
    for (const json& entry : entries) {
      if (entry.is_string()) {
        add_rule(behavior, ParseRuleString(entry.get<std::string>()));
        continue;
      }
      if (!v2 || !entry.is_object()) {
        error = std::string("invalid ") + behavior_name + " rule";
        return false;
      }
      RuleValue value;
      value.tool_name = entry.value("tool_name", std::string());
      if (value.tool_name.empty()) {
        error = "stored permission rule is missing tool_name";
        return false;
      }
      if (entry.contains("matcher") && entry["matcher"].is_object()) {
        const json& matcher = entry["matcher"];
        const std::string kind = matcher.value("kind", std::string("tool"));
        if (kind == "tool") {
          value.matcher.kind = MatcherKind::kTool;
        } else if (kind == "command") {
          value.matcher.kind = MatcherKind::kCommand;
          value.matcher.pattern = matcher.value("pattern", std::string());
        } else if (kind == "path") {
          value.matcher.kind = MatcherKind::kPath;
          value.matcher.pattern = matcher.value("pattern", std::string());
          if (matcher.contains("actions") && matcher["actions"].is_array()) {
            for (const json& action : matcher["actions"]) {
              if (action.is_string()) {
                value.matcher.actions.push_back(ParseAction(action.get<std::string>()));
              }
            }
          }
        } else {
          error = "unknown permission matcher kind: " + kind;
          return false;
        }
      } else if (entry.contains("rule_content") && entry["rule_content"].is_string()) {
        value = ParseRuleString(value.tool_name + "(" +
                                entry["rule_content"].get<std::string>() + ")");
      } else {
        value.matcher.kind = MatcherKind::kTool;
      }
      add_rule(behavior, value);
    }
  }
  return true;
}

nlohmann::json RulesToFile(const std::vector<Rule>& rules) {
  json allow = json::array();
  json deny = json::array();
  json ask = json::array();
  for (const Rule& rule : rules) {
    json matcher;
    if (rule.value.matcher.kind == MatcherKind::kTool) {
      matcher = {{"kind", "tool"}};
    } else if (rule.value.matcher.kind == MatcherKind::kCommand) {
      matcher = {{"kind", "command"}, {"pattern", rule.value.matcher.pattern}};
    } else {
      matcher = {{"kind", "path"}, {"pattern", rule.value.matcher.pattern}};
      if (!rule.value.matcher.actions.empty()) {
        json actions = json::array();
        for (RuleAction action : rule.value.matcher.actions) {
          actions.push_back(ActionName(action));
        }
        matcher["actions"] = actions;
      }
    }
    json stored = {{"tool_name", rule.value.tool_name}, {"matcher", matcher}};
    if (rule.behavior == Behavior::kAllow) {
      allow.push_back(stored);
    } else if (rule.behavior == Behavior::kDeny) {
      deny.push_back(stored);
    } else {
      ask.push_back(stored);
    }
  }
  return {{"version", 2}, {"allow", allow}, {"deny", deny}, {"ask", ask}};
}

}  // namespace mcode::agent_modules::permission
