#pragma once

// Task status transitions (packages/agent-modules/background-task/src/status.ts).

#include "agent-modules/background-task/types.h"

namespace mcode::agent_modules::background_task {

bool IsActiveStatus(Status status);
bool IsTerminalStatus(Status status);
bool CanTransition(Status from, Status to);

}  // namespace mcode::agent_modules::background_task
