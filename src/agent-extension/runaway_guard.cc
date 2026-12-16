#include "agent-extension/runaway_guard.h"

#include <algorithm>
#include <cctype>
#include <memory>

#include "agent-modules/runaway-guard/contracts.h"

namespace mcode::agent_extension {
namespace rg = mcode::agent_modules::runaway_guard;
namespace {

bool IsExpectedShellSearchNoMatch(const std::string& tool_name,
                                  const nlohmann::json& arguments,
                                  const std::string& result_text, const std::string& error_code,
                                  bool is_error) {
  if (!is_error || error_code != "EXIT_1" || tool_name != "bash" || !arguments.is_object() ||
      !arguments.contains("command") || !arguments["command"].is_string()) {
    return false;
  }
  const std::string& raw_command = arguments["command"].get_ref<const std::string&>();
  if (raw_command.size() > 16 * 1024 || result_text.size() > 4096) return false;
  std::string command = raw_command;
  const std::size_t begin = command.find_first_not_of(" \t");
  if (begin == std::string::npos) return false;
  command.erase(0, begin);
  if (command.find_first_of(";&|`$<>\\\r\n") != std::string::npos) return false;

  const std::size_t first_end = command.find_first_of(" \t");
  const std::string first = command.substr(0, first_end);
  if (first != "rg" && first != "grep" && first != "git") return false;
  if (first == "git") {
    if (first_end == std::string::npos) return false;
    const std::size_t second_begin = command.find_first_not_of(" \t", first_end);
    if (second_begin == std::string::npos || command.compare(second_begin, 4, "grep") != 0 ||
        (second_begin + 4 < command.size() && command[second_begin + 4] != ' ' &&
         command[second_begin + 4] != '\t')) {
      return false;
    }
  }

  auto normalize = [](const std::string& value) {
    std::string result;
    std::size_t first_char = value.find_first_not_of(" \t\r\n\f\v");
    if (first_char == std::string::npos) return result;
    std::size_t last_char = value.find_last_not_of(" \t\r\n\f\v");
    result.reserve(last_char - first_char + 1);
    for (std::size_t i = first_char; i <= last_char; ++i) {
      result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(value[i]))));
    }
    return result;
  };
  return normalize(result_text) == "command exited with code 1";
}

}  // namespace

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
              guard->Clear(event.turn.session_id, event.turn.turn_id);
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
              const nlohmann::json arguments =
                  i < event.tool_arguments.size() ? event.tool_arguments[i]
                                                  : nlohmann::json::object();
              const bool permission_blocked =
                  std::find(event.permission_blocked_tool_call_ids.begin(),
                            event.permission_blocked_tool_call_ids.end(), result.tool_call_id) !=
                  event.permission_blocked_tool_call_ids.end();
              rg::StepObservation observation{result.tool_call_id, result.tool_name, arguments,
                                              result.text, result.is_error};
              observation.permission_blocked = permission_blocked;
              if (i < event.tool_error_codes.size()) {
                observation.error_code = event.tool_error_codes[i];
              }
              observation.expected_error = IsExpectedShellSearchNoMatch(
                  result.tool_name, arguments, result.text, observation.error_code, result.is_error);
              observations.push_back(std::move(observation));
            }
            std::optional<rg::Reminder> reminder =
                guard->Observe(event.turn.session_id, event.turn.turn_id, observations, remind);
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
            guard->Clear(turn.session_id, turn.turn_id);
            if (on_turn_summary) on_turn_summary(turn.session_id, turn.turn_id);
          } catch (...) {
          }
        });
      }};
}

}  // namespace mcode::agent_extension
