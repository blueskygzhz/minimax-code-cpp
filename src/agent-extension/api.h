#pragma once

// Extension SPI: the glue layer between the agent modules and the turn runner.
// Mirrors `@mavis/agent-runtime`'s ExtensionAPI / AgentExtension
// (packages/agent-runtime/src/types.ts) for the hooks a headless Turn uses:
// tool call interception, step and turn boundaries, LLM call preparation,
// system-prompt contributions and reminder providers.
//
// Adapters live next to this header with the same file names as
// packages/agent-extension/src.

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <memory>

#include "agent-core/tools.h"
#include "agent-runtime/types.h"

namespace mcode::agent_extension {

// Read-only projection of the Turn a hook runs in (TurnAssemblyCtx).
struct TurnCtx {
  std::string session_id;
  std::string turn_id;
  std::string agent_name;
  std::string workspace_dir;
  std::string user_input;
  bool plan = false;
};

struct ToolCallCtx {
  TurnCtx turn;
  std::string tool_call_id;
  std::string tool_name;
  // Mutable: an allow decision may rewrite the arguments in place.
  nlohmann::json* args = nullptr;
  const agent_core::ToolDefinition* definition = nullptr;
  // The assistant message that requested this call (wrap_up checks its text).
  const agent_runtime::AssistantMessage* assistant_message = nullptr;
};

struct StepEndEvent {
  TurnCtx turn;
  std::vector<agent_runtime::ToolResultMessage> tool_results;
  // Arguments of each call, parallel to `tool_results`.
  std::vector<nlohmann::json> tool_arguments;
  bool aborted = false;
  // Trusted pre-dispatch permission facts, identified by tool call ID.
  std::vector<std::string> permission_blocked_tool_call_ids;
  // Optional source-owned structured error codes, parallel to `tool_results`.
  std::vector<std::string> tool_error_codes;
};

struct AfterLlmCallEvent {
  TurnCtx turn;
  const agent_runtime::AssistantMessage* message = nullptr;
  int step = 0;
};

struct LlmCallPrepared {
  TurnCtx turn;
  std::string system_prompt;
  std::vector<agent_runtime::ToolSpec> tools;
  std::string model_id;
  std::string provider_id;
  std::string api;
  std::string thinking_level;
  std::int64_t max_tokens = 0;
  std::int64_t host_max_output_tokens = 0;
};

struct BeforeLlmCallInput {
  TurnCtx turn;
  const agent_runtime::Context* context = nullptr;
};

// Result of `before_llm_call` (Pi's PiBeforeLlmCallHookDecision).
enum class BeforeLlmCallKind { kContinue, kReplaceMessages, kFail };

struct BeforeLlmCallDecision {
  BeforeLlmCallKind kind = BeforeLlmCallKind::kContinue;
  std::string reason;
  // Human-readable text for kFail; `reason` stays the stable code.
  std::string message;
  // Used by kReplaceMessages: the conversation the next call should send.
  std::vector<agent_runtime::Message> messages;
  // Set by the built-in compaction when it replaced the history of this call.
  // The after-compaction handlers run only for such a decision.
  bool compacted = false;
  // Request-only override for this call (Pi's replaceRequestMessages): the
  // model sees these messages, the persisted history keeps `messages`. Filled
  // by ExtensionSet::BeforeLlmCall from the after-compaction handlers.
  std::optional<std::vector<agent_runtime::Message>> request_messages;

  static BeforeLlmCallDecision Continue() { return {}; }
  static BeforeLlmCallDecision Replace(std::vector<agent_runtime::Message> messages,
                                       std::string reason = "");
  static BeforeLlmCallDecision Fail(std::string reason, std::string message = "");
};

// Result of `after_llm_call` (Pi's AfterLlmCall decision).
enum class LlmDecisionKind { kContinue, kRetry, kFollowUp, kFail };

struct LlmDecision {
  LlmDecisionKind kind = LlmDecisionKind::kContinue;
  std::string reason;
  std::string prompt;

  static LlmDecision Continue() { return {}; }
  static LlmDecision Retry(std::string reason, std::string prompt);
  static LlmDecision FollowUp(std::string reason, std::string prompt);
  static LlmDecision Fail(std::string reason);
};

// Why a Turn is about to end as failed (Pi's PiTurnFailure).
enum class TurnFailureReasonKind {
  // The provider (or the host while preparing the call) reported an error response.
  kProviderError,
  // An after_llm_call hook rejected the response with `fail`.
  kResponseRejected,
  // An after_llm_call hook threw.
  kHookError,
};

// A provider error that is about to end the Turn as failed (Pi's PiTurnFailureHookInput).
struct TurnFailureEvent {
  TurnCtx turn;
  TurnFailureReasonKind kind = TurnFailureReasonKind::kProviderError;
  // The failed response; its tool calls never run.
  const agent_runtime::AssistantMessage* message = nullptr;
  // Request view of the failed call, as it was sent.
  const agent_runtime::Context* request = nullptr;
  // kResponseRejected: the stable reason the hook failed the response with.
  // kHookError: the error text.
  std::string reason;
  // False when a `recover` would be refused: the Turn used up its turn-failure recoveries.
  bool recoverable = true;
  // The failure was decided by the stream layer (a reply the loop guard stopped, Pi's
  // `LLMStreamFailure` diagnostic), not reported by the provider. Such a message carries no
  // status, which must not be read as a transport failure.
  bool stream_layer_failure = false;
};

enum class TurnFailureKind { kContinue, kRecover, kRestore };

// Result of `turn_failure` (Pi's PiTurnFailureHookDecision). `recover` drops the failed response
// and repeats the call; with `replay` the failed request is sent again as it was, and no
// before-call hook runs for it. `restore` ends the Turn with the failure the latest `recover`
// replaced, instead of this one.
struct TurnFailureDecision {
  TurnFailureKind kind = TurnFailureKind::kContinue;
  std::string reason;
  bool replay = false;

  static TurnFailureDecision Continue() { return {}; }
  static TurnFailureDecision Recover(std::string reason, bool replay);
  static TurnFailureDecision Restore();
};

// Result of `before_tool_call`.
struct ToolDecision {
  bool block = false;
  std::string reason;
  // An after-tool-call adapter may replace the tool result text.
  std::optional<std::string> replacement_text;
  // Set only by the permission adapter; generic extensions do not claim this provenance.
  bool permission_blocked = false;

  static ToolDecision Allow() { return {}; }
  static ToolDecision Block(std::string reason) {
    ToolDecision decision;
    decision.block = true;
    decision.reason = std::move(reason);
    return decision;
  }
  static ToolDecision PermissionBlock(std::string reason) {
    ToolDecision decision = Block(std::move(reason));
    decision.permission_blocked = true;
    return decision;
  }
};

// Reminder emission: one aggregated `<system-reminder>` block per provider.
struct Reminder {
  std::string provider_name;
  std::string content;
};

class ExtensionApi {
 public:
  using BeforeToolCall = std::function<ToolDecision(ToolCallCtx&)>;
  using AfterToolCall = std::function<std::optional<std::string>(const ToolCallCtx&,
                                                                 const std::string& text,
                                                                 bool is_error)>;
  using StepEnd = std::function<std::vector<std::string>(const StepEndEvent&)>;
  using TurnEnd = std::function<void(const TurnCtx&)>;
  using TurnStart = std::function<void(const TurnCtx&)>;
  using AfterLlmCall = std::function<LlmDecision(const AfterLlmCallEvent&)>;
  using TurnFailure = std::function<TurnFailureDecision(const TurnFailureEvent&)>;
  using BeforeLlmCall = std::function<BeforeLlmCallDecision(const BeforeLlmCallInput&)>;
  // Runs after a compaction replaced the history of the call. Its kReplaceMessages
  // decision becomes a request-only override; the transcript is not changed.
  using AfterCompaction = std::function<BeforeLlmCallDecision(const BeforeLlmCallInput&)>;
  using LlmCallPreparedHandler = std::function<void(const LlmCallPrepared&)>;
  using ReminderProvider = std::function<std::optional<std::string>(const TurnCtx&)>;
  // Per-turn tool projection: return nullptr when the tool does not exist for
  // this turn (for example ExitPlanMode outside Plan Mode).
  using ToolFactory = std::function<std::unique_ptr<agent_core::Tool>(const TurnCtx&)>;
  using SystemPromptContributor = std::function<std::optional<std::string>(const TurnCtx&)>;
  using UserPromptContributor = std::function<std::optional<std::string>(const TurnCtx&)>;

  void BeforeToolCallHandler(BeforeToolCall handler);
  void AfterToolCallHandler(AfterToolCall handler);
  void StepEndHandler(StepEnd handler);
  void TurnEndHandler(TurnEnd handler);
  void TurnStartHandler(TurnStart handler);
  void AfterLlmCallHandler(AfterLlmCall handler);
  void TurnFailureHandler(TurnFailure handler);
  void BeforeLlmCallHandler(BeforeLlmCall handler);
  void AfterCompactionHandler(AfterCompaction handler);
  void OnLlmCallPrepared(LlmCallPreparedHandler handler);
  void RegisterReminderProvider(std::string name, ReminderProvider provider);
  void RegisterTool(ToolFactory factory);
  void ContributeSystemPrompt(SystemPromptContributor contributor);
  void ContributeUserPromptPrefix(UserPromptContributor contributor);

  // Profile params handed to `init` (ExtensionAPI.params).
  std::map<std::string, nlohmann::json>& params() { return params_; }
  const std::map<std::string, nlohmann::json>& params() const { return params_; }

  // --- runner-facing access (used by ExtensionSet) --------------------------
  const std::vector<BeforeToolCall>& before_tool_call() const { return before_tool_call_; }
  const std::vector<AfterToolCall>& after_tool_call() const { return after_tool_call_; }
  const std::vector<StepEnd>& step_end() const { return step_end_; }
  const std::vector<TurnEnd>& turn_end() const { return turn_end_; }
  const std::vector<TurnStart>& turn_start() const { return turn_start_; }
  const std::vector<AfterLlmCall>& after_llm_call() const { return after_llm_call_; }
  const std::vector<TurnFailure>& turn_failure() const { return turn_failure_; }
  const std::vector<BeforeLlmCall>& before_llm_call() const { return before_llm_call_; }
  const std::vector<AfterCompaction>& after_compaction() const { return after_compaction_; }
  const std::vector<LlmCallPreparedHandler>& llm_call_prepared() const {
    return llm_call_prepared_;
  }
  const std::vector<std::pair<std::string, ReminderProvider>>& reminder_providers() const {
    return reminder_providers_;
  }
  const std::vector<ToolFactory>& tool_factories() const { return tool_factories_; }
  const std::vector<SystemPromptContributor>& system_prompt_contributors() const {
    return system_prompt_contributors_;
  }
  const std::vector<UserPromptContributor>& user_prompt_contributors() const {
    return user_prompt_contributors_;
  }

 private:
  std::map<std::string, nlohmann::json> params_;
  std::vector<BeforeToolCall> before_tool_call_;
  std::vector<AfterToolCall> after_tool_call_;
  std::vector<StepEnd> step_end_;
  std::vector<TurnEnd> turn_end_;
  std::vector<TurnStart> turn_start_;
  std::vector<AfterLlmCall> after_llm_call_;
  std::vector<TurnFailure> turn_failure_;
  std::vector<BeforeLlmCall> before_llm_call_;
  std::vector<AfterCompaction> after_compaction_;
  std::vector<LlmCallPreparedHandler> llm_call_prepared_;
  std::vector<std::pair<std::string, ReminderProvider>> reminder_providers_;
  std::vector<ToolFactory> tool_factories_;
  std::vector<SystemPromptContributor> system_prompt_contributors_;
  std::vector<UserPromptContributor> user_prompt_contributors_;
};

struct AgentExtension {
  std::string id;
  std::string description;
  std::function<void(ExtensionApi&)> init;
};

// Host extensions followed by the harness defaults (packages/harness
// default-extensions.ts). A host extension whose id matches a default is
// dropped, so the default instance keeps its place and its postconditions.
std::vector<AgentExtension> WithDefaultExtensions(std::vector<AgentExtension> host,
                                                  std::vector<AgentExtension> defaults);

// A set of initialized extensions, queried per hook in registration order.
class ExtensionSet {
 public:
  ExtensionSet() = default;

  void Add(AgentExtension extension);

  const std::vector<AgentExtension>& extensions() const { return extensions_; }
  const ExtensionApi& api() const { return api_; }

  // Tools the extensions project for this Turn, in registration order.
  std::vector<std::unique_ptr<agent_core::Tool>> Tools(const TurnCtx& turn) const;

  // System prompt contributions in registration order, joined as blocks.
  std::string SystemPrompt(const TurnCtx& turn) const;
  // Reminder blocks: each provider contributes at most one.
  std::vector<Reminder> Reminders(const TurnCtx& turn) const;

  // Tool interception. `ctx.args` may be rewritten by an allow decision.
  ToolDecision BeforeToolCall(ToolCallCtx& ctx) const;
  std::optional<std::string> AfterToolCall(const ToolCallCtx& ctx, const std::string& text,
                                           bool is_error) const;
  // Steering texts collected from every step-end handler.
  std::vector<std::string> StepEnd(const StepEndEvent& event) const;
  // The first non-continue decision wins; later handlers do not run.
  LlmDecision AfterLlmCall(const AfterLlmCallEvent& event) const;
  // Asked when a provider error is about to end the Turn; the first non-continue decision wins.
  TurnFailureDecision TurnFailure(const TurnFailureEvent& event) const;
  // Hooks run in registration order; the first non-continue decision wins. A
  // compaction decision is then passed through the after-compaction handlers,
  // whose replacement becomes `request_messages`.
  BeforeLlmCallDecision BeforeLlmCall(const BeforeLlmCallInput& input) const;
  void OnLlmCallPrepared(const LlmCallPrepared& input) const;
  void TurnStart(const TurnCtx& turn) const;
  void TurnEnd(const TurnCtx& turn) const;

 private:
  std::vector<AgentExtension> extensions_;
  ExtensionApi api_;
};

}  // namespace mcode::agent_extension
