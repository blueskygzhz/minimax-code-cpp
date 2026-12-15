#pragma once

// Turns the CLI/config model reference ("provider/model#variant") into a
// ModelConfig, and validates --effort against the model's roster entry.
// Mirrors packages/tui/src/headless/model-selection.ts.

#include <optional>
#include <string>

#include "agent-runtime/provider.h"
#include "config/config.h"
#include "config/model_catalog.h"

namespace mcode::agent_runtime {

struct ModelReference {
  std::string provider_id;
  std::string model_id;
  std::string variant;
};

// Requires "provider/model" or "provider/model#variant".
bool ParseModelReference(const std::string& text, ModelReference& out, std::string& error);

struct ModelResolution {
  ModelConfig model;
  config::ProviderSpec provider;
  config::ModelSpec spec;
};

// `max_tokens_override` of 0 keeps the catalog output limit.
bool ResolveModelConfig(const config::Config& config, const ModelReference& reference,
                        std::int64_t max_tokens_override, ModelResolution& out,
                        std::string& error);

// --effort is only valid for a model that advertises effort options.
bool ValidateEffort(const config::ModelSpec& spec, const std::string& model_reference,
                    const std::string& effort, std::string& error);

}  // namespace mcode::agent_runtime
