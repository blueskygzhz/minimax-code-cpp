#include "agent-extension/runaway_guard.h"

#include <memory>

#include "agent-modules/runaway-guard/contracts.h"

namespace mcode::agent_extension {
namespace rg = mcode::agent_modules::runaway_guard;

AgentExtension RunawayGuardExtension(RunawayGuardExtensionOptions options) {
  auto guard = std::make_shared<rg::Guard>(options.guard);
  const int threshold = options.remind_after_occurrences;
  auto is_enabled = std::move(options.is_enabled);
  auto should_remind = std::move(options.should_remind);
  auto on_reminder = std::move(options.on_reminder);
  auto on_turn_summary = std::move(options.on_turn_summary);
  std::string description = options.description;
  if (threshold <= 0) {
    description =
        "Observe bounded deterministic convergence signals without steering or stopping the Agent.";
  }

  return AgentExtension{
      threshold <= 0 ? "runaway-guard-shadow" : options.id,
      description,
      [guard, threshold, is_enabled, should_remind, on_reminder,
       on_turn_summary](ExtensionApi& api) {
        api.StepEndHandler([guard, threshold, is_enabled, should_remind,
                            on_reminder](const StepEndEvent& event) {
          std::vector<std::string> steering;
          // Detection, host facts, steering and observers all fail open.
          try {
            if (is_enabled && !is_enabled(event.turn)) {
              guard->Clear(event.turn.turn_id);
              return steering;
            }
            bool remind = threshold > 0;
            if (remind && should_remind) {
              try {
                remind = should_remind(event.turn);
              } catch (...) {
                remind = false;
              }
            }
            std::vector<rg::StepObservation> observations;
            observations.reserve(event.tool_results.size());
            for (std::size_t i = 0; i < event.tool_results.size(); ++i) {
              const agent_runtime::ToolResultMessage& result = event.tool_results[i];
              const std::string arguments =
                  i < event.tool_arguments.size() ? event.tool_arguments[i].dump() : "{}";
              observations.push_back(rg::StepObservation{result.tool_call_id, result.tool_name,
                                                         arguments, result.text, result.is_error});
            }
            std::optional<rg::Reminder> reminder =
                guard->Observe(event.turn.turn_id, observations, remind);
            if (!reminder) return steering;
            steering.push_back(reminder->content);
            if (on_reminder) {
              try {
                on_reminder(*reminder);
              } catch (...) {
              }
            }
          } catch (...) {
            steering.clear();
          }
          return steering;
        });

        api.TurnEndHandler([guard, on_turn_summary](const TurnCtx& turn) {
          try {
            guard->Clear(turn.turn_id);
            if (on_turn_summary) on_turn_summary(turn.session_id, turn.turn_id);
          } catch (...) {
          }
        });
      }};
}

}  // namespace mcode::agent_extension
