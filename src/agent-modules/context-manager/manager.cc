#include "agent-modules/context-manager/manager.h"

#include "agent-modules/context-manager/provider_budget.h"
#include "agent-modules/context-manager/token_estimator.h"

namespace mcode::agent_modules::context_manager {

namespace {

Admission Judge(std::int64_t tokens, std::int64_t window, std::int64_t configured_max_tokens,
                const std::string& model_id, const Settings& settings) {
  Admission admission;
  admission.estimated_tokens = tokens;
  const ProviderBudget budget = ResolveCompactionBudget(window, configured_max_tokens);
  admission.provider_input_limit = budget.provider_input_limit;
  admission.dynamic_max_tokens = ResolveDynamicMaxTokens(
      window, configured_max_tokens, tokens, settings.safety_margin_tokens,
      settings.reserve_tokens);
  if (tokens > budget.provider_input_limit) {
    admission.ok = false;
    admission.reason = "Estimated context (" + std::to_string(tokens) +
                       " tokens) exceeds the provider input limit (" +
                       std::to_string(budget.provider_input_limit) + " tokens) for " +
                       (model_id.empty() ? std::string("the model") : model_id) +
                       " even after compaction.";
  }
  return admission;
}

}  // namespace

Admission Manager::Admit(const agent_runtime::Context& context,
                         std::int64_t context_window, std::int64_t configured_max_tokens,
                         const std::string& model_id) const {
  const std::int64_t window =
      context_window > 0 ? context_window : settings_.context_window_fallback;
  return Judge(EstimateContext(context).tokens, window, configured_max_tokens, model_id,
               settings_);
}

Admission Manager::AdmitFresh(const agent_runtime::Context& context,
                              std::int64_t context_window, std::int64_t configured_max_tokens,
                              const std::string& model_id) const {
  const std::int64_t window =
      context_window > 0 ? context_window : settings_.context_window_fallback;
  std::int64_t tokens = EstimateTextTokens(context.system_prompt);
  for (const agent_runtime::ToolSpec& tool : context.tools) {
    tokens += EstimateTextTokens(tool.name) + EstimateTextTokens(tool.description) +
              EstimateTextTokens(tool.parameters.dump());
  }
  tokens += EstimateMessages(context.messages);
  return Judge(tokens, window, configured_max_tokens, model_id, settings_);
}

}  // namespace mcode::agent_modules::context_manager
