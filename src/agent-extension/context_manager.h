#pragma once

// `contextManagerExtension`: installs the context manager's pre-call decision
// through `before_llm_call`. Mirrors
// packages/agent-extension/src/context-manager.ts.
//
// The compaction itself is not ported, so the host decision normally answers
// `continue`; the seam exists so a host that owns compaction can replace the
// message list (PiBeforeLlmCallHookDecision.replaceMessages).

#include <functional>
#include <optional>

#include "agent-extension/api.h"
#include "agent-modules/context-manager/compaction.h"
#include "agent-modules/context-manager/settings.h"
#include "agent-modules/segment-compaction/coordinator.h"

namespace mcode::agent_extension {

struct ContextManagerExtensionOptions {
  // Host-owned pre-call decision, usually `manager.beforeLlmCall`. When unset,
  // the built-in checkpoint below is used.
  std::function<BeforeLlmCallDecision(const BeforeLlmCallInput&)> before_llm_call;
  // Built-in compaction (packages/agent-modules/context-manager) used when
  // `before_llm_call` is empty.
  std::int64_t context_window = 0;
  std::int64_t per_turn_max_tokens = 0;
  std::string model_id;
  agent_modules::context_manager::Settings settings =
      agent_modules::context_manager::Defaults();
  agent_modules::context_manager::SummaryGenerator summarize;
  // Set after a provider rejected the request for size; forces compaction.
  std::function<bool(const TurnCtx&)> recovery;
  // The segment profile's decision (spec 10, 11), asked before the built-in checkpoint. `recovery`
  // is the provider-rejection flag of this call. nullopt leaves the call to the built-in path,
  // which is the whole behaviour when the profile is off.
  std::function<std::optional<agent_modules::segment_compaction::SegmentOutcome>(
      const BeforeLlmCallInput& input, bool recovery)>
      segment;
  // Called when a compaction replaced the history of the call (the host must
  // persist the replacement, not append to it). `before` is the history the
  // replacement replaced (the archive's pre-image).
  std::function<void(const TurnCtx&, const agent_modules::context_manager::CheckpointDecision&,
                     const std::vector<agent_runtime::Message>& before)>
      on_compacted;
  // The turn-failure decision of the segment profile (onTurnFailing, spec 3.4): asked when a Turn's
  // provider error is about to end it. Unset, failures end the Turn as they do without a profile.
  std::function<TurnFailureDecision(const TurnFailureEvent&)> turn_failure;
  std::function<void(const BeforeLlmCallDecision&, const BeforeLlmCallInput&)> on_decision;
  std::function<void(const std::string&, const BeforeLlmCallInput&)> on_error;
  std::string id = "context-manager";
  std::string description =
      "Compact conversation history before each LLM call to keep the context window under "
      "threshold.";
};

AgentExtension ContextManagerExtension(ContextManagerExtensionOptions options);

}  // namespace mcode::agent_extension
