#include "agent-extension/api.h"

#include <algorithm>

namespace mcode::agent_extension {

LlmDecision LlmDecision::Retry(std::string reason, std::string prompt) {
  LlmDecision decision;
  decision.kind = LlmDecisionKind::kRetry;
  decision.reason = std::move(reason);
  decision.prompt = std::move(prompt);
  return decision;
}

LlmDecision LlmDecision::FollowUp(std::string reason, std::string prompt) {
  LlmDecision decision;
  decision.kind = LlmDecisionKind::kFollowUp;
  decision.reason = std::move(reason);
  decision.prompt = std::move(prompt);
  return decision;
}

LlmDecision LlmDecision::Fail(std::string reason) {
  LlmDecision decision;
  decision.kind = LlmDecisionKind::kFail;
  decision.reason = std::move(reason);
  return decision;
}

void ExtensionApi::BeforeToolCallHandler(BeforeToolCall handler) {
  before_tool_call_.push_back(std::move(handler));
}

void ExtensionApi::AfterToolCallHandler(AfterToolCall handler) {
  after_tool_call_.push_back(std::move(handler));
}

void ExtensionApi::StepEndHandler(StepEnd handler) { step_end_.push_back(std::move(handler)); }

void ExtensionApi::TurnEndHandler(TurnEnd handler) { turn_end_.push_back(std::move(handler)); }

void ExtensionApi::TurnStartHandler(TurnStart handler) {
  turn_start_.push_back(std::move(handler));
}

void ExtensionApi::AfterLlmCallHandler(AfterLlmCall handler) {
  after_llm_call_.push_back(std::move(handler));
}

void ExtensionApi::TurnFailureHandler(TurnFailure handler) {
  turn_failure_.push_back(std::move(handler));
}

TurnFailureDecision TurnFailureDecision::Recover(std::string reason, bool replay) {
  TurnFailureDecision decision;
  decision.kind = TurnFailureKind::kRecover;
  decision.reason = std::move(reason);
  decision.replay = replay;
  return decision;
}

TurnFailureDecision TurnFailureDecision::Restore() {
  TurnFailureDecision decision;
  decision.kind = TurnFailureKind::kRestore;
  return decision;
}

BeforeLlmCallDecision BeforeLlmCallDecision::Replace(std::vector<agent_runtime::Message> messages,
                                                    std::string reason) {
  BeforeLlmCallDecision decision;
  decision.kind = BeforeLlmCallKind::kReplaceMessages;
  decision.messages = std::move(messages);
  decision.reason = std::move(reason);
  return decision;
}

BeforeLlmCallDecision BeforeLlmCallDecision::Fail(std::string reason, std::string message) {
  BeforeLlmCallDecision decision;
  decision.kind = BeforeLlmCallKind::kFail;
  decision.reason = std::move(reason);
  decision.message = std::move(message);
  return decision;
}

void ExtensionApi::BeforeLlmCallHandler(BeforeLlmCall handler) {
  before_llm_call_.push_back(std::move(handler));
}

void ExtensionApi::AfterCompactionHandler(AfterCompaction handler) {
  after_compaction_.push_back(std::move(handler));
}

void ExtensionApi::OnLlmCallPrepared(LlmCallPreparedHandler handler) {
  llm_call_prepared_.push_back(std::move(handler));
}

void ExtensionApi::RegisterReminderProvider(std::string name, ReminderProvider provider) {
  reminder_providers_.emplace_back(std::move(name), std::move(provider));
}

void ExtensionApi::RegisterTool(ToolFactory factory) {
  tool_factories_.push_back(std::move(factory));
}

void ExtensionApi::ContributeSystemPrompt(SystemPromptContributor contributor) {
  system_prompt_contributors_.push_back(std::move(contributor));
}

void ExtensionApi::ContributeUserPromptPrefix(UserPromptContributor contributor) {
  user_prompt_contributors_.push_back(std::move(contributor));
}

void ExtensionSet::Add(AgentExtension extension) {
  if (extension.init) extension.init(api_);
  extensions_.push_back(std::move(extension));
}

std::vector<std::unique_ptr<agent_core::Tool>> ExtensionSet::Tools(const TurnCtx& turn) const {
  std::vector<std::unique_ptr<agent_core::Tool>> tools;
  for (const ExtensionApi::ToolFactory& factory : api_.tool_factories()) {
    if (std::unique_ptr<agent_core::Tool> tool = factory(turn)) tools.push_back(std::move(tool));
  }
  return tools;
}

std::string ExtensionSet::SystemPrompt(const TurnCtx& turn) const {
  std::string text;
  for (const ExtensionApi::SystemPromptContributor& contributor :
       api_.system_prompt_contributors()) {
    std::optional<std::string> block = contributor(turn);
    if (!block || block->empty()) continue;
    if (!text.empty()) text += "\n\n";
    text += *block;
  }
  return text;
}

std::vector<Reminder> ExtensionSet::Reminders(const TurnCtx& turn) const {
  std::vector<Reminder> reminders;
  for (const auto& [name, provider] : api_.reminder_providers()) {
    std::optional<std::string> content = provider(turn);
    if (!content || content->empty()) continue;
    reminders.push_back(Reminder{name, *content});
  }
  return reminders;
}

ToolDecision ExtensionSet::BeforeToolCall(ToolCallCtx& ctx) const {
  for (const ExtensionApi::BeforeToolCall& handler : api_.before_tool_call()) {
    ToolDecision decision = handler(ctx);
    if (decision.block) return decision;
  }
  return ToolDecision::Allow();
}

std::optional<std::string> ExtensionSet::AfterToolCall(const ToolCallCtx& ctx,
                                                       const std::string& text,
                                                       bool is_error) const {
  std::optional<std::string> current;
  for (const ExtensionApi::AfterToolCall& handler : api_.after_tool_call()) {
    std::optional<std::string> next =
        handler(ctx, current ? *current : text, is_error);
    if (next) current = std::move(next);
  }
  return current;
}

std::vector<std::string> ExtensionSet::StepEnd(const StepEndEvent& event) const {
  std::vector<std::string> steering;
  for (const ExtensionApi::StepEnd& handler : api_.step_end()) {
    for (std::string& text : handler(event)) {
      if (!text.empty()) steering.push_back(std::move(text));
    }
  }
  return steering;
}

LlmDecision ExtensionSet::AfterLlmCall(const AfterLlmCallEvent& event) const {
  for (const ExtensionApi::AfterLlmCall& handler : api_.after_llm_call()) {
    LlmDecision decision = handler(event);
    if (decision.kind != LlmDecisionKind::kContinue) return decision;
  }
  return LlmDecision::Continue();
}

TurnFailureDecision ExtensionSet::TurnFailure(const TurnFailureEvent& event) const {
  for (const ExtensionApi::TurnFailure& handler : api_.turn_failure()) {
    TurnFailureDecision decision = handler(event);
    if (decision.kind != TurnFailureKind::kContinue) return decision;
  }
  return TurnFailureDecision::Continue();
}

BeforeLlmCallDecision ExtensionSet::BeforeLlmCall(const BeforeLlmCallInput& input) const {
  BeforeLlmCallDecision decision = BeforeLlmCallDecision::Continue();
  for (const ExtensionApi::BeforeLlmCall& handler : api_.before_llm_call()) {
    decision = handler(input);
    if (decision.kind != BeforeLlmCallKind::kContinue) break;
  }
  if (decision.kind != BeforeLlmCallKind::kReplaceMessages || !decision.compacted ||
      input.context == nullptr || api_.after_compaction().empty()) {
    return decision;
  }
  // After a compaction the hooks see the replaced history, as the reference's
  // after-compaction hook does. Their replacement is request-only.
  agent_runtime::Context compacted = *input.context;
  compacted.messages = decision.messages;
  const BeforeLlmCallInput after{input.turn, &compacted};
  for (const ExtensionApi::AfterCompaction& handler : api_.after_compaction()) {
    BeforeLlmCallDecision next = handler(after);
    if (next.kind == BeforeLlmCallKind::kFail) return next;
    if (next.kind == BeforeLlmCallKind::kReplaceMessages) {
      decision.request_messages = std::move(next.messages);
      break;
    }
  }
  return decision;
}

std::vector<AgentExtension> WithDefaultExtensions(std::vector<AgentExtension> host,
                                                  std::vector<AgentExtension> defaults) {
  std::vector<AgentExtension> merged;
  merged.reserve(host.size() + defaults.size());
  for (AgentExtension& extension : host) {
    const bool shadowed = std::any_of(
        defaults.begin(), defaults.end(),
        [&extension](const AgentExtension& value) { return value.id == extension.id; });
    if (!shadowed) merged.push_back(std::move(extension));
  }
  for (AgentExtension& extension : defaults) merged.push_back(std::move(extension));
  return merged;
}

void ExtensionSet::OnLlmCallPrepared(const LlmCallPrepared& input) const {
  for (const ExtensionApi::LlmCallPreparedHandler& handler : api_.llm_call_prepared()) {
    handler(input);
  }
}

void ExtensionSet::TurnStart(const TurnCtx& turn) const {
  for (const ExtensionApi::TurnStart& handler : api_.turn_start()) handler(turn);
}

void ExtensionSet::TurnEnd(const TurnCtx& turn) const {
  for (const ExtensionApi::TurnEnd& handler : api_.turn_end()) handler(turn);
}

}  // namespace mcode::agent_extension
