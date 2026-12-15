#pragma once

// Chain-of-responsibility registry for reminder providers. Mirrors
// packages/agent-modules/system-reminder/src/registry.ts.

#include <string>
#include <vector>

#include "agent-modules/system-reminder/types.h"

namespace mcode::agent_modules::system_reminder {

class Registry {
 public:
  Registry& Append(const std::string& name, ProviderFn provider);
  Registry& AppendCritical(const std::string& name, ProviderFn provider);

  std::vector<NamedProvider> Resolve() const;
  std::vector<NamedProvider> ResolveCritical() const;

 private:
  std::vector<NamedProvider> providers_;
};

}  // namespace mcode::agent_modules::system_reminder
