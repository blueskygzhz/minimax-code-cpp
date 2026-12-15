#pragma once

// The delegated-task tools: `task` launches one child Agent, and task_query /
// task_output / task_stop / task_append read, stop and continue the task handle
// it leaves behind. Mirrors packages/agent-tools/src/desktop/{builtin-defs.ts,
// local-task.ts, local-task-control.ts, local-task-append.ts}: names, schemas,
// descriptions and result envelopes are the reference's, with the descriptions
// generated verbatim.
//
// This host cannot consume background output: no Turn is woken when a child
// settles (the reference needs `<background-task-finished>` delivery for that),
// so `run_in_background` keeps the reference's own refusal and a task always
// runs in the foreground, exactly as the reference does when
// `canConsumeBackgroundTaskOutput` is false.

#include <atomic>
#include <cstddef>
#include <map>
#include <memory>
#include <string>

#include "agent-core/tools.h"
#include "agent-modules/subagent/runtime.h"

namespace mcode::agent_modules::subagent {

// The tool descriptions, generated verbatim from the reference.
const char* TaskToolDescription();
const char* TaskAppendToolDescription();
const char* TaskQueryToolDescription();
const char* TaskOutputToolDescription();
const char* TaskStopToolDescription();

// The reference's `FILE_CHANGE_OBSERVATION_NOTICE`.
const char* FileChangeObservationNotice();

// `task`: launches one child Agent and waits for it.
std::unique_ptr<agent_core::Tool> MakeTaskTool(DelegationRuntime* runtime,
                                               const std::string& parent_session_id,
                                               const std::atomic<bool>* cancel);

// `task_query`, `task_output`, `task_stop`, `task_append`. They share the task
// handles of `parent_session_id`; task_output keeps the automatic read cursor of
// one Turn, so the four are built together.
std::vector<std::unique_ptr<agent_core::Tool>> MakeTaskControlTools(
    DelegationRuntime* runtime, const std::string& parent_session_id,
    const std::atomic<bool>* cancel);

}  // namespace mcode::agent_modules::subagent
