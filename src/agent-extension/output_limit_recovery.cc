#include "agent-extension/output_limit_recovery.h"

#include <map>
#include <memory>

#include "agent-modules/system-reminder/envelope.h"

namespace mcode::agent_extension {
namespace system_reminder = mcode::agent_modules::system_reminder;

namespace {

const char* const kReasoningHint =
    "Your previous response hit the output token limit while you were still reasoning, before it "
    "produced any text or tool call. That partial reasoning is kept above. Do not start over or "
    "repeat it: continue from where it stopped, keep the rest of the reasoning brief, and produce "
    "your answer or next tool call well within the output limit. Break the remaining work into "
    "smaller steps.";

const char* const kToolCallHint =
    "Your previous response hit the output token limit while it was still writing a tool call, so "
    "the response was discarded and that tool call was not run. Continue from the conversation "
    "above: reason much more briefly and produce your answer or next tool call well within the "
    "output limit. If the tool call itself is large, such as writing a long file, split it into "
    "smaller calls.";

const char* const kDiscardedReasoningHint =
    "Your previous response hit the output token limit before it produced any text or tool call, "
    "and nothing of it could be kept. Continue from the conversation above: reason much more "
    "briefly and produce your answer or next tool call well within the output limit.";

const char* const kCompactedHint =
    "Your reasoning that was cut off by the output token limit is no longer shown in full: the "
    "earlier conversation, including that reasoning, has been compacted into the summary above. "
    "Continue from the summary without working out the plan again: produce your next tool call "
    "now, keep any further reasoning brief, and split large work into smaller steps.";

std::string WrapReminder(const char* body) {
  return system_reminder::Wrap({body});
}

bool HasVisibleText(const agent_runtime::AssistantMessage& message) {
  for (const agent_runtime::ContentBlock& block : message.content) {
    if (const auto* text = std::get_if<agent_runtime::TextBlock>(&block)) {
      if (text->text.find_first_not_of(" \t\r\n") != std::string::npos) return true;
    }
  }
  return false;
}

bool HasReasoning(const agent_runtime::AssistantMessage& message) {
  for (const agent_runtime::ContentBlock& block : message.content) {
    if (const auto* thinking = std::get_if<agent_runtime::ThinkingBlock>(&block)) {
      if (thinking->thinking.find_first_not_of(" \t\r\n") != std::string::npos) return true;
    }
  }
  return false;
}

bool HasToolCall(const agent_runtime::AssistantMessage& message) {
  for (const agent_runtime::ContentBlock& block : message.content) {
    if (std::holds_alternative<agent_runtime::ToolCallBlock>(block)) return true;
  }
  return false;
}

std::string RunKey(const TurnCtx& turn) { return turn.session_id + "\x1f" + turn.turn_id; }

}  // namespace

bool IsOutputLimitCutOff(const agent_runtime::AssistantMessage& message) {
  return message.stop_reason == agent_runtime::StopReason::kLength && !HasVisibleText(message);
}

OutputLimitDecision DecideOutputLimitRecovery(const agent_runtime::AssistantMessage& message,
                                              int attempts, int max_retries) {
  OutputLimitDecision decision;
  if (message.stop_reason != agent_runtime::StopReason::kLength || HasVisibleText(message)) {
    const bool settled = message.stop_reason != agent_runtime::StopReason::kError &&
                         message.stop_reason != agent_runtime::StopReason::kAborted;
    if (attempts > 0 && settled) {
      decision.kind = OutputLimitDecisionKind::kRecovered;
      decision.attempts = attempts;
    }
    return decision;
  }

  decision.truncated_tool_call = HasToolCall(message);
  if (attempts >= (max_retries > 0 ? max_retries : kDefaultOutputLimitMaxRetries)) {
    decision.kind = OutputLimitDecisionKind::kExhausted;
    decision.attempts = attempts;
    return decision;
  }
  if (HasReasoning(message) && !decision.truncated_tool_call) {
    decision.kind = OutputLimitDecisionKind::kContinue;
    decision.attempts = attempts + 1;
    decision.prompt = WrapReminder(kReasoningHint);
    return decision;
  }
  decision.kind = OutputLimitDecisionKind::kRetry;
  decision.attempts = attempts + 1;
  decision.prompt = WrapReminder(decision.truncated_tool_call ? kToolCallHint
                                                              : kDiscardedReasoningHint);
  return decision;
}

std::string OutputLimitCompactedPrompt() { return WrapReminder(kCompactedHint); }

AgentExtension OutputLimitRecoveryExtension(OutputLimitRecoveryExtensionOptions options) {
  struct StepState {
    int attempts = 0;
    bool continuing = false;
  };
  auto steps = std::make_shared<std::map<std::string, StepState>>();
  const int max_retries = options.max_retries;
  auto on_continue = std::move(options.on_continue);
  auto on_retry = std::move(options.on_retry);
  auto on_recovered = std::move(options.on_recovered);
  auto on_exhausted = std::move(options.on_exhausted);

  auto notify = [](const auto& observer, const OutputLimitRecoveryObservation& observation) {
    if (!observer) return;
    try {
      observer(observation);
    } catch (...) {
    }
  };

  return AgentExtension{
      options.id,
      options.description,
      [steps, max_retries, notify, on_continue, on_retry, on_recovered,
       on_exhausted](ExtensionApi& api) {
        api.AfterLlmCallHandler(
            [steps, max_retries, notify, on_continue, on_retry, on_recovered,
             on_exhausted](const AfterLlmCallEvent& event) -> LlmDecision {
          if (event.message == nullptr) return LlmDecision::Continue();
          const std::string key = RunKey(event.turn);
          auto it = steps->find(key);
          const int attempts = it == steps->end() ? 0 : it->second.attempts;
          const OutputLimitDecision decision =
              DecideOutputLimitRecovery(*event.message, attempts, max_retries);
          OutputLimitRecoveryObservation observation{event.turn.session_id, event.turn.turn_id,
                                                     decision.attempts,
                                                     decision.truncated_tool_call,
                                                     event.message->model};
          switch (decision.kind) {
            case OutputLimitDecisionKind::kNone:
              return LlmDecision::Continue();
            case OutputLimitDecisionKind::kRecovered:
              steps->erase(key);
              notify(on_recovered, observation);
              return LlmDecision::Continue();
            case OutputLimitDecisionKind::kContinue:
              (*steps)[key] = StepState{decision.attempts, true};
              notify(on_continue, observation);
              return LlmDecision::FollowUp(kOutputLimitRetryReason, decision.prompt);
            case OutputLimitDecisionKind::kRetry:
              (*steps)[key] = StepState{decision.attempts, false};
              notify(on_retry, observation);
              return LlmDecision::Retry(kOutputLimitRetryReason, decision.prompt);
            case OutputLimitDecisionKind::kExhausted:
              steps->erase(key);
              notify(on_exhausted, observation);
              return LlmDecision::Fail(kOutputLimitExhaustedReason);
          }
          return LlmDecision::Continue();
        });

        // Request-only hint for a continuation whose kept reasoning a compaction
        // folded into the summary: the continuation hint would point at nothing.
        api.AfterCompactionHandler([steps](const BeforeLlmCallInput& input) -> BeforeLlmCallDecision {
          if (input.context == nullptr) return BeforeLlmCallDecision::Continue();
          const auto it = steps->find(RunKey(input.turn));
          if (it == steps->end() || !it->second.continuing) return BeforeLlmCallDecision::Continue();
          for (const agent_runtime::Message& message : input.context->messages) {
            const auto* assistant = std::get_if<agent_runtime::AssistantMessage>(&message);
            if (assistant != nullptr && IsOutputLimitCutOff(*assistant)) {
              return BeforeLlmCallDecision::Continue();
            }
          }
          std::vector<agent_runtime::Message> messages = input.context->messages;
          messages.push_back(agent_runtime::UserMessage{OutputLimitCompactedPrompt(),
                                                        agent_runtime::NowMillis()});
          return BeforeLlmCallDecision::Replace(std::move(messages),
                                                "output-limit-continuation-after-compaction");
        });

        api.TurnEndHandler([steps](const TurnCtx& turn) { steps->erase(RunKey(turn)); });
      }};
}

}  // namespace mcode::agent_extension
