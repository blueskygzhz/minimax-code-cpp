#include "agent-modules/permission/rule_store.h"

#include <fstream>
#include <system_error>

#include "agent-modules/permission/rule_model.h"
#include "shared/jsonl.h"
#include "shared/uuid.h"

namespace mcode::agent_modules::permission {
namespace fs = std::filesystem;
namespace {

using json = nlohmann::json;

bool ReadJsonFile(const fs::path& path, json& out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  out = json::parse(in, nullptr, false);
  return !out.is_discarded();
}

}  // namespace

RuleStore::RuleStore(fs::path data_dir) : data_dir_(std::move(data_dir)) {}

fs::path RuleStore::FilePath(RuleSource source, const std::string& destination) const {
  if (source == RuleSource::kGlobal) return data_dir_ / "permission.json";
  const std::string segment = shared::SanitizePathSegment(destination, "unknown");
  if (source == RuleSource::kAgent) {
    return data_dir_ / "agents" / segment / "permission.json";
  }
  return data_dir_ / "sessions" / segment / "permission.json";
}

std::vector<Rule> RuleStore::Load(const std::string& agent_name,
                                  const std::string& session_id,
                                  std::vector<std::string>& warnings) const {
  std::vector<Rule> rules;
  struct Scope {
    RuleSource source;
    std::string destination;
  };
  std::vector<Scope> scopes = {{RuleSource::kGlobal, "global"}};
  if (!agent_name.empty()) scopes.push_back({RuleSource::kAgent, agent_name});
  if (!session_id.empty()) scopes.push_back({RuleSource::kSession, session_id});

  for (const Scope& scope : scopes) {
    const fs::path path = FilePath(scope.source, scope.destination);
    std::error_code ec;
    if (!fs::exists(path, ec)) continue;
    json document;
    if (!ReadJsonFile(path, document)) {
      warnings.push_back("ignoring corrupt permission file " + path.string());
      Rule deny_all;
      deny_all.source = scope.source;
      deny_all.behavior = Behavior::kDeny;
      deny_all.value.tool_name = "*";
      deny_all.value.matcher.kind = MatcherKind::kTool;
      deny_all.destination = scope.destination;
      rules.push_back(std::move(deny_all));
      continue;
    }
    std::string error;
    if (!ParseRulesFile(document, scope.source, scope.destination, rules, error)) {
      warnings.push_back(path.string() + ": " + error);
      Rule deny_all;
      deny_all.source = scope.source;
      deny_all.behavior = Behavior::kDeny;
      deny_all.value.tool_name = "*";
      deny_all.value.matcher.kind = MatcherKind::kTool;
      deny_all.destination = scope.destination;
      rules.push_back(std::move(deny_all));
    }
  }
  return rules;
}

bool RuleStore::Write(RuleSource source, const std::string& destination,
                      const std::vector<Rule>& rules, std::string& error) const {
  const fs::path path = FilePath(source, destination);
  return shared::WriteFileAtomic(path, RulesToFile(rules).dump(2) + "\n", error);
}

bool RuleStore::AddRule(RuleSource source, const std::string& destination, Behavior behavior,
                        const RuleValue& value, std::string& error) const {
  std::vector<std::string> warnings;
  std::vector<Rule> current;
  if (source == RuleSource::kGlobal) {
    current = Load("", "", warnings);
  } else if (source == RuleSource::kAgent) {
    current = Load(destination, "", warnings);
  } else {
    current = Load("", destination, warnings);
  }
  Rule rule;
  rule.source = source;
  rule.behavior = behavior;
  rule.value = value;
  rule.destination = destination;
  current.push_back(std::move(rule));
  return Write(source, destination, current, error);
}

}  // namespace mcode::agent_modules::permission
