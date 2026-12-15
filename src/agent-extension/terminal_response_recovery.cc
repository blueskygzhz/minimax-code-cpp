#include "agent-extension/terminal_response_recovery.h"

#include <map>
#include <memory>

namespace mcode::agent_extension {

namespace {

struct RecoveryState {
  enum class LastBatch { kNone, kSuccess, kError } last_batch = LastBatch::kNone;
  int attempts = 0;
  bool recovery_pending = false;
};

std::string RunKey(const TurnCtx& turn) { return turn.session_id + "\x1f" + turn.turn_id; }

bool HasVisibleText(const agent_runtime::AssistantMessage& message) {
  for (const agent_runtime::ContentBlock& block : message.content) {
    if (const auto* text = std::get_if<agent_runtime::TextBlock>(&block)) {
      if (!text->text.empty() && text->text.find_first_not_of(" \t\r\n") != std::string::npos) {
        return true;
      }
    }
  }
  return false;
}

bool HasToolIntent(const agent_runtime::AssistantMessage& message) {
  for (const agent_runtime::ContentBlock& block : message.content) {
    if (std::holds_alternative<agent_runtime::ToolCallBlock>(block)) return true;
  }
  return false;
}

}  // namespace

AgentExtension TerminalResponseRecoveryExtension(
    TerminalResponseRecoveryExtensionOptions options) {
  auto states = std::make_shared<std::map<std::string, RecoveryState>>();
  auto on_recovered = std::move(options.on_recovered);
  auto on_failed = std::move(options.on_failed);
  std::string retry_prompt = options.retry_prompt.empty() ? kTerminalEmptyRetryPrompt
                                                          : options.retry_prompt;

  return AgentExtension{
      options.id,
      options.description,
      [states, on_recovered, on_failed, retry_prompt](ExtensionApi& api) {
        api.StepEndHandler([states](const StepEndEvent& event) {
          RecoveryState& state = (*states)[RunKey(event.turn)];
          if (event.tool_results.empty()) {
            state.last_batch = RecoveryState::LastBatch::kNone;
            return std::vector<std::string>{};
          }
          bool has_error = false;
          for (const agent_runtime::ToolResultMessage& result : event.tool_results) {
            if (result.is_error) has_error = true;
          }
          state.last_batch =
              has_error ? RecoveryState::LastBatch::kError : RecoveryState::LastBatch::kSuccess;
          return std::vector<std::string>{};
        });

        api.AfterLlmCallHandler([states, on_recovered, on_failed,
                                 retry_prompt](const AfterLlmCallEvent& event) -> LlmDecision {
          if (event.message == nullptr) return LlmDecision::Continue();
          RecoveryState& state = (*states)[RunKey(event.turn)];
          const agent_runtime::StopReason stop = event.message->stop_reason;
          if (stop == agent_runtime::StopReason::kError ||
              stop == agent_runtime::StopReason::kAborted) {
            return LlmDecision::Continue();
          }

          const bool has_tool_intent = HasToolIntent(*event.message);
          const bool has_text = HasVisibleText(*event.message);
          if (has_tool_intent || has_text) {
            if (state.recovery_pending && has_text) {
              state.recovery_pending = false;
              if (on_recovered) {
                try {
                  on_recovered(TerminalRecoveryObservation{event.turn.session_id,
                                                           event.turn.turn_id, state.attempts});
                } catch (...) {
                }
              }
            }
            return LlmDecision::Continue();
          }

          if (state.recovery_pending) {
            state.attempts += 1;
            if (on_failed) {
              try {
                on_failed(TerminalRecoveryObservation{event.turn.session_id, event.turn.turn_id,
                                                      state.attempts});
              } catch (...) {
              }
            }
            return LlmDecision::Fail("terminal_empty");
          }

          if (state.last_batch != RecoveryState::LastBatch::kSuccess) return LlmDecision::Continue();

          state.attempts = 1;
          state.recovery_pending = true;
          return LlmDecision::Retry("terminal_empty", retry_prompt);
        });

        api.TurnEndHandler([states](const TurnCtx& turn) { states->erase(RunKey(turn)); });
      }};
}

}  // namespace mcode::agent_extension
