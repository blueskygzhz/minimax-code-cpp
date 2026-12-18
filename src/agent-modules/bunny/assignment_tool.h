#pragma once

// The `assignment_create` tool: a coordinator Turn's model dispatches a task. It goes through the
// same AssignmentQueue::Dispatch as the `mcode/assignment/dispatch` RPC (server.cc), so both admit
// the task under the same slots and start it through the same execution driver and report path.
// Upstream packages/agent-tools/src/desktop/local-assignment-tools.ts is the reference for the
// name and the intent; the parameters here are goal, doneWhen and reportBack. The model is not a
// parameter: the task runs on the model the user's settings choose.
//
// Offered only to Turns of an ordinary conversation Session (see turn_service.cc). Not offered to
// a task Session, so a dispatched task cannot dispatch tasks of its own.

#include <memory>
#include <string>

#include "agent-core/tools.h"

namespace mcode::agent_modules::bunny {

class AssignmentQueue;

// The tool for a Turn whose Session is `assigner_session_id`. `queue` must outlive the tool.
std::unique_ptr<agent_core::Tool> MakeAssignmentCreateTool(AssignmentQueue& queue,
                                                           const std::string& assigner_session_id);

}  // namespace mcode::agent_modules::bunny
