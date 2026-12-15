#include "agent-extension/wrap_up.h"

#include <algorithm>
#include <memory>

#include "agent-core/tools.h"

namespace mcode::agent_extension {

namespace {

std::size_t CodePointLength(const std::string& text) {
  std::size_t count = 0;
  for (unsigned char c : text) {
    if ((c & 0xC0) != 0x80) ++count;
  }
  return count;
}

bool IsKnownDecision(const std::string& value) {
  for (const char* decision : kWrapUpDecisions) {
    if (!value.empty() && value == decision) return true;
  }
  return false;
}

std::optional<WrapUpAction> ReadAction(const nlohmann::json& value) {
  if (!value.is_object()) return std::nullopt;
  const std::string kind = value.value("kind", std::string());
  if (kind == "reply") {
    WrapUpAction action;
    action.kind = WrapUpAction::Kind::kReply;
    action.label = value.value("label", std::string());
    action.recommended = value.value("recommended", false);
    return action;
  }
  if (kind == "app_action") {
    WrapUpAction action;
    action.kind = WrapUpAction::Kind::kAppAction;
    action.action = value.value("action", std::string());
    action.label = value.value("label", std::string());
    return action;
  }
  return std::nullopt;
}

class WrapUpTool : public agent_core::Tool {
 public:
  WrapUpTool(std::function<void(const WrapUpInput&, const TurnCtx&)> on_call)
      : on_call_(std::move(on_call)) {
    definition_.name = "wrap_up";
    definition_.description =
        "Ends the turn as soon as it is called; nothing comes back to you. Use only the enabled "
        "end-of-turn options in its schema. Usually not called. Call alone, last, in the reply "
        "that holds your answer.";
    definition_.schema = nlohmann::json{
        {"type", "object"},
        {"properties",
         {{"recap", {{"type", "string"}}},
          {"decision",
           {{"type", "string"},
            {"enum", nlohmann::json::array({"none", "user_requested", "unresolved_choice",
                                            "permission_boundary", "contextual_follow_up"})}}},
          {"ask", {{"type", "string"}}},
          {"actions", {{"type", "array"}, {"maxItems", kNextStepMaxActions}}},
          {"selectionMode", {{"type", "string"}, {"enum", {"single", "multiple"}}}},
          {"allowOther", {{"type", "boolean"}}},
          {"blocked", {{"type", "boolean"}}}}},
        {"additionalProperties", false}};
    definition_.execution_mode = agent_core::ToolExecutionMode::kSequential;
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const nlohmann::json& arguments) override {
    agent_core::ToolResult result;
    result.tool_name = "wrap_up";
    result.terminate = true;
    const WrapUpInput input = PrepareWrapUpArguments(arguments);
    if (on_call_) on_call_(input, turn_);
    result.text = input.ask.empty()
                      ? "Turn closed without a next-step card (no_question)."
                      : "Turn closed with a next-step card.";
    return result;
  }

  void set_turn(TurnCtx turn) { turn_ = std::move(turn); }

 private:
  std::function<void(const WrapUpInput&, const TurnCtx&)> on_call_;
  agent_core::ToolDefinition definition_;
  TurnCtx turn_;
};

bool HasAnswerText(const agent_runtime::AssistantMessage& message) {
  for (const agent_runtime::ContentBlock& block : message.content) {
    const auto* text = std::get_if<agent_runtime::TextBlock>(&block);
    if (text != nullptr && text->text.find_first_not_of(" \t\r\n") != std::string::npos) {
      return true;
    }
  }
  return false;
}

}  // namespace

WrapUpInput PrepareWrapUpArguments(const nlohmann::json& raw) {
  WrapUpInput input;
  if (!raw.is_object()) return input;
  if (raw.contains("recap") && raw["recap"].is_string()) {
    input.recap = raw["recap"].get<std::string>();
  }
  if (raw.contains("decision") && raw["decision"].is_string()) {
    const std::string decision = raw["decision"].get<std::string>();
    if (IsKnownDecision(decision)) input.decision = decision;
  }
  if (raw.contains("ask") && raw["ask"].is_string()) {
    const std::string ask = raw["ask"].get<std::string>();
    if (!ask.empty() && CodePointLength(ask) <= kNextStepAskMax) input.ask = ask;
  }
  if (raw.contains("actions") && raw["actions"].is_array()) {
    for (const nlohmann::json& value : raw["actions"]) {
      if (std::optional<WrapUpAction> action = ReadAction(value)) {
        input.actions.push_back(std::move(*action));
      }
      if (input.actions.size() >= kNextStepMaxActions) break;
    }
  }
  if (raw.contains("selectionMode") && raw["selectionMode"].is_string()) {
    const std::string mode = raw["selectionMode"].get<std::string>();
    if (mode == "single" || mode == "multiple") input.selection_mode = mode;
  }
  if (raw.contains("allowOther") && raw["allowOther"].is_boolean()) {
    input.allow_other = raw["allowOther"].get<bool>();
  }
  // A card with an App action is a single choice of two buttons with no free answer.
  const bool has_app_action =
      std::any_of(input.actions.begin(), input.actions.end(), [](const WrapUpAction& action) {
        return action.kind == WrapUpAction::Kind::kAppAction;
      });
  if (has_app_action) {
    if (input.actions.size() > 2) input.actions.resize(2);
    input.selection_mode.clear();
    input.allow_other.reset();
  }
  // One recommendation in a single choice: the first one the model marked.
  if (input.selection_mode != "multiple") {
    bool seen = false;
    for (WrapUpAction& action : input.actions) {
      if (!action.recommended) continue;
      if (seen) action.recommended = false;
      seen = true;
    }
  }
  if (raw.contains("blocked") && raw["blocked"].is_boolean()) {
    input.blocked = raw["blocked"].get<bool>();
  }
  return input;
}

std::optional<std::string> ShownRecap(const std::string& recap) {
  if (recap.find_first_not_of(" \t\r\n") == std::string::npos) return std::nullopt;
  if (CodePointLength(recap) > kNextStepRecapMax) return std::nullopt;
  return recap;
}

AgentExtension WrapUpExtension(WrapUpExtensionOptions options) {
  auto enabled = std::move(options.enabled);
  auto eligible = std::move(options.eligible);
  auto pending = std::move(options.has_pending_user_input);
  auto on_card = std::move(options.on_card);
  auto on_suppressed = std::move(options.on_suppressed);

  return AgentExtension{
      options.id,
      options.description,
      [enabled, eligible, pending, on_card, on_suppressed](ExtensionApi& api) {
        auto active = [enabled, eligible](const TurnCtx& turn) {
          if (turn.plan) return false;
          if (enabled && !enabled()) return false;
          if (eligible && !eligible(turn)) return false;
          return true;
        };

        api.ContributeSystemPrompt([active](const TurnCtx& turn) -> std::optional<std::string> {
          if (!active(turn)) return std::nullopt;
          return std::string(kWrapUpGuidance);
        });

        // Registration needs the same session eligibility as the prompt (reference:
        // `!ctx.nextStepSessionEligible || ctx.plan` returns no tool).
        api.RegisterTool([active, pending, on_card, on_suppressed](const TurnCtx& turn)
                             -> std::unique_ptr<agent_core::Tool> {
          if (!active(turn)) return nullptr;
          auto tool = std::make_unique<WrapUpTool>(
              [active, pending, on_card, on_suppressed](const WrapUpInput& input,
                                                        const TurnCtx& ctx) {
                if (!active(ctx)) {
                  if (on_suppressed) on_suppressed(ctx, "disabled");
                  return;
                }
                if (pending && pending(ctx.session_id)) {
                  if (on_suppressed) on_suppressed(ctx, "superseded");
                  return;
                }
                // Without a declared decision there is nothing to ask.
                if (input.decision.empty() || input.ask.empty()) {
                  if (on_suppressed) on_suppressed(ctx, "no_question");
                  return;
                }
                if (on_card) on_card(ctx, input);
              });
          tool->set_turn(turn);
          return tool;
        });

        // The card closes an answer the user can already read; it never stands
        // in for one.
        api.BeforeToolCallHandler([active](ToolCallCtx& ctx) -> ToolDecision {
          if (ctx.tool_name != "wrap_up" || ctx.assistant_message == nullptr) {
            return ToolDecision::Allow();
          }
          if (!active(ctx.turn)) return ToolDecision::Allow();
          if (HasAnswerText(*ctx.assistant_message)) return ToolDecision::Allow();
          return ToolDecision::Block(
              "Thinking, tool calls and text written before your tools ran are not your answer, "
              "so this reply has none yet. Write your complete answer as normal text in this "
              "reply, then call wrap_up alone. This refusal is routine: do not mention it to the "
              "user.");
        });
      }};
}

}  // namespace mcode::agent_extension
