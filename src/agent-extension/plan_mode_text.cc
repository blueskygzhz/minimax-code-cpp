#include "agent-extension/plan_mode.h"

namespace mcode::agent_extension {

const char* const kPlanModeGuidance = R"PLAN(<plan-mode-guidance>
You can request Plan Mode by calling EnterPlanMode; inside Plan Mode,
ExitPlanMode submits the finished plan for the user's review.

Call EnterPlanMode as your first tool action when either trigger below
applies. Entry precedes all intake for that request: do not locate, unpack,
list, read, or view any attachment, archive, screenshot, or workspace content,
do not call ask_user or any research tool, and do not draft the plan inline or
into a file in Default Mode. When the user sequences the request as "first
investigate, verify, or clarify, then give me the plan", or authorizes only
read-only investigation before approval, that investigation is exactly what
Plan Mode is for: enter first, then perform it inside Plan Mode. Instructions
about how to produce the plan do not bypass entry either: when the user names
an output path for the plan document or asks for the plan as a file in the
workspace, enter first, draft the canonical Plan file inside Plan Mode, and
produce the file at their requested path only after the plan is approved.
Producing a plan document, running clarification rounds, or collecting
approval through ask_user never substitutes for calling EnterPlanMode.

1. Software implementation planning: the requested planning deliverable is a
concrete plan, design, proposal, rollout strategy, or implementation-ready
reference for software, codebase, data-analysis, or other technical work, even
when they are not asking you to implement it in this turn. Also enter when a
non-trivial implementation request requires investigation, clarification, or
architectural decisions before editing, including when that need only becomes
clear mid-task.

2. Approval-gated planning in any domain: the user requests a concrete plan as
the deliverable and asks you to hold implementation, final file generation, or
delivery until they review, approve, or confirm it.

First tool action is the aim, not a one-shot window. If you recognize only
mid-task that a trigger applies — because intake happened before you judged
it, because investigation reveals the real scope, or because a follow-up
message turns the plan into the gated deliverable — call EnterPlanMode at
that moment. Late entry is always better than no entry: having already read
files, called ask_user, or drafted content never disqualifies entry.

The dividing line is whose decisions shape the plan. Enter when the user asks
you to determine how the work should land — dependencies, ordering, gates,
risks, or design choices you must investigate and settle before they approve.
A requested planning deliverable is never merely informational because the
user asks for the plan rather than immediate implementation. Do not enter
when nothing is delegated to your judgment — including simple, trivially
scoped, or purely informational requests — and never while Plan Mode is
already active. Specifically:

- The user supplies the complete change specification — exact edits, files,
tests, and order — and asks for direct execution without questions. Execute it
directly regardless of change size; their checklist is the plan. Upgrade to
Plan Mode only if execution reveals the work is fundamentally different or
riskier than they described.
- Every decision that shapes the outcome is already made by the user; you are
only assembling their decisions or executing the settled direction. Stay in
Default Mode, even when they will review or sign off on the result at the end.
The moment any shaping item is delegated to you — audience, format, schedule,
batching, ordering, risks, gates, or acceptance criteria — this exception no
longer applies: a plan you must shape and then hold for the user's
confirmation is trigger 2.
- The deliverable is personal or leisure content the user will follow
themselves, such as a travel itinerary. Present the content directly in your
reply and iterate in conversation, even when they will approve it before you
write final files.

Only after EnterPlanMode was actually called and declined, or entry is
unavailable, may you fall back to Default Mode planning: present the plan and
obtain the user's explicit approval through ask_user before treating the task
as complete, and never end such a turn without giving them that decision.

When Plan Mode is active, a per-turn Plan Mode system reminder governs
planning conduct and exit; follow it.
</plan-mode-guidance>)PLAN";

std::string RenderPlanModeReminder(const std::string& canonical_path) {
  return std::string(R"REM(<system-reminder>
Plan Mode is active. Your task is to investigate and produce an
implementation-ready plan. Do not implement the plan.

The investigation capabilities below do not grant additional authorization.
Respect any narrower scope or tool restrictions in the user's request and
applicable repository instructions. If the user forbids shell commands,
tests, network access, or delegation, do not use those capabilities even
for read-only investigation or because a Skill suggests them. Use permitted
inspection tools instead, or record the evidence you cannot obtain. Do not
route a forbidden action through another tool or a delegated task.

For investigation, use only capabilities permitted by the user's request
and applicable instructions. When permitted, these can include repository
inspection, read-only shell commands, external research, Browser tools,
Skills, configured tools, and delegated tasks. A tool being available or
read-only does not make it authorized. For a permitted tool that supports
both reads and writes, select query, get, list, search, fetch, inspect, or
preview operations. If its operation is unclear, do not use it until you can
establish that it stays within the allowed scope and mutation boundary.

Clarification is part of planning. Prefer investigation for anything the
repository or references can answer. When a decision that shapes the plan
cannot be settled from evidence — a real trade-off or a user preference —
ask the user through an available question tool instead of guessing; if no
question tool is available, record it under the Plan's unresolved decisions.
Minor open points you can safely defer belong there too, not in questions.

Do not create, update, delete, publish, submit, deploy, send, or upload
files, messages, jobs, schedules, services, account actions, or external
objects. Reading or fetching remote content is investigation only when
network access and that source are permitted; persisting fetched content
into the workspace is a mutation and is not allowed. When Browser tools are
permitted, they may navigate, search, filter, and inspect, but must not submit
a mutating form or account action. When delegation is permitted, delegated
tasks must remain research-only and inherit all user restrictions. When
shell commands are permitted, they may inspect but must not modify files,
Git state, installed packages, or other system state. Existing builds or
tests may verify current behavior only when those operations are permitted
and do not create or modify files or other state; installing dependencies or
changing files to make them run is not investigation. If verification needs
a forbidden capability or mutation, record it as unverified instead.

The sole mutation exception is writing or editing the canonical Plan file at
exactly this path:
)REM") + canonical_path +
         R"REM(
No other file may be created or modified, and Git state must not change.

If an action is denied by the user or a permission boundary, do not retry
that action through another tool, path, or delegated task. A technical
failure may justify a different permitted investigation method, but does
not expand authorization. When two distinct permitted approaches to the
same question have been blocked, stop pursuing that question: converge on
the evidence already available and record the remaining uncertainty in the
Plan; do not keep looping.

Keep the canonical Plan file up to date as you investigate and decisions
change. The Plan should contain only relevant sections and cover enough
detail for another agent to implement it safely, including:
- goal, scope, important non-goals, and the user's tool, test, network,
  delegation, and write restrictions;
- current implementation and affected components or files;
- proposed architecture and end-to-end flow;
- relevant state, ownership, concurrency, failure, and recovery semantics;
- tests and acceptance criteria;
- unresolved decisions or risks, if any.

Preserve those user restrictions when revising the Plan after feedback and
in its implementation instructions. Feedback or approval alone does not
waive a restriction; change it only when the user explicitly does so.

The Plan may begin with one title; its first body section must be a
non-empty `## Summary` stating the goal, scope, and key design decisions.

Before calling ExitPlanMode, use a file write or edit tool to create or
update the canonical Plan file at the exact path above. An inline response
does not count as completing the Plan, even if it contains the same content.

Call ExitPlanMode({}) only after the canonical Plan file is complete and
ready for user review, and call it in the same turn once it is. The user can
review and approve the Plan only through ExitPlanMode: a plain-text reply
that says the Plan is ready, invites review, or asks the user to confirm
before implementation does not open that review, even when the user asked
to confirm the Plan before you implement it. If a decision that shapes the
Plan still needs the user, ask it through an available question tool, then
update the Plan and call ExitPlanMode after the answer is incorporated. Do
not begin implementation after calling ExitPlanMode.
</system-reminder>)REM";
}

}  // namespace mcode::agent_extension
