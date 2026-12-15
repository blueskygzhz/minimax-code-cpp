#include "agent-modules/subagent/task_tool.h"

// Generated from packages/agent-tools/src/desktop/builtin-defs.ts and
// packages/shared/src/subagent-roles.ts; do not edit by hand. scripts/
// gen_subagent_task_description.py regenerates it and fails if an
// interpolation is left unexpanded.

namespace mcode::agent_modules::subagent {

const char* TaskToolDescription() { return R"TASK_DESC(Launch a fresh child Agent for one concrete, bounded subtask.

## When to use
Delegate when the child buys something concrete that direct tools cannot: a
sweep across many files where you only need the conclusion, not the file
dumps in your context; parallel work disjoint from your own; or an
independent second opinion. Name that purchase in one clause before calling
task; if you cannot, do the work directly. A research-style request is not by
itself a reason to delegate. Handle conversation, targeted lookups, and small
changes directly. If the user explicitly requests a specific Agent, use that
exact reference as agent_name even for simple work.

Stay within the user's authorized scope; delegation grants no additional
permission. Parallel writers must own disjoint files; otherwise use one
writer serially.

## Agent types
- explore — Read-only mapping for unfamiliar, cross-file, or evidence-heavy questions; it can use Bash for read-only Git and code investigation, but cannot create or edit files.
- worker — Bounded production work with explicit scope, ownership, deliverable, and acceptance.
- verifier — Independently validate an existing deliverable and report findings; no project-file changes. Temporary validation artifacts require an explicitly designated temporary location.

A known custom Agent may also be selected by its stable name. An enabled
Plugin Agent may be selected by the `<plugin>:<agent>` scoped name listed
in the Plugin context.

## When not to delegate
Run the first 2-3 searches yourself; delegate a search only when those
attempts show the scope is genuinely broad and you are not confident the next
few tries will land. Never decide to delegate before your first search. Do
not open a child when the target is already known or when it would only
repeat work you are already doing. Once you have delegated a scope, do not
also run it yourself — wait for the result, or work only on parts you did
not assign. When the user asks for a new or separate session, use session_create
(find it with tool_search) instead of task: a task child belongs to this
session and reports back here, so never describe it as a new session.

## Choosing a role
Match the deliverable, not the tool access. A code review, audit, or acceptance
verdict belongs to `verifier`, including one that changes no file; a change to
the code belongs to `worker`; evidence about existing code belongs to `explore`.
These are defaults rather than a partition, so let a role stretch when it can do
the work well. Tool access is a separate axis: `verifier` is as read-only as
`explore` over the artifact it judges, so "read-only" never selects a role.

Do not make project-file creation or edits an acceptance criterion for explore
or verifier. Use worker for changes, or have the child return findings or content
for the parent to persist.

## Context and results
- The child has no parent conversation history. Provide a self-contained prompt;
  its Agent contract, scoped context, applicable project instructions and exposed
  tools still apply. Never say "continue the work above".
- The parent owns task interpretation, scope, decisions and final delivery.
  Review the child's status, evidence and changes, then integrate the result.
- If execution is incomplete, inspect the returned status, final text and error
  details to identify the blocker before deciding how to continue.

## Execution and continuation
- When native task_output is available, tasks start in the background by default
  and return a task_id. A started task is not a completed result. Completion
  automatically resumes the owner; avoid routine polling.
- To run several children at once, start them all in one response and omit
  run_in_background, even when you need every result before continuing. Combine
  the results after their completion notices arrive.
- Set run_in_background=false only for a single child whose result you need
  before doing anything else.
- The Runtime enforces each parent Session's configured child-Agent concurrency
  limit. Start the tasks the work needs without guessing the
  limit or pre-splitting batches. A started result may report active_child_tasks and
  child_task_limit as a point-in-time snapshot. If task returns
  SUBAGENT_CONCURRENCY_LIMIT, wait for an existing task to finish before retrying.
- Continue the child asynchronously with task_append using task_id; read
  task_output with the returned task_id. To reach a Session you do not own, load
  the session-dispatch Skill and use session_send with session_id: it delivers a
  message to any reachable session and returns once it is admitted; a session
  that answers sends its reply back to this conversation.
  Start a new task for independent work needing fresh context.)TASK_DESC"; }

const char* TaskAppendToolDescription() { return R"TASK_APPEND_DESC(Send follow-up work to a task you already started, addressed by its task_id.

The content is delivered into that task's child Agent, which keeps its
own context, so use it to continue, correct or extend delegated work instead of
starting a new task for the same thread.

The result is an admission acknowledgement, not a completion and not a result:

- activated: the child was idle, so a new child Turn started under a NEW task_id.
- steered: the child was already running, so the content joined the Turn already
  in flight and the returned task_id is that running task.
- duplicate: this exact tool call was already admitted; the original task_id is
  returned and nothing is delivered twice.

A steered append cannot be split out of the Turn it joined: the child produces
one merged answer for that whole Turn, so do not expect a separate reply for
this message.

Read the work with task_output(task_id) after the owning conversation is woken
up by <background-task-finished>, and stop it with task_stop(task_id). Once the
append is admitted, ending or aborting the parent turn does not cancel the child.

An activated append can return SUBAGENT_CONCURRENCY_LIMIT when the parent
Session has reached its configured child-Agent concurrency limit.
Wait for one to finish, then retry; a steered append joins an existing Turn and does not use
another slot.

Only the owner of the task may append to it, and only while its child Session
still exists and is not archived. Load the session-dispatch Skill and use
session_send to reach a Session by session_id instead.)TASK_APPEND_DESC"; }

const char* TaskQueryToolDescription() { return R"TASK_QUERY_DESC(Query local desktop background tasks started in this session. Omit task_id to list tasks; pass task_id to get one.)TASK_QUERY_DESC"; }

const char* TaskOutputToolDescription() { return R"TASK_OUTPUT_DESC(Read output from a local background task. Completion automatically notifies and resumes the owning conversation; do not poll frequently while waiting. For an incremental read, pass the previous next_offset as offset, or consistently omit offset to use this session's automatic cursor. wait_ms waits up to 30000 ms; larger integer values are capped at 30000 ms without an error. Existing output or a terminal task status returns immediately, so wait_ms is not a minimum polling interval. Reading or reaching the wait limit does not stop the background task.)TASK_OUTPUT_DESC"; }

const char* TaskStopToolDescription() { return R"TASK_STOP_DESC(Request a local background task to stop by task_id. Queued tasks are cancelled; running child sessions are aborted.)TASK_STOP_DESC"; }

}  // namespace mcode::agent_modules::subagent
