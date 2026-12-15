#pragma once

// The 8-section checkpoint protocol of the reference default compaction path:
// packages/harness/src/compaction/algorithm/checkpoint-format.ts (validation,
// message assembly), algorithm/checkpoint-protocol.ts (headings),
// execution/checkpoint-prompt.ts (control message, output budget) and the
// version-6 appendix of compat.ts. The texts are generated from the reference
// (tables/checkpoint_texts.inc, tables/gen_checkpoint_texts.js).

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "agent-runtime/types.h"

namespace mcode::agent_modules::context_manager {

// One model response to the checkpoint request (CheckpointGeneration).
struct CheckpointGeneration {
  std::string text;
  agent_runtime::StopReason stop_reason = agent_runtime::StopReason::kStop;
  std::int64_t output_tokens = 0;
  bool has_tool_call = false;
  // The provider's error text when stop_reason is kError.
  std::optional<std::string> error_message;
};

enum class CheckpointSchema { kExact, kSoftFallback };

struct ValidCheckpoint {
  std::string summary;
  CheckpointSchema schema = CheckpointSchema::kExact;
};

// Thrown when the response cannot be a checkpoint (INVALID_CHECKPOINT).
class InvalidCheckpoint : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// The eight section headings, in order, derived from the system prompt.
const std::vector<std::string>& CheckpointHeadings();

// validateCheckpointGeneration: hard-invalid responses throw; a response without
// the exact eight sections is kept as a soft fallback.
ValidCheckpoint ValidateCheckpointGeneration(const CheckpointGeneration& generation,
                                             std::int64_t max_output_tokens);

// checkpointMaxOutputTokens: the larger of 4/5 of the reserve and 1/8 of the
// window, capped by the model's output limit.
std::int64_t CheckpointMaxOutputTokens(std::int64_t reserve_tokens,
                                       std::int64_t model_max_output_tokens,
                                       std::int64_t context_window);

// The checkpoint request: the protocol as the system prompt, no tools, the
// history, then the host control message.
agent_runtime::Context BuildCheckpointRequest(const std::vector<agent_runtime::Message>& history);

struct RecentUserQuery {
  std::string text;
  std::int64_t timestamp_ms = 0;
};

// The host note that precedes the appendix when recent user queries exist.
const std::string& RecentQueryPrecedenceNote();

// appendCompactionState: `body` followed by the version-6 appendix that carries
// the recent user queries.
std::string AppendCompactionState(const std::string& body,
                                  const std::vector<RecentUserQuery>& queries);

// Recent user queries recorded in a checkpoint's appendix (empty when none).
std::vector<RecentUserQuery> ParseRecentUserQueries(const std::string& text);

}  // namespace mcode::agent_modules::context_manager
