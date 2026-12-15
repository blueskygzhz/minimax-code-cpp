#include "agent-extension/context_manager.h"

#include "agent-modules/context-manager/manager.h"

#include <exception>
#include <optional>

namespace mcode::agent_extension {

AgentExtension ContextManagerExtension(ContextManagerExtensionOptions options) {
  auto before = std::move(options.before_llm_call);
  const std::int64_t context_window = options.context_window;
  const std::int64_t per_turn_max_tokens = options.per_turn_max_tokens;
  const std::string model_id = options.model_id;
  const agent_modules::context_manager::Settings settings = options.settings;
  auto summarize = std::move(options.summarize);
  auto recovery = std::move(options.recovery);
  auto on_compacted = std::move(options.on_compacted);
  auto on_decision = std::move(options.on_decision);
  auto on_error = std::move(options.on_error);
  auto segment = std::move(options.segment);
  auto turn_failure = std::move(options.turn_failure);

  return AgentExtension{
      options.id,
      options.description,
      [before, on_decision, on_error, context_window, per_turn_max_tokens, model_id, settings,
       summarize, recovery, on_compacted, segment, turn_failure](ExtensionApi& api) {
        if (turn_failure) api.TurnFailureHandler(turn_failure);
        api.BeforeLlmCallHandler([before, on_decision, on_error, context_window,
                                  per_turn_max_tokens, model_id, settings, summarize, recovery,
                                  on_compacted, segment](
                                     const BeforeLlmCallInput& input) -> BeforeLlmCallDecision {
          if (!before) {
            // Built-in checkpoint, fail-open like the reference. Admission runs
            // after it: only a context that compaction could not fit is refused.
            if (input.context == nullptr) return BeforeLlmCallDecision::Continue();
            const bool forced = recovery ? recovery(input.turn) : false;
            // The segment profile goes first. A segment commit replaces the history the built-in
            // checkpoint then reads; `kContinue` sends it, `kDefault` hands it over (spec 10.5).
            agent_runtime::Context base = *input.context;
            bool segment_replaced = false;
            if (segment) {
              if (const std::optional<agent_modules::segment_compaction::SegmentOutcome> outcome =
                      segment(input, forced)) {
                if (outcome->replaced) {
                  agent_modules::context_manager::CheckpointDecision record;
                  record.kind = agent_modules::context_manager::CheckpointDecision::Kind::
                      kReplaceMessages;
                  record.messages = outcome->messages;
                  record.tokens_before = outcome->tokens_before;
                  record.tokens_after = outcome->tokens_after;
                  if (on_compacted) on_compacted(input.turn, record, input.context->messages);
                  base.messages = outcome->messages;
                  segment_replaced = true;
                }
                if (outcome->kind == agent_modules::segment_compaction::SegmentOutcomeKind::kContinue) {
                  if (!segment_replaced) return BeforeLlmCallDecision::Continue();
                  BeforeLlmCallDecision replace =
                      BeforeLlmCallDecision::Replace(base.messages, "compaction");
                  replace.compacted = true;
                  return replace;
                }
              }
            }
            const agent_modules::context_manager::CheckpointDecision decision =
                agent_modules::context_manager::Checkpoint(base.messages, context_window,
                                                           per_turn_max_tokens, model_id, settings,
                                                           summarize, forced);
            const bool replaced =
                decision.kind ==
                agent_modules::context_manager::CheckpointDecision::Kind::kReplaceMessages;
            agent_modules::context_manager::Manager manager(settings);
            agent_runtime::Context after = base;
            if (replaced) {
              after.messages = decision.messages;
              if (on_compacted) on_compacted(input.turn, decision, base.messages);
            }
            const agent_modules::context_manager::Admission admission =
                replaced ? manager.AdmitFresh(after, context_window, per_turn_max_tokens, model_id)
                         : manager.Admit(after, context_window, per_turn_max_tokens, model_id);
            if (!admission.ok) {
              return BeforeLlmCallDecision::Fail("CONTEXT_WINDOW_EXCEEDED", admission.reason);
            }
            if (replaced) {
              BeforeLlmCallDecision replace =
                  BeforeLlmCallDecision::Replace(decision.messages, "compaction");
              replace.compacted = true;
              return replace;
            }
            if (segment_replaced) {
              BeforeLlmCallDecision replace =
                  BeforeLlmCallDecision::Replace(base.messages, "compaction");
              replace.compacted = true;
              return replace;
            }
            return BeforeLlmCallDecision::Continue();
          }
          BeforeLlmCallDecision decision;
          try {
            decision = before(input);
          } catch (const std::exception& error) {
            // Observer errors never shadow the manager failure.
            if (on_error) {
              try {
                on_error(error.what(), input);
              } catch (...) {
              }
            }
            throw;
          }
          // Decision observers are optional side effects; a reporting failure
          // must not replace a successful manager result.
          if (on_decision) {
            try {
              on_decision(decision, input);
            } catch (...) {
            }
          }
          return decision;
        });
      }};
}

}  // namespace mcode::agent_extension
