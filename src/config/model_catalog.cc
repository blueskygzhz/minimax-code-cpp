#include "config/model_catalog.h"

namespace mcode::config {
namespace {

const std::vector<ProviderSpec>& Providers() {
  static const std::vector<ProviderSpec> providers = {
      {"minimax", "openai-completions", "https://api.minimax.io/v1", "MINIMAX_API_KEY"},
      {"minimax-anthropic", "anthropic-messages", "https://api.minimax.io/anthropic",
       "MINIMAX_API_KEY"},
      {"anthropic", "anthropic-messages", "https://api.anthropic.com", "ANTHROPIC_API_KEY"},
      {"openai", "openai-completions", "https://api.openai.com/v1", "OPENAI_API_KEY"},
  };
  return providers;
}

const std::vector<ModelSpec>& Models() {
  static const std::vector<ModelSpec> models = {
      {"minimax",
       "MiniMax-M4",
       "M4",
       true,
       true,
       400000,
       128000,
       {"default", "low", "medium", "high", "xhigh", "max"},
       "default"},
      {"minimax",
       "MiniMax-M3",
       "MiniMax-M3",
       true,
       true,
       512000,
       128000,
       {},
       ""},
      {"minimax",
       "MiniMax-M3.1-Flash",
       "M3.1-Flash",
       true,
       true,
       512000,
       128000,
       {"default", "low", "medium", "high", "xhigh", "max"},
       "default"},
  };
  return models;
}

}  // namespace

std::vector<ProviderSpec> DefaultProviders() { return Providers(); }

std::vector<ModelSpec> DefaultModels() { return Models(); }

const ProviderSpec* FindProvider(const std::string& id) {
  for (const ProviderSpec& provider : Providers()) {
    if (provider.id == id) return &provider;
  }
  return nullptr;
}

const ModelSpec* FindModel(const std::string& provider_id, const std::string& model_id) {
  for (const ModelSpec& model : Models()) {
    if (model.provider_id == provider_id && model.model_id == model_id) return &model;
  }
  return nullptr;
}

ModelSpec ResolveModel(const std::string& provider_id, const std::string& model_id) {
  if (const ModelSpec* model = FindModel(provider_id, model_id)) return *model;
  ModelSpec fallback;
  fallback.provider_id = provider_id;
  fallback.model_id = model_id;
  fallback.display_name = model_id;
  fallback.context_window = 0;
  fallback.output_limit = 8192;
  return fallback;
}

}  // namespace mcode::config
