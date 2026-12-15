#include "agent-modules/context-manager/settings.h"

#include <algorithm>

namespace mcode::agent_modules::context_manager {

const Settings& Defaults() {
  static const Settings settings;
  return settings;
}

std::int64_t ComputeCompactionTriggerAt(const std::string& model_id,
                                        std::int64_t context_window,
                                        std::int64_t per_turn_max_tokens,
                                        std::int64_t reserve_tokens,
                                        std::int64_t safety_margin_tokens) {
  if (model_id == "MiniMax-M3" &&
      (context_window == 512000 || context_window == 1000000)) {
    return context_window * 9 / 10;
  }
  const std::int64_t output = per_turn_max_tokens > 0 ? per_turn_max_tokens : 0;
  const std::int64_t reserve = std::max(reserve_tokens, output + safety_margin_tokens);
  return std::max<std::int64_t>(1, context_window - reserve);
}

}  // namespace mcode::agent_modules::context_manager
