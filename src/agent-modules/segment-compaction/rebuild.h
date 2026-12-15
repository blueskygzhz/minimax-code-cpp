#pragma once

// The pieces of a segment rebuild that are pure: the isolated transcript the checkpoint reads,
// the message index it cites, the handoff header and the retained recent turns (algorithm/
// transcript.ts, handoff-header.ts, retention.ts, segment-rebuild.ts). The C++ port keeps no
// ledger, spaces, status or attachments, so those header sections are not rendered.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "agent-modules/segment-compaction/protocol.h"
#include "agent-runtime/types.h"

namespace mcode::agent_modules::segment_compaction {

// The covered messages as the checkpoint reads them: thinking blocks removed, and assistant
// messages left with nothing are dropped (buildIsolatedTranscript).
std::vector<agent_runtime::Message> IsolatedTranscript(
    const std::vector<agent_runtime::Message>& covered);

// The numbered lines the checkpoint cites: user messages and the assistant's text replies, in
// order. Tool results are not numbered.
std::vector<ControlIndexLine> BuildMessageIndex(const std::vector<agent_runtime::Message>& covered);

// Cuts the rendered summary to `budget_tokens` (renderHandoffHeader): the part past the share is
// dropped and the reference's cut note is appended.
std::string CutSummaryToBudget(const std::string& summary, std::int64_t budget_tokens);

// The summary body of the header: each section as "### heading" then its body.
std::string RenderSummary(const std::vector<CheckpointSection>& sections);

// The handoff header block (`<bunny-handoff>` ... `</bunny-handoff>`), with the sections this
// port has: the preamble, the summary, the retrieval hint and the time line.
std::string RenderHandoffHeader(const std::string& summary, std::int64_t started_at_ms,
                                const std::int64_t* last_turn_at_ms);

// The recent turns kept verbatim: whole turns (a user message and what follows it) from the end
// of `covered`, while they fit `budget_tokens`. Thinking blocks are dropped.
std::vector<agent_runtime::Message> RetainRecentTurns(
    const std::vector<agent_runtime::Message>& covered, std::int64_t budget_tokens);

// Local time as "YYYY-MM-DD HH:mm" (the reference's default formatTime).
std::string FormatTime(std::int64_t ms);

// A user message no reply followed, named by its ID with its preview (ResetUnrepliedMessage). The
// caller supplies both: the port keeps no message IDs and does not cut previews itself.
struct ResetUnrepliedMessage {
  std::string message_id;
  std::string preview;
};

// The reset note (handoffResetNote, coordinator-text/segment-compaction.ts): when the user reset
// the context, and the user messages no reply followed. `unreplied` nullopt: they could not be read.
std::string ResetNote(const std::string& reset_at,
                      const std::optional<std::vector<ResetUnrepliedMessage>>& unreplied);

// The handoff header of an emergency rebuild's segment, which has no checkpoint summary (the
// default no-summary note) and the time line of its start.
std::string RenderNoSummaryHeader(std::int64_t started_at_ms);

// The handoff header of a context reset's segment: the reset's no-summary note, the retrieval hint,
// the time line and the reset note. The ledger, status and spaces sections are not rendered (this
// port keeps none of them).
std::string RenderResetHeader(const std::string& reset_note, std::int64_t started_at_ms);

// An exact serialization of messages: two lists are equal exactly when their fingerprints are.
// Used as the covered-prefix digest the commit checks.
std::string Fingerprint(const std::vector<agent_runtime::Message>& messages);

}  // namespace mcode::agent_modules::segment_compaction
