#pragma once

// Provider admission budgets. Mirrors packages/agent-modules/context-manager/
// src/provider-budget.ts for the subset used before one request.

#include <cstdint>
#include <string>

#include "agent-modules/context-manager/settings.h"
#include "agent-runtime/provider.h"
#include "agent-runtime/types.h"

namespace mcode::agent_modules::context_manager {

struct ProviderBudget {
  std::int64_t provider_input_limit = 0;
  std::int64_t automatic_trigger_at = 0;
};

// 95% of the window, minus the reserve and the output floor.
ProviderBudget ResolveCompactionBudget(std::int64_t context_window,
                                       std::int64_t configured_max_output_tokens);

// Shrinks the output budget when the estimated input is large.
std::int64_t ResolveDynamicMaxTokens(std::int64_t context_window,
                                     std::int64_t configured_max_tokens,
                                     std::int64_t estimated_context_tokens,
                                     std::int64_t safety_margin_tokens = 2048,
                                     std::int64_t reserve_tokens = 16384);

// PI_DEFAULT_THINKING_BUDGETS of dynamic-max-tokens.ts; 0 for other levels.
std::int64_t PiDefaultThinkingBudget(const std::string& level);

struct CallBudget {
  std::int64_t max_tokens = 0;
  bool disable_reasoning = false;
};

// Output budget of one model call (dynamic-max-tokens.ts resolveCallBudget):
// the desired output from the window and the request's estimated input,
// never below 1024 tokens, less the thinking budget of an Anthropic request
// with reasoning. A failing estimate falls back to 1 token with reasoning off.
CallBudget ResolveCallBudget(const agent_runtime::Context& context,
                             const agent_runtime::ModelConfig& model,
                             std::int64_t context_window, std::int64_t configured_max_tokens,
                             const Settings& settings);

}  // namespace mcode::agent_modules::context_manager
