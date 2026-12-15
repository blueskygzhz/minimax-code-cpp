#pragma once

// Permission rule persistence. Mirrors packages/local-runtime/src/permissions/rules.ts:
//   global  -> <dataDir>/permission.json
//   agent   -> <dataDir>/agents/<agent>/permission.json
//   session -> <dataDir>/sessions/<session>/permission.json
// Files may use the v1 string-array shape or the v2 stored-rule shape.

#include <filesystem>
#include <string>
#include <vector>

#include "agent-modules/permission/types.h"

namespace mcode::agent_modules::permission {

class RuleStore {
 public:
  explicit RuleStore(std::filesystem::path data_dir);

  std::filesystem::path FilePath(RuleSource source, const std::string& destination) const;

  // Global, then agent, then session rules. Missing files are fine; a corrupt
  // file contributes a deny-all rule (fail closed) and a warning.
  std::vector<Rule> Load(const std::string& agent_name, const std::string& session_id,
                         std::vector<std::string>& warnings) const;

  bool Write(RuleSource source, const std::string& destination,
             const std::vector<Rule>& rules, std::string& error) const;

  // Adds one rule to the matching file, preserving the other behaviors.
  bool AddRule(RuleSource source, const std::string& destination, Behavior behavior,
               const RuleValue& value, std::string& error) const;

  const std::filesystem::path& data_dir() const { return data_dir_; }

 private:
  std::filesystem::path data_dir_;
};

}  // namespace mcode::agent_modules::permission
