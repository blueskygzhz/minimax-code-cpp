#include "agent-extension/plan_mode.h"

#include <map>
#include <memory>

#include "agent-core/tools.h"

namespace mcode::agent_extension {

namespace {

const char* const kEnterDescription =
    "Ask the local user to confirm entering Plan Mode; the turn ends while they decide, and "
    "planning starts only after they confirm. Call this as the first tool action for a requested "
    "planning deliverable — software or technical implementation planning, or any plan the user "
    "wants to approve before implementation or delivery — before reading or unpacking "
    "attachments, clarification, research, or drafting. If you only realize mid-task that this "
    "applies, call it then: late entry is better than none.";

const char* const kExitDescription =
    "Freeze the canonical Plan file and ask the local user to review it; the turn ends while they "
    "decide. This is the only way the user can review and approve the Plan: call it as soon as "
    "the Plan is ready instead of ending the turn with a plain-text request for review or "
    "confirmation. Only valid while Plan Mode is active, after the canonical Plan file has been "
    "written to disk — write or update it first.";

// A lifecycle tool: no arguments, ends the Turn, and never returns to the model.
class LifecycleTool : public agent_core::Tool {
 public:
  using Action = std::function<std::string()>;

  LifecycleTool(std::string name, std::string description, Action action)
      : description_(std::move(description)), action_(std::move(action)) {
    definition_.name = std::move(name);
    definition_.description = description_;
    definition_.schema = nlohmann::json{{"type", "object"}, {"additionalProperties", false}};
    definition_.execution_mode = agent_core::ToolExecutionMode::kSequential;
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const nlohmann::json&) override {
    agent_core::ToolResult result;
    result.tool_name = definition_.name;
    try {
      action_();
    } catch (const std::exception& error) {
      result.is_error = true;
      result.text = std::string("Failed: ") + error.what();
      return result;
    }
    result.text = definition_.name +
                  " is awaiting the local user's decision. This turn ends now; do not take "
                  "further actions or produce further output.";
    result.terminate = true;
    return result;
  }

 private:
  std::string description_;
  Action action_;
  agent_core::ToolDefinition definition_;
};

struct ReviewState {
  bool plan_updated = false;
  bool closed_in_text = false;
};

std::string RunKey(const TurnCtx& turn) { return turn.session_id + "\x1f" + turn.turn_id; }

bool IsPlanDocumentTool(const std::string& name) { return name == "write" || name == "edit"; }

bool HasToolCall(const agent_runtime::AssistantMessage& message) {
  for (const agent_runtime::ContentBlock& block : message.content) {
    if (std::holds_alternative<agent_runtime::ToolCallBlock>(block)) return true;
  }
  return false;
}

}  // namespace

AgentExtension PlanModeExtension(PlanModeExtensionOptions options) {
  auto enter = std::move(options.enter);
  auto exit = std::move(options.exit);
  auto agent_entry_enabled = std::move(options.agent_entry_enabled);
  auto plan_path = std::move(options.plan_path);
  auto on_review_fallback = std::move(options.on_review_fallback);
  auto states = std::make_shared<std::map<std::string, ReviewState>>();

  return AgentExtension{
      options.id,
      options.description,
      [enter, exit, agent_entry_enabled, plan_path, on_review_fallback,
       states](ExtensionApi& api) {
        // Entry guidance is Default-turn material; Plan turns get the reminder.
        // Reference: `ctx.plan ? null : agentEntryEnabled() ? guidance : null`.
        api.ContributeSystemPrompt([agent_entry_enabled](const TurnCtx& turn)
                                       -> std::optional<std::string> {
          if (turn.plan) return std::nullopt;
          if (!agent_entry_enabled || !agent_entry_enabled()) return std::nullopt;
          return std::string(kPlanModeGuidance);
        });

        auto call_input = [](const TurnCtx& turn, const char* tool_call_id) {
          PlanModeActionInput input;
          input.session_id = turn.session_id;
          input.turn_id = turn.turn_id;
          if (tool_call_id != nullptr) input.tool_call_id = tool_call_id;
          return input;
        };

        api.RegisterTool([enter, agent_entry_enabled](const TurnCtx& turn)
                             -> std::unique_ptr<agent_core::Tool> {
          const bool enabled = agent_entry_enabled ? agent_entry_enabled() : false;
          if (turn.plan || !enabled || !enter) return nullptr;
          return std::make_unique<LifecycleTool>("EnterPlanMode", kEnterDescription, [enter]() {
            return enter(PlanModeActionInput{});
          });
        });

        api.RegisterTool([exit](const TurnCtx& turn) -> std::unique_ptr<agent_core::Tool> {
          if (!turn.plan || !exit) return nullptr;
          return std::make_unique<LifecycleTool>("ExitPlanMode", kExitDescription, [exit]() {
            return exit(PlanModeActionInput{}).request_id;
          });
        });

        api.RegisterReminderProvider("plan-mode", [plan_path](const TurnCtx& turn)
                                                          -> std::optional<std::string> {
          if (!turn.plan || !plan_path) return std::nullopt;
          return RenderPlanModeReminder(plan_path(turn));
        });

        // Review fallback: a Plan turn that edited the Plan but closed in text.
        api.AfterToolCallHandler([states, plan_path](const ToolCallCtx& ctx,
                                                     const std::string&,
                                                     bool is_error)
                                     -> std::optional<std::string> {
          if (ctx.turn.plan && !is_error && IsPlanDocumentTool(ctx.tool_name)) {
            (*states)[RunKey(ctx.turn)].plan_updated = true;
          }
          return std::nullopt;
        });

        api.AfterLlmCallHandler([states](const AfterLlmCallEvent& event) -> LlmDecision {
          if (!event.turn.plan || event.message == nullptr) return LlmDecision::Continue();
          ReviewState& state = (*states)[RunKey(event.turn)];
          state.closed_in_text =
              event.message->stop_reason == agent_runtime::StopReason::kStop &&
              !HasToolCall(*event.message);
          return LlmDecision::Continue();
        });

        api.TurnEndHandler([states, plan_path, on_review_fallback,
                            call_input](const TurnCtx& turn) {
          const std::string key = RunKey(turn);
          auto it = states->find(key);
          if (it == states->end()) return;
          const ReviewState state = it->second;
          states->erase(it);
          if (!turn.plan || !state.plan_updated || !state.closed_in_text) return;
          if (!on_review_fallback || !plan_path) return;
          try {
            on_review_fallback(turn, plan_path(turn));
          } catch (...) {
            // A fallback failure must not change the Turn's outcome.
          }
        });
      }};
}

}  // namespace mcode::agent_extension
