#pragma once

// First-run model roster and provider defaults. Mirrors
// packages/config/src/minimax-model-catalog.ts: the same ids, context limits,
// effort options and thinking modes. A remote snapshot is not ported; the
// built-in roster plus config overrides are authoritative here.

#include <cstdint>
#include <string>
#include <vector>

namespace mcode::config {

struct ProviderSpec {
  std::string id;
  std::string api;  // "openai-completions" | "anthropic-messages"
  std::string base_url;
  std::string api_key_env;
};

struct ModelSpec {
  std::string provider_id;
  std::string model_id;
  std::string display_name;
  bool reasoning = true;
  bool tool_call = true;
  std::int64_t context_window = 0;
  std::int64_t output_limit = 8192;
  std::vector<std::string> effort_options;
  std::string default_effort;
};

std::vector<ProviderSpec> DefaultProviders();
std::vector<ModelSpec> DefaultModels();

const ProviderSpec* FindProvider(const std::string& id);
const ModelSpec* FindModel(const std::string& provider_id, const std::string& model_id);

// Returns the catalog entry, or a fallback derived from the id when the model
// is not in the built-in roster (custom provider or a newly released model).
ModelSpec ResolveModel(const std::string& provider_id, const std::string& model_id);

}  // namespace mcode::config
