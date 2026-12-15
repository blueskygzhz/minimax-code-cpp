#pragma once

// Rule parsing and pure matching (deny > ask > allow). Mirrors
// packages/local-runtime/src/permissions/rule-match.ts and rule-codec.ts. No
// I/O here; the store owns persistence.

#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent-modules/permission/types.h"

namespace mcode::agent_modules::permission {

// "bash(git status:*)" or "read" -> RuleValue.
RuleValue ParseRuleString(const std::string& raw);
std::string SerializeRuleValue(const RuleValue& value);

// Whether `rule` matches this tool call in `workspace`.
bool RuleMatches(const Rule& rule, const std::string& tool_name,
                 const nlohmann::json& input, const std::filesystem::path& workspace);

// Winning rule: deny beats ask beats allow. Returns nullptr when none match.
const Rule* SelectMatchingRule(const std::vector<Rule>& rules, const std::string& tool_name,
                               const nlohmann::json& input,
                               const std::filesystem::path& workspace);

// Loads permission.json content (v1 string arrays or v2 stored rules).
bool ParseRulesFile(const nlohmann::json& document, RuleSource source,
                    const std::string& destination, std::vector<Rule>& out,
                    std::string& error);

// Serializes as the v2 shape: {"version":2,"allow":[...],"deny":[...],"ask":[...]}.
nlohmann::json RulesToFile(const std::vector<Rule>& rules);

// Extracts the string a rule matches for a tool call, or "" when none.
std::string InputTarget(const std::string& tool_name, const nlohmann::json& input);

}  // namespace mcode::agent_modules::permission
