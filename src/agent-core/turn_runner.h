#pragma once

// One agent turn: stream an assistant response, run the tool calls it asks
// for, append the results and repeat until the model stops calling tools.
// Owns retry, the reply loop guard, the step limit, cancellation, the run
// timeout, the permission gate and the tool hooks. Mirrors the turn runner of
// packages/agent-core/src/pi-turn-runner (pi-turn-runner.ts, llm-retry.ts,
// llm-reply-loop-guard.ts) for the subset a headless Run uses.

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <random>
#include <set>
#include <string>

#include "agent-extension/api.h"
#include "agent-modules/plugin-hooks/coordinator.h"
#include "agent-core/retry.h"
#include "agent-core/tools.h"
#include "agent-runtime/provider.h"
#include "agent-runtime/types.h"
#include "shared/error.h"

namespace mcode::agent_core {

struct TurnEvents {
  std::function<void(const std::string&)> on_text_delta;
  std::function<void(const std::string&)> on_thinking_delta;
  std::function<void(const agent_runtime::ToolCallBlock&)> on_tool_start;
  std::function<void(const agent_runtime::ToolResultMessage&)> on_tool_end;
  std::function<void(const agent_runtime::AssistantMessage&)> on_turn_end;
  std::function<void(int attempt, std::int64_t delay_ms, const std::string& reason)> on_retry;
  std::function<void(const std::string& message)> on_warning;
};

// Output budget of one model call: `max_tokens` replaces the configured value;
// `disable_reasoning` clears the reasoning effort of that call.
struct CallOutputBudget {
  std::int64_t max_tokens = 0;
  bool disable_reasoning = false;
};

struct TurnOptions {
  int max_steps = 50;
  RetryPolicy retry;
  const std::atomic<bool>* cancel = nullptr;  // user cancellation (SIGINT/SIGTERM)
  std::optional<std::int64_t> deadline_ms;   // absolute epoch ms of the run timeout
  ToolAuthorizer authorize;                  // permission gate; empty allows everything
  // PTC: run_code children hidden from the model. A direct call of one still runs as the native
  // tool, with its arguments restored to the schema; the last such call of a reply gets the
  // direct-call reminder (RenderDirectCallReminder).
  std::set<std::string> ptc_hidden_tools;
  // Tool Search: a deferred tool is hidden from the model's list, and a direct call of one is
  // refused. `resolve_gateway` maps an `mcp_invoke` call to its deferred target (name and
  // arguments); the target then goes through authorization and the hooks as a direct call would.
  // Returning nullopt leaves the call to the gateway tool, which reports why it did not resolve.
  std::set<std::string> deferred_tools;
  std::function<std::optional<agent_runtime::ToolCallBlock>(const agent_runtime::ToolCallBlock&)>
      resolve_gateway;
  const agent_modules::plugin_hooks::Coordinator* hooks = nullptr;
  // Extension hooks (packages/agent-extension): tool interception, step/turn
  // boundaries, before/after LLM call and the prepared-call report.
  const agent_extension::ExtensionSet* extensions = nullptr;
  std::string turn_id;
  std::string session_id;
  std::filesystem::path cwd;
  std::uint32_t random_seed = 0;             // 0 seeds from std::random_device
  // Steering: called before each model call; every returned text is appended
  // to the conversation as a user message for the current Turn.
  std::function<std::vector<std::string>()> take_steering;
  // Per-request output budget (dynamic-max-tokens.ts). Called once per logical
  // model call with the request it will send, and kept for its retries; the
  // configured model is never rewritten, so the compaction trigger keeps seeing
  // the configured value.
  std::function<CallOutputBudget(const agent_runtime::Context&)> resolve_output_budget;
};

enum class TurnStatus { kSucceeded, kFailed, kTimeout, kCancelled, kLimitExceeded };

struct TurnResult {
  TurnStatus status = TurnStatus::kSucceeded;
  agent_runtime::StopReason stop_reason = agent_runtime::StopReason::kStop;
  shared::Error error;
  int steps = 0;
  int retries = 0;
  agent_runtime::Usage usage;
  std::string final_text;  // text of the last assistant message
};

// `context.messages` is extended in place with every assistant and tool-result
// message produced by the run.
TurnResult RunTurn(agent_runtime::Provider& provider, const agent_runtime::ModelConfig& model,
                   agent_runtime::Context& context, const ToolRegistry& tools,
                   const TurnEvents& events, const TurnOptions& options);

}  // namespace mcode::agent_core
