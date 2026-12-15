#include "agent-modules/system-reminder/registry.h"

namespace mcode::agent_modules::system_reminder {

Registry& Registry::Append(const std::string& name, ProviderFn provider) {
  providers_.push_back(NamedProvider{name, std::move(provider), false});
  return *this;
}

Registry& Registry::AppendCritical(const std::string& name, ProviderFn provider) {
  providers_.push_back(NamedProvider{name, std::move(provider), true});
  return *this;
}

std::vector<NamedProvider> Registry::Resolve() const { return providers_; }

std::vector<NamedProvider> Registry::ResolveCritical() const {
  std::vector<NamedProvider> critical;
  for (const NamedProvider& provider : providers_) {
    if (provider.critical) critical.push_back(provider);
  }
  return critical;
}

}  // namespace mcode::agent_modules::system_reminder
