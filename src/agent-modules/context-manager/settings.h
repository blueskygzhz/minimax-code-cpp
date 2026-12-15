#pragma once

// Defaults and budget formulas of packages/agent-modules/context-manager.
// Compaction itself is not ported; the headless core only enforces the
// provider input limit and the dynamic output budget.

#include <cstdint>
#include <string>

namespace mcode::agent_modules::context_manager {

struct Settings {
  bool enabled = true;
  std::int64_t reserve_tokens = 16384;
  int min_messages_to_compact = 4;
  std::int64_t context_window_fallback = 128000;
  std::int64_t safety_margin_tokens = 2048;
  std::string strategy_version = "agent-modules-context-manager-v1";
};

const Settings& Defaults();

// MiniMax-M3 512K/1M modes use the product-defined 90% line; other models
// reserve the greater of `reserve` and one turn's output budget plus margin.
std::int64_t ComputeCompactionTriggerAt(const std::string& model_id,
                                        std::int64_t context_window,
                                        std::int64_t per_turn_max_tokens,
                                        std::int64_t reserve_tokens,
                                        std::int64_t safety_margin_tokens);

}  // namespace mcode::agent_modules::context_manager
