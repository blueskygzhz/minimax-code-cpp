#pragma once

// Context compaction, reference default path: one checkpoint of the whole
// history, a replacement message, fail-open on a summary error
// (packages/harness/src/compaction/automatic-context-compactor.ts and
// algorithm/checkpoint-format.ts). The summary itself is a model call, so the
// caller injects it; checkpoint_protocol.h holds the protocol.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "agent-modules/context-manager/checkpoint_protocol.h"
#include "agent-modules/context-manager/settings.h"
#include "agent-modules/context-manager/token_estimator.h"
#include "agent-runtime/types.h"

namespace mcode::agent_modules::context_manager {

// A `compactionSummary` message: the only non-user/assistant/tool message the
// core transcript carries.
struct CompactionSummary {
  std::string summary;
  std::int64_t tokens_before = 0;
  std::int64_t timestamp = 0;
  std::int64_t kept_message_count = 0;
};

// The summary message that replaces the history.
agent_runtime::Message MakeCompactionSummaryMessage(const CompactionSummary& summary);

// Whether `message` is a compaction summary (the envelope MakeCompactionSummaryMessage writes).
bool IsCompactionSummaryMessage(const agent_runtime::Message& message);

// The model's response to the checkpoint request for `history` (one model call,
// or a test double); `max_output_tokens` is the checkpoint output budget.
using SummaryGenerator = std::function<CheckpointGeneration(
    const std::vector<agent_runtime::Message>& history, std::int64_t max_output_tokens)>;

struct CheckpointDecision {
  enum class Kind { kContinue, kReplaceMessages, kFail };
  Kind kind = Kind::kContinue;
  std::vector<agent_runtime::Message> messages;
  std::string reason;
  std::int64_t tokens_before = 0;
  std::int64_t tokens_after = 0;
  // Whether the checkpoint carried the eight sections exactly (schemaStatus).
  CheckpointSchema schema = CheckpointSchema::kExact;
};

// Runs one before-LLM checkpoint: evaluate the trigger, ask for the checkpoint of
// the whole history and replace the history with it. `recovery` forces compaction
// (the provider already rejected the request for size). Fail-open on a summary error.
CheckpointDecision Checkpoint(const std::vector<agent_runtime::Message>& messages,
                              std::int64_t context_window, std::int64_t per_turn_max_tokens,
                              const std::string& model_id, const Settings& settings,
                              const SummaryGenerator& summarize, bool recovery);

}  // namespace mcode::agent_modules::context_manager
