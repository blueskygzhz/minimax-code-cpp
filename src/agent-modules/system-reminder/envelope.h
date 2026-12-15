#pragma once

// `<system-reminder>` envelope helpers. Mirrors packages/agent-modules/
// system-reminder/src/envelope.ts.

#include <string>
#include <vector>

namespace mcode::agent_modules::system_reminder {

std::string Wrap(const std::vector<std::string>& blocks);
std::string Unwrap(const std::string& text);

}  // namespace mcode::agent_modules::system_reminder
