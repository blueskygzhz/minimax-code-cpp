#include "agent-runtime/model_resolver.h"

#include <algorithm>

#include "shared/strings.h"

namespace mcode::agent_runtime {

bool ParseModelReference(const std::string& text, ModelReference& out, std::string& error) {
  const std::string value = shared::Trim(text);
  const std::size_t slash = value.find('/');
  if (slash == std::string::npos || slash == 0 || slash + 1 >= value.size()) {
    error = "--model must use provider/model or provider/model#variant";
    return false;
  }
  out.provider_id = value.substr(0, slash);
  std::string model_and_variant = value.substr(slash + 1);
  const std::size_t hash = model_and_variant.rfind('#');
  if (hash != std::string::npos) {
    out.model_id = model_and_variant.substr(0, hash);
    out.variant = model_and_variant.substr(hash + 1);
    if (out.model_id.empty() || out.variant.empty()) {
      error = "--model must use provider/model or provider/model#variant";
      return false;
    }
  } else {
    out.model_id = model_and_variant;
  }
  if (out.model_id.empty()) {
    error = "--model must use provider/model or provider/model#variant";
    return false;
  }
  return true;
}

bool ResolveModelConfig(const config::Config& config, const ModelReference& reference,
                        std::int64_t max_tokens_override, ModelResolution& out,
                        std::string& error) {
  auto configured = config.providers.find(reference.provider_id);
  config::ProviderConfig provider_config;
  if (configured != config.providers.end()) {
    provider_config = configured->second;
  } else if (const config::ProviderSpec* spec = config::FindProvider(reference.provider_id)) {
    provider_config.id = spec->id;
    provider_config.api = spec->api;
    provider_config.base_url = spec->base_url;
    provider_config.api_key_env = spec->api_key_env;
  } else {
    error = "unknown provider \"" + reference.provider_id + "\"";
    return false;
  }

  std::optional<Api> api = ApiFromName(provider_config.api);
  if (!api) {
    error = "provider \"" + reference.provider_id + "\" has unknown api \"" +
            provider_config.api + "\"";
    return false;
  }

  config::ModelSpec spec = config::ResolveModel(reference.provider_id, reference.model_id);
  ModelConfig model;
  model.id = reference.model_id;
  model.provider_id = reference.provider_id;
  model.variant = reference.variant;
  model.api = *api;
  model.base_url = provider_config.base_url;
  model.api_key = config::ResolveApiKey(config, provider_config);
  model.max_tokens = max_tokens_override > 0 ? max_tokens_override : spec.output_limit;
  model.context_window = spec.context_window;
  model.reasoning = spec.reasoning;
  model.max_tokens_field = provider_config.max_tokens_field;
  model.supports_usage_in_streaming = provider_config.supports_usage_in_streaming;
  model.supports_reasoning_effort = provider_config.supports_reasoning_effort;
  model.thinking_format = provider_config.thinking_format;

  const auto model_config = provider_config.models.find(reference.model_id);
  if (model_config != provider_config.models.end()) {
    const config::ModelConfigOverrides& overrides = model_config->second;
    if (overrides.reasoning) model.reasoning = *overrides.reasoning;
    if (overrides.compat.max_tokens_field) {
      model.max_tokens_field = overrides.compat.max_tokens_field;
    }
    if (overrides.compat.supports_usage_in_streaming) {
      model.supports_usage_in_streaming = overrides.compat.supports_usage_in_streaming;
    }
    if (overrides.compat.supports_reasoning_effort) {
      model.supports_reasoning_effort = overrides.compat.supports_reasoning_effort;
    }
    if (overrides.compat.thinking_format) {
      model.thinking_format = overrides.compat.thinking_format;
    }
    model.thinking_level_map = overrides.thinking_level_map;
  }

  out.provider.id = provider_config.id.empty() ? reference.provider_id : provider_config.id;
  out.provider.api = provider_config.api;
  out.provider.base_url = provider_config.base_url;
  out.provider.api_key_env = provider_config.api_key_env;
  out.spec = spec;
  out.model = model;
  return true;
}

bool ValidateEffort(const config::ModelSpec& spec, const std::string& model_reference,
                    const std::string& effort, std::string& error) {
  if (!protocol::IsKnownEffort(effort)) {
    error = "--effort must be one of: default, low, medium, high, xhigh, max";
    return false;
  }
  if (spec.effort_options.empty()) {
    error = model_reference + " does not support reasoning effort selection, so --effort " +
            effort + " cannot be applied.";
    return false;
  }
  if (std::find(spec.effort_options.begin(), spec.effort_options.end(), effort) ==
      spec.effort_options.end()) {
    error = "--effort " + effort + " is not available for " + model_reference +
            ". Available levels: " + shared::Join(spec.effort_options, ", ") + ".";
    return false;
  }
  return true;
}

}  // namespace mcode::agent_runtime
