#include "agent-core/turn_runner.h"

#include <algorithm>
#include <deque>
#include <set>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <thread>

#include "agent-core/loop_guard.h"
#include "shared/uuid.h"

namespace mcode::agent_core {
namespace fs = std::filesystem;
namespace ar = mcode::agent_runtime;
namespace plugin_hooks = mcode::agent_modules::plugin_hooks;

namespace {

// Hook answers can add context or surface a warning; neither may block the turn.
void ApplyHookSideEffects(const plugin_hooks::Outcome& outcome, const TurnEvents& events,
                          ar::Context* context) {
  if (!outcome.additional_context.empty()) {
    context->messages.push_back(ar::UserMessage{outcome.additional_context, ar::NowMillis()});
  }
  if (!outcome.system_message.empty() && events.on_warning) {
    events.on_warning(outcome.system_message);
  }
}


// Bounds the turn-failure hook that keeps asking to recover (MAX_TURN_FAILURE_RECOVERIES).
constexpr int kMaxTurnFailureRecoveries = 4;

// The failure a `recover` replaced: a `restore` ends the Turn with it instead of the failure the
// repeated call came back with (Pi's `replacedFailure`).
struct ReplacedFailure {
  std::string code;
  std::string message;
  bool retryable = false;
};

std::int64_t NowEpochMs() { return ar::NowMillis(); }

bool Cancelled(const TurnOptions& options) {
  return options.cancel != nullptr && options.cancel->load();
}

bool TimedOut(const TurnOptions& options) {
  return options.deadline_ms.has_value() && NowEpochMs() >= *options.deadline_ms;
}

// Sleeps in small slices so cancellation and the run deadline are honoured.
// Returns false when the wait was cut short.
bool InterruptibleSleep(std::int64_t delay_ms, const TurnOptions& options) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms);
  while (std::chrono::steady_clock::now() < end) {
    if (Cancelled(options) || TimedOut(options)) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return true;
}

void AddUsage(ar::Usage& total, const ar::Usage& step) {
  total.input += step.input;
  total.output += step.output;
  total.cache_read += step.cache_read;
  total.cache_write += step.cache_write;
  total.reasoning += step.reasoning;
  total.total_tokens += step.total_tokens;
}

// One physical request with its reply-loop guard. Deltas are forwarded to the
// caller as they arrive; `emitted` records whether anything reached the user,
// which decides whether a failed attempt may be retried without duplicating
// output.
struct Attempt {
  ar::AssistantMessage message;
  bool emitted = false;
  std::optional<LoopTrip> loop;
};

bool IsEmptyResponse(const ar::AssistantMessage& message) {
  if (message.stop_reason != ar::StopReason::kStop) return false;
  for (const ar::ContentBlock& block : message.content) {
    if (std::holds_alternative<ar::ToolCallBlock>(block)) return false;
    const auto* text = std::get_if<ar::TextBlock>(&block);
    if (text != nullptr &&
        std::any_of(text->text.begin(), text->text.end(), [](unsigned char ch) {
          return std::isspace(ch) == 0;
        })) {
      return false;
    }
  }
  const bool reply_counts_tokens =
      message.api == "anthropic-messages" || message.api == "openai-responses" ||
      message.api == "openai-codex-responses";
  if (reply_counts_tokens &&
      (message.usage.input > 0 || message.usage.output > 0 || message.usage.cache_read > 0 ||
       message.usage.cache_write > 0)) {
    return false;
  }
  return true;
}

Attempt StreamOnce(ar::Provider& provider, const ar::ModelConfig& model,
                   const ar::Context& context, const TurnEvents& events) {
  Attempt attempt;
  LoopGuard guard;
  std::atomic<bool> abort{false};

  auto observe = [&](const std::string& delta, bool reasoning,
                     const std::function<void(const std::string&)>& forward) {
    if (delta.empty()) return;
    attempt.emitted = true;
    if (forward) forward(delta);
    if (auto trip = guard.Feed(delta, reasoning)) {
      attempt.loop = trip;
      abort.store(true);
    }
  };

  ar::StreamCallbacks callbacks;
  callbacks.abort = &abort;
  callbacks.on_text_delta = [&](const std::string& delta) {
    observe(delta, false, events.on_text_delta);
  };
  callbacks.on_thinking_delta = [&](const std::string& delta) {
    observe(delta, true, events.on_thinking_delta);
  };

  attempt.message = provider.Stream(model, context, callbacks);
  if (attempt.loop) {
    attempt.message.stop_reason = ar::StopReason::kError;
    attempt.message.error_message = LoopMessage(*attempt.loop);
  }
  return attempt;
}

// Upstream PTC data cap: a child's structured data above 16 KiB is left out and flagged.
constexpr std::size_t kNestedDataMaxBytes = 16 * 1024;

// The task tools answer in text: `<task_output status="...">` and `<task_stop status="...">`
// open with their status, and a single-task `task_query` renders `- <id> [subagent/<status>]`.
std::string TaskStatusOf(const std::string& tool_name, const std::string& task_id,
                         const std::string& text) {
  // Returns the text between `prefix` and the first `terminator` after it, or nothing.
  const auto between = [&text](const std::string& prefix, char terminator) {
    if (text.rfind(prefix, 0) != 0) return std::string();
    const std::size_t end = text.find(terminator, prefix.size());
    if (end == std::string::npos) return std::string();
    return text.substr(prefix.size(), end - prefix.size());
  };
  if (tool_name == "task_query") return between("- " + task_id + " [subagent/", ']');
  return between("<" + tool_name + " status=\"", '"');
}

// One key per assistant reply in the process: a nested tool keys its shared program clock by it.
std::uint64_t NextReplyKey() {
  static std::atomic<std::uint64_t> next{1};
  return next.fetch_add(1);
}

// Holds the admission of one nested call open until End or the end of the scope (see NestedTool).
class NestedAdmission {
 public:
  explicit NestedAdmission(NestedTool* tool) : tool_(tool) {
    if (tool_ != nullptr) tool_->BeginNestedAdmission();
  }
  ~NestedAdmission() { End(); }
  NestedAdmission(const NestedAdmission&) = delete;
  NestedAdmission& operator=(const NestedAdmission&) = delete;
  void End() {
    if (tool_ == nullptr) return;
    tool_->EndNestedAdmission();
    tool_ = nullptr;
  }

 private:
  NestedTool* tool_;
};

// The structured `data` of a nested result for the tools of upstream's projectKnownData
// allowlist (bash, read, task_query, task_output, task_stop). Any other tool gets {}.
nlohmann::json NestedData(const std::string& tool_name, const ToolResult& output,
                          const nlohmann::json& args) {
  nlohmann::json data = nlohmann::json::object();
  const std::string task_id = args.is_object() && args.contains("task_id") &&
                                      args["task_id"].is_string()
                                  ? args["task_id"].get<std::string>()
                                  : std::string();
  if (tool_name == "bash") {
    // EXIT_<n> is set on every completed command (success and failure); BASH_TIMEOUT on a timeout.
    const std::string& code = output.error_code;
    if (code == "BASH_TIMEOUT") {
      data["timedOut"] = true;
    } else if (code.rfind("EXIT_", 0) == 0) {
      const std::string digits = code.substr(5);
      char* end = nullptr;
      const long exit_code = std::strtol(digits.c_str(), &end, 10);
      if (!digits.empty() && end == digits.c_str() + digits.size()) {
        data["exitCode"] = exit_code;
        data["timedOut"] = false;
      }
    }
    if (!data.empty() && output.output_truncated) data["truncated"] = true;
  } else if (tool_name == "read") {
    const std::string path = args.is_object() && args.contains("path") && args["path"].is_string()
                                 ? args["path"].get<std::string>()
                                 : std::string();
    if (!path.empty()) data["path"] = path;
  } else if (tool_name == "task_query" || tool_name == "task_output" ||
             tool_name == "task_stop") {
    // Without a task_id (the task_query list) there is no single task to report.
    if (task_id.empty()) return data;
    const std::string status = TaskStatusOf(tool_name, task_id, output.text);
    if (!status.empty()) data["status"] = status;
    data["taskId"] = task_id;
  }
  return data;
}

}  // namespace

TurnResult RunTurn(ar::Provider& provider, const ar::ModelConfig& model, ar::Context& context,
                   const ToolRegistry& tools, const TurnEvents& events,
                   const TurnOptions& options) {
  TurnResult result;
  context.tools = tools.Specs();

  const std::string turn_id =
      !options.turn_id.empty() ? options.turn_id
                               : (options.session_id.empty() ? "turn" : options.session_id);
  agent_extension::TurnCtx extension_turn;
  extension_turn.session_id = options.session_id;
  extension_turn.turn_id = turn_id;
  extension_turn.workspace_dir = options.cwd.string();
  std::vector<ar::ToolResultMessage> observations;
  std::vector<nlohmann::json> observation_args;
  std::vector<std::string> permission_blocked_tool_call_ids;
  std::vector<std::string> observation_error_codes;
  struct TurnEndGuard {
    const agent_extension::ExtensionSet* extensions = nullptr;
    const agent_extension::TurnCtx* turn = nullptr;
    ~TurnEndGuard() {
      if (extensions != nullptr && turn != nullptr) extensions->TurnEnd(*turn);
    }
  } turn_end_guard{options.extensions, &extension_turn};
  if (options.extensions != nullptr) options.extensions->TurnStart(extension_turn);

  std::mt19937 random = options.random_seed != 0 ? std::mt19937(options.random_seed)
                                                 : std::mt19937(std::random_device{}());
  // The turn-failure recoveries of this Turn, the failed request a resend repeats (3.4), and the
  // failure the latest recovery replaced (a `restore` reports it).
  int turn_failure_recoveries = 0;
  std::optional<ar::Context> resend;
  std::optional<ReplacedFailure> replaced_failure;

  // Offers the failure to the turn-failure hooks. `kRecover` drops the response and repeats the
  // call; `kRestore` ends the Turn with the failure the latest recovery replaced (built into
  // `result` here); `kNone` leaves the failure to end the Turn. `loop` marks a reply stopped by the
  // loop guard, whose failure is reported as such.
  enum class FailureHookOutcome { kNone, kRecover, kRestore };
  auto recover_failure = [&](const ar::AssistantMessage& message,
                             agent_extension::TurnFailureReasonKind kind, const std::string& reason,
                             const ar::Context& request,
                             bool loop) -> FailureHookOutcome {
    if (options.extensions == nullptr || Cancelled(options) ||
        turn_failure_recoveries >= kMaxTurnFailureRecoveries) {
      return FailureHookOutcome::kNone;
    }
    agent_extension::TurnFailureEvent event;
    event.turn = extension_turn;
    event.kind = kind;
    event.message = &message;
    event.request = &request;
    event.reason = reason;
    event.recoverable = turn_failure_recoveries < kMaxTurnFailureRecoveries;
    event.stream_layer_failure = loop;
    const agent_extension::TurnFailureDecision decision = options.extensions->TurnFailure(event);
    if (decision.kind == agent_extension::TurnFailureKind::kRecover) {
      turn_failure_recoveries += 1;
      if (decision.replay) resend = request;
      replaced_failure =
          ReplacedFailure{loop ? "LLM_REPLY_LOOP" : FailureCode(message),
                          message.error_message.value_or("Model request failed."),
                          IsRetryableFailure(message)};
      return FailureHookOutcome::kRecover;
    }
    if (decision.kind == agent_extension::TurnFailureKind::kRestore && replaced_failure) {
      // The Turn reports the failure the recovery replaced, not this one (2.3, 3.7).
      result.status = TurnStatus::kFailed;
      result.stop_reason = ar::StopReason::kError;
      result.error = shared::RuntimeError(replaced_failure->code, replaced_failure->message,
                                          replaced_failure->retryable);
      return FailureHookOutcome::kRestore;
    }
    return FailureHookOutcome::kNone;
  };

  for (int step = 1; step <= options.max_steps; ++step) {
    if (Cancelled(options)) {
      result.status = TurnStatus::kCancelled;
      result.stop_reason = ar::StopReason::kAborted;
      result.error = shared::RuntimeError("ABORTED", "Execution was cancelled.");
      return result;
    }
    if (TimedOut(options)) {
      result.status = TurnStatus::kTimeout;
      result.stop_reason = ar::StopReason::kAborted;
      result.error = shared::RuntimeError("TIMEOUT", "Run timed out.", true);
      return result;
    }

    // Request-only messages of this call (after-compaction hints). The
    // persisted transcript in `context` is not changed by them.
    std::optional<ar::Context> request_override;
    if (resend) {
      // A resent request is the failed one, sent as it was: no steering and no
      // before-call hook runs for it (turn-failure replay).
      request_override = std::move(resend);
      resend.reset();
    } else {
      // A steered message joins the running Turn as user input. It is delivered
      // before the next model call so the model sees it in the same Turn.
      if (options.take_steering) {
        for (const std::string& text : options.take_steering()) {
          if (text.empty()) continue;
          context.messages.push_back(ar::UserMessage{text, ar::NowMillis()});
        }
      }
      if (options.extensions != nullptr) {
        const agent_extension::BeforeLlmCallDecision decision = options.extensions->BeforeLlmCall(
            agent_extension::BeforeLlmCallInput{extension_turn, &context});
        if (decision.kind == agent_extension::BeforeLlmCallKind::kReplaceMessages) {
          context.messages = decision.messages;
          if (decision.request_messages) {
            request_override = context;
            request_override->messages = *decision.request_messages;
          }
        } else if (decision.kind == agent_extension::BeforeLlmCallKind::kFail) {
          result.status = TurnStatus::kFailed;
          result.stop_reason = ar::StopReason::kError;
          const std::string code =
              decision.reason.empty() ? "CONTEXT_WINDOW_EXCEEDED" : decision.reason;
          result.error = shared::RuntimeError(
              code, decision.message.empty() ? code : decision.message, false);
          return result;
        }
      }
    }
    if (options.extensions != nullptr) {
      agent_extension::LlmCallPrepared prepared;
      prepared.turn = extension_turn;
      prepared.system_prompt = context.system_prompt;
      prepared.tools = context.tools;
      prepared.model_id = model.id;
      prepared.provider_id = model.provider_id;
      prepared.api = ar::ApiName(model.api);
      prepared.thinking_level = model.effort;
      prepared.max_tokens = model.max_tokens;
      prepared.host_max_output_tokens = model.max_tokens;
      options.extensions->OnLlmCallPrepared(prepared);
    }

    // Retry loop for one logical model call. Retries only happen while no
    // output has reached the user, so a repeated attempt never duplicates text.
    const ar::Context& request = request_override ? *request_override : context;
    ar::ModelConfig call_model = model;
    if (options.resolve_output_budget) {
      const CallOutputBudget budget = options.resolve_output_budget(request);
      call_model.max_tokens = budget.max_tokens;
      if (budget.disable_reasoning) call_model.effort.clear();
    }
    Attempt attempt;
    int empty_retries_used = 0;
    std::optional<std::int64_t> retry_started_ms;
    for (int retry = 0;; ++retry) {
      if (Cancelled(options) || TimedOut(options)) break;
      attempt = StreamOnce(provider, call_model, request, events);
      const ar::AssistantMessage& message = attempt.message;
      if (message.stop_reason != ar::StopReason::kError || attempt.loop) {
        // Empty replies are a layer-owned recoverable failure, but only before
        // any callback has made output visible to the caller.
        if (!IsEmptyResponse(message) || attempt.emitted || Cancelled(options) || TimedOut(options) ||
            empty_retries_used >= options.retry.empty_retries) {
          break;
        }
      } else if (attempt.emitted || !IsRetryableFailure(message) || Cancelled(options) ||
                 TimedOut(options)) {
        break;
      }
      if (retry >= options.retry.max_retries) break;

      const std::int64_t failure_at_ms = NowEpochMs();
      retry_started_ms = retry_started_ms.value_or(failure_at_ms);
      const std::int64_t elapsed_ms = std::max<std::int64_t>(0, failure_at_ms - *retry_started_ms);
      std::int64_t remaining_ms = options.retry.max_elapsed_ms - elapsed_ms;
      if (options.deadline_ms) {
        remaining_ms = std::min(remaining_ms, *options.deadline_ms - failure_at_ms);
      }
      if (remaining_ms <= 0) break;

      const bool empty_response = IsEmptyResponse(message);
      const std::int64_t delay = RetryDelayMs(
          options.retry, retry, empty_response ? std::nullopt : message.retry_after_ms,
          remaining_ms, random);
      // Like the TS retry loop, do not start a retry whose wait reaches its
      // deadline. RetryDelayMs still caps every wait to the remaining budget.
      if (delay >= remaining_ms) break;
      result.retries += 1;
      if (empty_response) ++empty_retries_used;
      if (events.on_retry) {
        const std::string reason = empty_response ? "empty_response"
                                                   : message.error_message.value_or("request failed");
        events.on_retry(retry + 1, delay, reason);
      }
      if (!InterruptibleSleep(delay, options)) break;
    }

    if (Cancelled(options)) {
      result.status = TurnStatus::kCancelled;
      result.stop_reason = ar::StopReason::kAborted;
      result.error = shared::RuntimeError("ABORTED", "Execution was cancelled.");
      return result;
    }
    if (TimedOut(options)) {
      result.status = TurnStatus::kTimeout;
      result.stop_reason = ar::StopReason::kAborted;
      result.error = shared::RuntimeError("TIMEOUT", "Run timed out.", true);
      return result;
    }

    ar::AssistantMessage message = attempt.message;
    result.steps = step;
    if (options.extensions != nullptr) {
      const agent_extension::LlmDecision decision =
          options.extensions->AfterLlmCall({extension_turn, &message, step});
      if (decision.kind == agent_extension::LlmDecisionKind::kRetry) {
        // The response is dropped; the hint is appended and the request repeats.
        if (!decision.prompt.empty()) {
          context.messages.push_back(ar::UserMessage{decision.prompt, ar::NowMillis()});
        }
        continue;
      }
      if (decision.kind == agent_extension::LlmDecisionKind::kFollowUp) {
        AddUsage(result.usage, message.usage);
        context.messages.push_back(message);
        if (events.on_turn_end) events.on_turn_end(message);
        if (!decision.prompt.empty()) {
          context.messages.push_back(ar::UserMessage{decision.prompt, ar::NowMillis()});
        }
        continue;
      }
      if (decision.kind == agent_extension::LlmDecisionKind::kFail) {
        // A failed response is rejected as a whole. Never let its still-pending tool intent
        // execute, and offer the rejection to the turn-failure hooks first (events.ts).
        message.content.erase(
            std::remove_if(message.content.begin(), message.content.end(),
                           [](const ar::ContentBlock& block) {
                             return std::holds_alternative<ar::ToolCallBlock>(block);
                           }),
            message.content.end());
        const FailureHookOutcome outcome = recover_failure(
            message, agent_extension::TurnFailureReasonKind::kResponseRejected,
            decision.reason.empty() ? std::string("after_llm_call_failed") : decision.reason,
            request, false);
        if (outcome == FailureHookOutcome::kRecover) continue;
        if (outcome == FailureHookOutcome::kRestore) return result;
        AddUsage(result.usage, message.usage);
        context.messages.push_back(std::move(message));
        result.status = TurnStatus::kFailed;
        result.stop_reason = ar::StopReason::kError;
        result.error = shared::RuntimeError(
            decision.reason.empty() ? "TURN_FAILED" : decision.reason,
            "The turn ended: " + (decision.reason.empty() ? std::string("failed") : decision.reason),
            false);
        return result;
      }
    }
    // A provider error is offered to the turn-failure hook before the Turn ends (3.4). A
    // recovered response is dropped, as a retried one is, and the call repeats. A reply the loop
    // guard stopped is offered too: the reference reports it as a provider failure, and only the
    // hook's own bound keeps a repeating reply from looping forever.
    if (message.stop_reason == ar::StopReason::kError) {
      const FailureHookOutcome outcome =
          recover_failure(message, agent_extension::TurnFailureReasonKind::kProviderError, "",
                          request, attempt.loop.has_value());
      if (outcome == FailureHookOutcome::kRecover) continue;
      if (outcome == FailureHookOutcome::kRestore) return result;
    }

    AddUsage(result.usage, message.usage);
    context.messages.push_back(message);
    if (events.on_turn_end) events.on_turn_end(message);

    if (message.stop_reason == ar::StopReason::kError) {
      result.status = TurnStatus::kFailed;
      result.stop_reason = ar::StopReason::kError;
      const std::string code = attempt.loop ? "LLM_REPLY_LOOP" : FailureCode(message);
      const bool retryable = IsRetryableFailure(message);
      result.error = shared::RuntimeError(code, message.error_message.value_or("Model request failed."),
                                          retryable);
      return result;
    }
    if (message.stop_reason == ar::StopReason::kAborted) {
      result.status = TurnStatus::kCancelled;
      result.stop_reason = ar::StopReason::kAborted;
      result.error = shared::RuntimeError("ABORTED", "Execution was cancelled.");
      return result;
    }

    result.final_text = ar::TextOf(message);
    std::vector<const ar::ToolCallBlock*> calls = ar::ToolCalls(message);
    // Tool Search gateway: an `mcp_invoke` call whose target resolves runs as that target, so the
    // permission gate and the hooks see the real tool and its arguments. Storage is stable: the
    // deque never moves its elements.
    std::deque<ar::ToolCallBlock> gateway_targets;
    std::set<const ar::ToolCallBlock*> gateway_calls;
    if (options.resolve_gateway) {
      for (const ar::ToolCallBlock*& call : calls) {
        std::optional<ar::ToolCallBlock> target = options.resolve_gateway(*call);
        if (!target) continue;
        target->id = call->id;
        gateway_targets.push_back(std::move(*target));
        call = &gateway_targets.back();
        gateway_calls.insert(call);
      }
    }
    if (calls.empty()) {
      result.stop_reason = message.stop_reason;
      result.status = TurnStatus::kSucceeded;
      return result;
    }

    // Every run_code call of this reply shares one program clock (upstream keys it by the message).
    const std::uint64_t reply_key = NextReplyKey();
    // PTC direct calls of this reply: run_code children the model called by name. The last one
    // carries the reminder that names all of them (upstream directPtcChildCallWiring).
    std::vector<std::string> direct_child_names;
    std::string last_direct_child_id;
    for (const ar::ToolCallBlock* call : calls) {
      if (options.ptc_hidden_tools.count(call->name) != 0 && tools.Find(call->name) != nullptr) {
        direct_child_names.push_back(call->name);
        last_direct_child_id = call->id;
      }
    }
    for (const ar::ToolCallBlock* call : calls) {
      if (Cancelled(options)) {
        result.status = TurnStatus::kCancelled;
        result.stop_reason = ar::StopReason::kAborted;
        result.error = shared::RuntimeError("ABORTED", "Execution was cancelled.");
        return result;
      }
      if (events.on_tool_start) events.on_tool_start(*call);

      ar::ToolResultMessage tool_result;
      tool_result.tool_call_id = call->id;
      tool_result.tool_name = call->name;
      tool_result.timestamp_ms = ar::NowMillis();

      Tool* tool = tools.Find(call->name);
      const bool deferred_direct = tool != nullptr && options.deferred_tools.count(call->name) != 0 &&
                                   gateway_calls.count(call) == 0;
      std::string deny_reason;
      bool hook_blocked = false;
      bool permission_blocked = false;
      std::string tool_error_code;
      nlohmann::json extension_args = call->arguments;
      const bool direct_child_call =
          tool != nullptr && options.ptc_hidden_tools.count(call->name) != 0;
      if (direct_child_call) {
        extension_args = RepairToolArguments(tool->Definition().schema, call->arguments);
      }
      agent_extension::ToolCallCtx extension_call;
      extension_call.turn = extension_turn;
      extension_call.tool_call_id = call->id;
      extension_call.tool_name = call->name;
      extension_call.args = &extension_args;
      extension_call.definition = tool != nullptr ? &tool->Definition() : nullptr;
      extension_call.assistant_message = &message;
      std::optional<std::string> extension_text;
      bool terminate = false;
      if (tool != nullptr && options.extensions != nullptr) {
        const agent_extension::ToolDecision decision =
            options.extensions->BeforeToolCall(extension_call);
        if (decision.block) {
          hook_blocked = true;
          permission_blocked = decision.permission_blocked;
          deny_reason = decision.reason;
        }
      }
      if (tool != nullptr && options.hooks != nullptr && !options.hooks->empty()) {
        plugin_hooks::Outcome pre = options.hooks->Run(
            protocol::HookEvent::kPreToolUse, call->name,
            plugin_hooks::Payload(protocol::HookEvent::kPreToolUse, options.session_id,
                                  call->name, call->arguments, nlohmann::json(), ""),
            options.cwd);
        hook_blocked = pre.blocked;
        permission_blocked = false;
        deny_reason = pre.reason;
        ApplyHookSideEffects(pre, events, &context);
      }
      if (tool == nullptr) {
        tool_result.text = "Tool \"" + call->name + "\" not found";
        tool_result.is_error = true;
      } else if (hook_blocked) {
        tool_result.text = "Blocked by PreToolUse hook: " + deny_reason;
        tool_result.is_error = true;
      } else if (deferred_direct) {
        tool_result.text = "Tool \"" + call->name +
                           "\" is deferred: find it with tool_search, then call mcp_invoke with its "
                           "name and arguments.";
        tool_result.is_error = true;
        tool_error_code = "TOOL_DEFERRED";
      } else if (options.authorize &&
                 !options.authorize(tool->Definition(), extension_args, deny_reason)) {
        permission_blocked = true;
        tool_result.text = deny_reason.empty() ? "Permission denied for " + call->name : deny_reason;
        tool_result.is_error = true;
      } else {
        auto* nested_tool = dynamic_cast<NestedTool*>(tool);
        if (nested_tool != nullptr) {
          nested_tool->SetNestedToolReply(reply_key);
          nested_tool->SetNestedToolExecutor([&](const std::string& nested_name,
                                                  const nlohmann::json& nested_args) -> NestedCall {
            Tool* child = tools.Find(nested_name);
            const std::string child_id = shared::NewUuid();
            if (child == nullptr || child == tool ||
                dynamic_cast<NestedTool*>(child) != nullptr) {
              return nlohmann::json{
                  {"status", "failed"},
                  {"isError", true},
                  {"data", nlohmann::json::object()},
                  {"error", {{"code", "PTC_TOOL_NOT_FOUND"},
                              {"message", "Tool is not available to PTC: " + nested_name},
                              {"toolCallId", child_id}}}};
            }

            // The state outlives this call: the extension context points into it, and `complete`
            // reads it on the host thread after the child has run on its own thread.
            struct ChildCall {
              ar::ToolCallBlock block;
              nlohmann::json args;
              agent_extension::ToolCallCtx extension;
              ar::ToolResultMessage result;
              std::string error_code = "PTC_TOOL_EXECUTION_FAILED";
              std::string deny_reason;
              bool refused = false;
            };
            auto state = std::make_shared<ChildCall>();
            state->block = ar::ToolCallBlock{child_id, nested_name, nested_args};
            state->args = nested_args;
            if (events.on_tool_start) events.on_tool_start(state->block);
            state->result.tool_call_id = child_id;
            state->result.tool_name = nested_name;
            state->result.timestamp_ms = ar::NowMillis();
            state->extension.turn = extension_turn;
            state->extension.tool_call_id = child_id;
            state->extension.tool_name = nested_name;
            state->extension.args = &state->args;
            state->extension.definition = &child->Definition();
            state->extension.assistant_message = &message;

            // The program clock stands still for the whole admission: child hooks, the permission
            // gate and any approval it waits for (upstream pauseClockDuringAdmission).
            NestedAdmission admission(nested_tool);
            bool child_blocked = false;
            if (options.extensions != nullptr) {
              const agent_extension::ToolDecision decision =
                  options.extensions->BeforeToolCall(state->extension);
              if (decision.block) {
                child_blocked = true;
                state->error_code =
                    decision.permission_blocked ? "PTC_PERMISSION_DENIED" : "PTC_TOOL_BLOCKED";
                state->deny_reason = decision.reason;
              }
            }
            if (options.hooks != nullptr && !options.hooks->empty()) {
              plugin_hooks::Outcome pre = options.hooks->Run(
                  protocol::HookEvent::kPreToolUse, nested_name,
                  plugin_hooks::Payload(protocol::HookEvent::kPreToolUse, options.session_id,
                                        nested_name, nested_args, nlohmann::json(), ""),
                  options.cwd);
              if (pre.blocked) {
                if (!child_blocked) {
                  state->error_code = "PTC_TOOL_BLOCKED";
                  state->deny_reason = pre.reason;
                }
                child_blocked = true;
              }
              ApplyHookSideEffects(pre, events, &context);
            }

            NestedCall call;
            call.tool_call_id = child_id;
            call.mode = child->Definition().execution_mode;
            if (child_blocked) {
              state->refused = true;
              const ToolResult refusal{nested_name,
                                       "Child tool call was blocked: " + state->deny_reason, true};
              call.execute = [refusal] { return refusal; };
            } else if (options.authorize &&
                       !options.authorize(child->Definition(), state->args, state->deny_reason)) {
              state->refused = true;
              state->error_code = "PTC_PERMISSION_DENIED";
              const ToolResult refusal{nested_name,
                                       state->deny_reason.empty()
                                           ? "Permission denied for " + nested_name
                                           : state->deny_reason,
                                       true};
              call.execute = [refusal] { return refusal; };
            } else {
              // The only part that may run off the host thread: the child and its own arguments.
              call.execute = [child, state] { return child->Execute(state->args); };
            }
            // Admission ends before the deadline is read, so a bash timeout extends the clock from
            // the time the child actually starts. A refused child never runs and extends nothing.
            admission.End();
            if (!state->refused) nested_tool->ExtendNestedDeadline(nested_name, state->args);

            call.complete = [&, state, child_id, nested_name](const ToolResult& output) {
              state->result.text = output.text;
              state->result.is_error = output.is_error;
              if (!state->refused) {
                state->error_code =
                    output.error_code.empty() ? "PTC_TOOL_EXECUTION_FAILED" : output.error_code;
                if (output.terminate) state->result.is_error = false;
              }
              if (options.extensions != nullptr) {
                const std::optional<std::string> replacement = options.extensions->AfterToolCall(
                    state->extension, state->result.text, state->result.is_error);
                if (replacement) state->result.text = *replacement;
              }
              if (options.hooks != nullptr && !options.hooks->empty()) {
                plugin_hooks::Outcome post = options.hooks->Run(
                    protocol::HookEvent::kPostToolUse, nested_name,
                    plugin_hooks::Payload(protocol::HookEvent::kPostToolUse, options.session_id,
                                          nested_name, state->args,
                                          nlohmann::json{{"text", state->result.text},
                                                         {"is_error", state->result.is_error}},
                                          ""),
                    options.cwd);
                ApplyHookSideEffects(post, events, &context);
              }
              if (events.on_tool_end) events.on_tool_end(state->result);
              const bool failed = state->result.is_error;
              // Structured data comes from the tool's own result. Bash keeps its exit status on a
              // failed command; other tools have data only from a completed call. A hook that
              // rewrote the text leaves no structured data (upstream projectDesktopPtcToolResult).
              const bool rewritten = state->result.text != output.text;
              nlohmann::json data = nlohmann::json::object();
              if (!rewritten && (!failed || nested_name == "bash")) {
                data = NestedData(nested_name, output, state->args);
              }
              nlohmann::json projected{{"status", failed ? "failed" : "complete"},
                                       {"isError", failed},
                                       {"output", state->result.text},
                                       {"truncation", {{"truncated", "unknown"}}}};
              if (data.dump().size() <= kNestedDataMaxBytes) {
                projected["data"] = std::move(data);
              } else {
                projected["truncation"]["dataOmitted"] = true;
              }
              if (failed) {
                projected["error"] = {{"code", state->error_code},
                                      {"message", state->result.text},
                                      {"toolCallId", child_id}};
              }
              return projected;
            };
            return call;
          });
        }
        ToolResult output;
        try {
          output = tool->Execute(extension_args);
        } catch (...) {
          if (nested_tool != nullptr) nested_tool->SetNestedToolExecutor({});
          throw;
        }
        if (nested_tool != nullptr) nested_tool->SetNestedToolExecutor({});
        tool_result.text = std::move(output.text);
        tool_result.is_error = output.is_error;
        tool_result.media = std::move(output.media);
        terminate = output.terminate;
        tool_error_code = std::move(output.error_code);
      }

      if (options.extensions != nullptr && tool != nullptr) {
        extension_text = options.extensions->AfterToolCall(extension_call, tool_result.text,
                                                           tool_result.is_error);
        if (extension_text) tool_result.text = *extension_text;
      }

      if (options.hooks != nullptr && !options.hooks->empty() && tool != nullptr) {
        plugin_hooks::Outcome post = options.hooks->Run(
            protocol::HookEvent::kPostToolUse, call->name,
            plugin_hooks::Payload(protocol::HookEvent::kPostToolUse, options.session_id,
                                  call->name, call->arguments,
                                  nlohmann::json{{"text", tool_result.text},
                                                 {"is_error", tool_result.is_error}},
                                  ""),
            options.cwd);
        ApplyHookSideEffects(post, events, &context);
      }

      if (direct_child_call && call->id == last_direct_child_id) {
        tool_result.text += "\n" + RenderDirectCallReminder(direct_child_names);
      }
      if (events.on_tool_end) events.on_tool_end(tool_result);
      observations.push_back(tool_result);
      observation_args.push_back(call->arguments);
      if (permission_blocked) permission_blocked_tool_call_ids.push_back(call->id);
      observation_error_codes.push_back(
          tool_result.is_error ? std::move(tool_error_code) : std::string());
      if (terminate) {
        // A lifecycle tool ends the Turn as soon as its result is recorded. The result is kept in
        // the history too, so the call the assistant made stays paired with its result.
        context.messages.push_back(std::move(tool_result));
        result.status = TurnStatus::kSucceeded;
        result.stop_reason = message.stop_reason;
        return result;
      }
      context.messages.push_back(std::move(tool_result));
    }

    if (options.extensions != nullptr) {
      for (std::string& steering : options.extensions->StepEnd(
               {extension_turn, observations, observation_args, false,
                permission_blocked_tool_call_ids, observation_error_codes})) {
        context.messages.push_back(ar::UserMessage{std::move(steering), ar::NowMillis()});
      }
    }
    observations.clear();
    observation_args.clear();
    permission_blocked_tool_call_ids.clear();
    observation_error_codes.clear();
  }

  result.status = TurnStatus::kLimitExceeded;
  result.stop_reason = ar::StopReason::kError;
  result.error = shared::RuntimeError(
      "LIMIT_EXCEEDED", "Stopped after " + std::to_string(options.max_steps) + " assistant steps.");
  return result;
}

}  // namespace mcode::agent_core
