#pragma once

// Segment compaction budget (spec 7.2): E, S, B and G, and the profile's hard line and input
// limit. Mirrors packages/shared/src/segment-context-budget.ts (resolveSegmentContextBudget) and
// packages/agent-modules/context-manager/src/provider-budget.ts (resolveSegmentCompactionBudget).

#include <cstdint>
#include <optional>

namespace mcode::agent_modules::segment_compaction {

// E, S, B and G of one main conversation.
struct SegmentContextBudget {
  // E: the window minus the output reserve.
  std::int64_t effective_window = 0;
  // S: background compaction starts past this input size.
  std::int64_t soft_line = 0;
  // B: the budget of a rebuilt segment's header and kept text.
  std::int64_t rebuild_budget = 0;
  // G = S - (system layer) - (memory layer) - B; may be negative.
  std::int64_t segment_growth = 0;
};

struct SegmentContextBudgetInput {
  std::int64_t context_window = 0;
  // The model's configured maximum output; unknown reserves a quarter of the window.
  std::optional<std::int64_t> max_output_tokens;
  // Layer 1 (system prompt and tool definitions); the reference estimate when unknown.
  std::optional<std::int64_t> system_tokens;
  // Layer 2 (rendered memory); the reference estimate when unknown.
  std::optional<std::int64_t> memory_tokens;
};

SegmentContextBudget ResolveSegmentContextBudget(const SegmentContextBudgetInput& input);

// The parts of B, in tokens (percent shares 30/22/20/10/10/8 of B).
struct SegmentRebuildShares {
  std::int64_t summary = 0;
  std::int64_t recent_turns = 0;
  std::int64_t user_words = 0;
  std::int64_t ledger = 0;
  std::int64_t spaces = 0;
  std::int64_t status = 0;
};

struct SegmentCompactionTokenBudget {
  SegmentContextBudget foreground;
  SegmentRebuildShares shares;
  // The synchronous trigger (about 0.95 E); the global compactionTriggerAt never applies here.
  std::int64_t hard_line = 0;
  // The conservative provider input limit.
  std::int64_t provider_input_limit = 0;
};

// resolveSegmentCompactionBudget: the foreground lines plus the B split and the profile's own
// hard line and input limit.
SegmentCompactionTokenBudget ResolveSegmentCompactionBudget(
    std::int64_t context_window, std::int64_t configured_max_output_tokens,
    const SegmentContextBudget& foreground);

}  // namespace mcode::agent_modules::segment_compaction
