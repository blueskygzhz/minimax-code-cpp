#include "agent-modules/system-reminder/service.h"

#include <vector>

#include "agent-modules/system-reminder/envelope.h"

namespace mcode::agent_modules::system_reminder {

std::optional<std::string> Service::Build(const ReminderInput& input,
                                          bool critical_only) const {
  std::vector<std::string> blocks;
  const std::vector<NamedProvider> providers =
      critical_only ? registry_.ResolveCritical() : registry_.Resolve();
  for (const NamedProvider& provider : providers) {
    if (!provider.fn) continue;
    std::optional<std::string> block = provider.fn(input);
    if (block && !block->empty()) blocks.push_back(*block);
  }
  if (blocks.empty()) return std::nullopt;
  return Wrap(blocks);
}

}  // namespace mcode::agent_modules::system_reminder
