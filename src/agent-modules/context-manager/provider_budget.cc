#include "agent-modules/context-manager/provider_budget.h"

#include <algorithm>
#include <map>
#include <stdexcept>

#include "agent-modules/context-manager/token_estimator.h"

namespace mcode::agent_modules::context_manager {

ProviderBudget ResolveCompactionBudget(std::int64_t context_window,
                                       std::int64_t configured_max_output_tokens) {
  ProviderBudget budget;
  if (context_window <= 0) return budget;
  const std::int64_t configured_output =
      configured_max_output_tokens > 0 ? configured_max_output_tokens : 0;
  const std::int64_t output_floor = std::min<std::int64_t>(configured_output, 16384);
  budget.provider_input_limit = std::max<std::int64_t>(
      1, std::min({context_window * 95 / 100, context_window - 16384,
                   context_window - output_floor - 2048}));

  const std::int64_t output_reserve =
      std::min(configured_output, context_window / 4);
  const std::int64_t output_reserved_trigger =
      (context_window - output_reserve) * 95 / 100;
  budget.automatic_trigger_at =
      std::min(budget.provider_input_limit, std::max<std::int64_t>(1, output_reserved_trigger));
  return budget;
}

std::int64_t ResolveDynamicMaxTokens(std::int64_t context_window,
                                     std::int64_t configured_max_tokens,
                                     std::int64_t estimated_context_tokens,
                                     std::int64_t safety_margin_tokens,
                                     std::int64_t reserve_tokens) {
  if (context_window <= 0 || configured_max_tokens <= 0) return configured_max_tokens;
  const std::int64_t remaining =
      context_window - estimated_context_tokens - safety_margin_tokens;
  const std::int64_t floor = std::min<std::int64_t>(configured_max_tokens, reserve_tokens);
  return std::min(configured_max_tokens, std::max(floor, remaining));
}

std::int64_t PiDefaultThinkingBudget(const std::string& level) {
  static const std::map<std::string, std::int64_t> kBudgets = {
      {"minimal", 1024}, {"low", 2048}, {"medium", 8192}, {"high", 16384}};
  const auto it = kBudgets.find(level);
  return it == kBudgets.end() ? 0 : it->second;
}

namespace {

constexpr std::int64_t kMinOutputTokens = 1024;

// dynamic-max-tokens.ts thinkingBudgetTokens: only Anthropic requests with a
// reasoning level reserve a thinking budget out of the output budget.
std::int64_t ThinkingBudgetTokens(const agent_runtime::ModelConfig& model) {
  if (model.api != agent_runtime::Api::kAnthropicMessages) return 0;
  if (model.effort.empty() || model.effort == "off") return 0;
  const std::string level =
      model.effort == "xhigh" || model.effort == "max" ? "high" : model.effort;
  return PiDefaultThinkingBudget(level);
}

// estimatePiContextTokens: system prompt, one text per tool (name, description
// and parameters joined by newlines), then the messages.
std::int64_t EstimateRequestTokens(const agent_runtime::Context& context) {
  std::int64_t tokens = EstimateTextTokens(context.system_prompt);
  for (const agent_runtime::ToolSpec& tool : context.tools) {
    tokens += EstimateTextTokens(tool.name + "\n" + tool.description + "\n" +
                                 tool.parameters.dump());
  }
  return tokens + EstimateMessages(context.messages);
}

}  // namespace

CallBudget ResolveCallBudget(const agent_runtime::Context& context,
                             const agent_runtime::ModelConfig& model,
                             std::int64_t context_window, std::int64_t configured_max_tokens,
                             const Settings& settings) {
  CallBudget budget;
  budget.max_tokens = configured_max_tokens;
  if (context_window <= 0 || configured_max_tokens <= 0) return budget;
  try {
    const std::int64_t desired =
        ResolveDynamicMaxTokens(context_window, configured_max_tokens,
                                EstimateRequestTokens(context), settings.safety_margin_tokens,
                                settings.reserve_tokens);
    if (desired >= configured_max_tokens) return budget;
    budget.max_tokens =
        std::max(kMinOutputTokens, desired - ThinkingBudgetTokens(model));
    return budget;
  } catch (const std::exception&) {
    budget.max_tokens = 1;
    budget.disable_reasoning = true;
    return budget;
  }
}

}  // namespace mcode::agent_modules::context_manager
