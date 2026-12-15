#pragma once

// Permission engine: rule precedence plus tool-specific checkers for the
// filesystem and bash. Mirrors packages/agent-modules/permission/src/engine.ts
// with the headless subset: an ASK decision fails closed unless the caller can
// prompt (the exec host cannot).

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent-modules/permission/types.h"

namespace mcode::agent_modules::permission {

class Engine {
 public:
  Engine(std::vector<Rule> rules, Context context);

  Decision Check(const std::string& tool_name, const nlohmann::json& input) const;

  const Context& context() const { return context_; }
  const std::vector<Rule>& rules() const { return rules_; }

 private:
  Decision CheckFs(const std::string& tool_name, const nlohmann::json& input) const;
  Decision CheckBash(const nlohmann::json& input) const;
  Decision CheckGeneric(const std::string& tool_name) const;

  std::vector<Rule> rules_;
  Context context_;
};

// Resolves a model-facing permission mode onto the engine mode.
Mode ModeFromPolicy(const std::string& policy);

// Human-readable refusal for a headless host that cannot ask.
std::string AskRefusal(const Decision& decision);

}  // namespace mcode::agent_modules::permission
