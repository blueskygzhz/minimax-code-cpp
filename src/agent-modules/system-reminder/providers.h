#pragma once

// Built-in reminder providers for the headless core. Mirrors the provider
// shape of packages/agent-modules/system-reminder/src/providers.ts.

#include "agent-modules/system-reminder/types.h"

namespace mcode::agent_modules::system_reminder {

// Session identity, workspace and active policies; first turn only.
ProviderFn WorkspaceProvider();

}  // namespace mcode::agent_modules::system_reminder
