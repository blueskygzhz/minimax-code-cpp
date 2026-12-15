#pragma once

// Per-request admission: estimate the context, enforce the provider input
// limit and shrink the output budget. Compaction beyond the limit is not
// ported; the turn fails with CONTEXT_WINDOW_EXCEEDED instead.

#include <cstdint>
#include <string>

#include "agent-modules/context-manager/settings.h"
#include "agent-runtime/types.h"

namespace mcode::agent_modules::context_manager {

struct Admission {
  bool ok = true;
  std::int64_t estimated_tokens = 0;
  std::int64_t provider_input_limit = 0;
  std::int64_t dynamic_max_tokens = 0;
  std::string reason;
};

class Manager {
 public:
  explicit Manager(Settings settings = Defaults()) : settings_(settings) {}

  // Anchored on provider usage (EstimateContext): the normal pre-call check.
  Admission Admit(const agent_runtime::Context& context,
                  std::int64_t context_window, std::int64_t configured_max_tokens,
                  const std::string& model_id) const;

  // Fresh estimate with no usage anchor: used after a compaction, because the
  // anchor of a kept message predates the replacement and would overstate it.
  Admission AdmitFresh(const agent_runtime::Context& context,
                       std::int64_t context_window, std::int64_t configured_max_tokens,
                       const std::string& model_id) const;

  const Settings& settings() const { return settings_; }

 private:
  Settings settings_;
};

}  // namespace mcode::agent_modules::context_manager
