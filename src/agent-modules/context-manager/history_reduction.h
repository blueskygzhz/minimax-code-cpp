#pragma once

// Checkpoint candidates of the reference ladder (packages/harness/src/compaction/
// algorithm/history-reduction.ts): Hall clears every tool result body, Hmid deletes
// closures from the middle outward, Hmin keeps only the latest genuine user query.
// C++ has no attachments, so the attachment-free candidate (Hvideo) is not built.

#include <functional>
#include <optional>
#include <vector>

#include "agent-runtime/types.h"

namespace mcode::agent_modules::context_manager {

// The text that replaces a tool result body (TOOL_RESULT_REMOVED_TEXT).
extern const char* const kToolResultRemovedText;

struct AllToolResultsCandidate {
  std::vector<agent_runtime::Message> messages;
  std::size_t trimmed_result_count = 0;
};

AllToolResultsCandidate BuildAllToolResultsCandidate(
    const std::vector<agent_runtime::Message>& messages);

// The shortest middle-out deletion of closures (a closure is an assistant turn with
// its tool results, or one message) for which `fits` holds. Closure 0 and every
// closure with a user message are protected. nullopt when no deletion fits.
std::optional<std::vector<agent_runtime::Message>> BuildMiddleDeletionCandidate(
    const std::vector<agent_runtime::Message>& messages,
    const std::function<bool(const std::vector<agent_runtime::Message>&)>& fits);

// The latest genuine user query as the only message; nullopt when there is none.
std::optional<std::vector<agent_runtime::Message>> BuildMinimalGenuineQueryCandidate(
    const std::vector<agent_runtime::Message>& messages);

}  // namespace mcode::agent_modules::context_manager
