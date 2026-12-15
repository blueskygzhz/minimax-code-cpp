#include "agent-modules/segment-compaction/budget.h"

#include <algorithm>

#include "agent-modules/context-manager/provider_budget.h"

namespace mcode::agent_modules::segment_compaction {

namespace {

// shared/src/segment-context-budget.ts constants.
constexpr double kRebuildSoftLineRatio = 0.2;
constexpr std::int64_t kRebuildBudgetCapTokens = 25000;
constexpr double kSoftLineWindowRatio = 0.6;
// Estimate of layer 1 where the real size is unknown.
constexpr std::int64_t kSystemLayerEstimateTokens = 20000;
// Layer 2: the rendered MEMORY.md is capped at about 2.5k tokens.
constexpr std::int64_t kMemoryLayerTokens = 2500;

}  // namespace

SegmentContextBudget ResolveSegmentContextBudget(const SegmentContextBudgetInput& input) {
  const std::int64_t window = std::max<std::int64_t>(0, input.context_window);
  const std::int64_t quarter = window / 4;
  // Same output reserve as the automatic compaction trigger: min(configured output, window / 4).
  const std::int64_t output_reserve =
      input.max_output_tokens && *input.max_output_tokens > 0
          ? std::min(*input.max_output_tokens, quarter)
          : quarter;
  SegmentContextBudget budget;
  budget.effective_window = window - output_reserve;
  // No absolute cap: S scales with E, and 0.6 E stays below the hard line (about 0.95 E).
  budget.soft_line = static_cast<std::int64_t>(kSoftLineWindowRatio *
                                               static_cast<double>(budget.effective_window));
  budget.rebuild_budget = std::min(
      static_cast<std::int64_t>(kRebuildSoftLineRatio * static_cast<double>(budget.soft_line)),
      kRebuildBudgetCapTokens);
  budget.segment_growth = budget.soft_line -
                          input.system_tokens.value_or(kSystemLayerEstimateTokens) -
                          input.memory_tokens.value_or(kMemoryLayerTokens) -
                          budget.rebuild_budget;
  return budget;
}

SegmentCompactionTokenBudget ResolveSegmentCompactionBudget(
    std::int64_t context_window, std::int64_t configured_max_output_tokens,
    const SegmentContextBudget& foreground) {
  const std::int64_t rebuild_budget = std::max<std::int64_t>(0, foreground.rebuild_budget);
  const auto share = [rebuild_budget](std::int64_t percent) {
    return rebuild_budget * percent / 100;
  };
  SegmentCompactionTokenBudget budget;
  budget.foreground = foreground;
  budget.foreground.soft_line = std::max<std::int64_t>(1, foreground.soft_line);
  budget.foreground.rebuild_budget = rebuild_budget;
  budget.shares.summary = share(30);
  budget.shares.recent_turns = share(22);
  budget.shares.user_words = share(20);
  budget.shares.ledger = share(10);
  budget.shares.spaces = share(10);
  budget.shares.status = share(8);
  // The default profile's own limits (context-manager resolveCompactionTokenBudget without the
  // user's compactionTriggerAt, which the segment profile does not honour).
  const context_manager::ProviderBudget limits =
      context_manager::ResolveCompactionBudget(context_window, configured_max_output_tokens);
  budget.hard_line = limits.automatic_trigger_at;
  budget.provider_input_limit = limits.provider_input_limit;
  return budget;
}

}  // namespace mcode::agent_modules::segment_compaction
