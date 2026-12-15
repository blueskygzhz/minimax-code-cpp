#pragma once

// `wrapUpExtension`: the optional end-of-turn decision card surfaced as the
// `wrap_up` tool. Mirrors packages/agent-extension/src/wrap-up.ts.
//
// Calling the tool always ends the Turn. The card only decides what the user
// sees, so a host without a card surface still gets the same Turn semantics:
// the tool validates and normalizes its arguments, refuses when the reply has no
// answer text yet, and stops the Turn.

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent-extension/api.h"

namespace mcode::agent_extension {

inline constexpr std::size_t kNextStepRecapMax = 96;
inline constexpr std::size_t kNextStepAskMax = 200;
inline constexpr std::size_t kNextStepAskTarget = 50;
inline constexpr std::size_t kNextStepMaxActions = 4;

extern const char* const kWrapUpGuidance;

// Declared reasons a question is needed; empty closes the turn without a card.
inline constexpr const char* kWrapUpDecisions[] = {"user_requested", "unresolved_choice",
                                                   "permission_boundary",
                                                   "contextual_follow_up"};

struct WrapUpAction {
  enum class Kind { kReply, kAppAction };
  Kind kind = Kind::kReply;
  std::string label;
  std::string action;  // app_action only
  bool recommended = false;
};

struct WrapUpInput {
  std::string recap;
  std::string decision;
  std::string ask;
  std::vector<WrapUpAction> actions;
  std::string selection_mode;  // "single" | "multiple"
  std::optional<bool> allow_other;
  bool blocked = false;
};

// `prepareWrapUpArguments`: trims, caps and normalizes the raw tool arguments.
WrapUpInput PrepareWrapUpArguments(const nlohmann::json& raw);

// The recap the card shows: blank when empty or longer than the card allows.
std::optional<std::string> ShownRecap(const std::string& recap);

struct WrapUpExtensionOptions {
  // Whether the host offers the card at all.
  std::function<bool()> enabled;
  // Whether this Turn may show a card (session eligibility, not Plan Mode).
  std::function<bool(const TurnCtx&)> eligible;
  // Pending steering or a queued user message supersedes the card.
  std::function<bool(const std::string& session_id)> has_pending_user_input;
  // Receives the normalized card when one is shown.
  std::function<void(const TurnCtx&, const WrapUpInput&)> on_card;
  // Receives the reason a call showed no card.
  std::function<void(const TurnCtx&, const std::string& reason)> on_suppressed;
  std::string id = "wrap-up";
  std::string description = "Optional end-of-turn decision card.";
};

AgentExtension WrapUpExtension(WrapUpExtensionOptions options);

}  // namespace mcode::agent_extension
