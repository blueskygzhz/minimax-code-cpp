#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "agent-core/retry.h"
#include "agent-core/turn_runner.h"
#include "agent-runtime/http.h"
#include "agent-extension/api.h"
#include "agent-extension/output_limit_recovery.h"
#include "agent-tools/ptc_tool.h"
#include "config/config.h"

namespace mcode::agent_core {
namespace {

using agent_runtime::AssistantMessage;
using agent_runtime::ContentBlock;
using agent_runtime::ModelConfig;
using agent_runtime::StopReason;
using agent_runtime::TextBlock;
using agent_runtime::ToolCallBlock;
using agent_runtime::ToolResultMessage;

class ScriptedProvider : public agent_runtime::Provider {
 public:
  explicit ScriptedProvider(std::vector<AssistantMessage> script)
      : script_(script.begin(), script.end()) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context& context,
                          const agent_runtime::StreamCallbacks& callbacks) override {
    seen_message_counts.push_back(context.messages.size());
    AssistantMessage next = script_.front();
    script_.pop_front();
    if (!next.error_message && callbacks.on_text_delta) {
      const std::string text = agent_runtime::TextOf(next);
      if (!text.empty()) callbacks.on_text_delta(text);
    }
    return next;
  }

  std::vector<std::size_t> seen_message_counts;

 private:
  std::deque<AssistantMessage> script_;
};

// Emits `repeat` copies of `line` while returning a normal message; used to
// exercise the reply loop guard.
class LoopingProvider : public agent_runtime::Provider {
 public:
  LoopingProvider(std::string line, int repeat) : line_(std::move(line)), repeat_(repeat) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context&,
                          const agent_runtime::StreamCallbacks& callbacks) override {
    for (int i = 0; i < repeat_; ++i) {
      if (callbacks.on_text_delta) callbacks.on_text_delta(line_);
    }
    AssistantMessage message;
    message.content.push_back(TextBlock{"loop"});
    message.stop_reason = StopReason::kStop;
    return message;
  }

 private:
  std::string line_;
  int repeat_;
};

class EchoTool : public Tool {
 public:
  EchoTool() {
    definition_.name = "echo";
    definition_.description = "echo";
    definition_.schema = {{"type", "object"}};
  }
  const ToolDefinition& Definition() const override { return definition_; }
  ToolResult Execute(const nlohmann::json& arguments) override {
    ++calls;
    return {definition_.name, arguments.value("text", std::string()), false};
  }
  int calls = 0;

 private:
  ToolDefinition definition_;
};

class StructuredErrorTool : public Tool {
 public:
  StructuredErrorTool() {
    definition_.name = "coded_error";
    definition_.description = "structured error fixture";
    definition_.schema = {{"type", "object"}};
  }
  const ToolDefinition& Definition() const override { return definition_; }
  ToolResult Execute(const nlohmann::json&) override {
    return {definition_.name, "failure", true, false, "EACCES"};
  }

 private:
  ToolDefinition definition_;
};

AssistantMessage Reply(std::vector<ContentBlock> content, StopReason reason) {
  AssistantMessage message;
  message.content = std::move(content);
  message.stop_reason = reason;
  message.model = "test-model";
  return message;
}

AssistantMessage Error(int status, const std::string& text) {
  AssistantMessage message;
  message.stop_reason = StopReason::kError;
  message.error_message = text;
  message.http_status = status;
  return message;
}

ModelConfig Model() {
  ModelConfig model;
  model.id = "test-model";
  model.provider_id = "minimax";
  return model;
}

TurnOptions Options() {
  TurnOptions options;
  options.retry.base_delay_ms = 1;
  options.retry.max_delay_ms = 1;
  options.retry.max_retries = 3;
  options.retry.max_elapsed_ms = 60000;
  options.random_seed = 42;
  return options;
}

AssistantMessage EmptyReply(const std::string& api = {}) {
  AssistantMessage message = Reply({}, StopReason::kStop);
  message.api = api;
  return message;
}

class VisibleOutputFailureProvider : public agent_runtime::Provider {
 public:
  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context&,
                          const agent_runtime::StreamCallbacks& callbacks) override {
    ++calls;
    if (callbacks.on_text_delta) callbacks.on_text_delta("already visible");
    return Error(503, "upstream error");
  }

  int calls = 0;
};

class VisibleOutputEmptyProvider : public agent_runtime::Provider {
 public:
  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context&,
                          const agent_runtime::StreamCallbacks& callbacks) override {
    ++calls;
    if (callbacks.on_text_delta) callbacks.on_text_delta("visible despite empty final");
    return EmptyReply();
  }

  int calls = 0;
};

class CancelDuringFailureProvider : public agent_runtime::Provider {
 public:
  explicit CancelDuringFailureProvider(std::atomic<bool>* cancel) : cancel_(cancel) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context&,
                          const agent_runtime::StreamCallbacks&) override {
    ++calls;
    cancel_->store(true);
    return Error(503, "upstream error");
  }

  int calls = 0;

 private:
  std::atomic<bool>* cancel_;
};

TEST(TurnRunnerTest, ExecutesToolCallsAndReturnsTheFinalAnswer) {
  ScriptedProvider provider({
      Reply({ToolCallBlock{"c1", "echo", {{"text", "hi"}}}}, StopReason::kToolUse),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  ToolRegistry tools;
  tools.Add(std::make_unique<EchoTool>());
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, Options());

  EXPECT_EQ(result.status, TurnStatus::kSucceeded);
  EXPECT_EQ(result.steps, 2);
  EXPECT_EQ(result.final_text, "done");
  ASSERT_EQ(context.messages.size(), 3u);
  const auto& tool_message = std::get<ToolResultMessage>(context.messages[1]);
  EXPECT_EQ(tool_message.text, "hi");
  EXPECT_FALSE(tool_message.is_error);
}

// Records the messages of each request and replies from a script.
class RecordingProvider : public agent_runtime::Provider {
 public:
  explicit RecordingProvider(std::vector<AssistantMessage> script)
      : script_(script.begin(), script.end()) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context& context,
                          const agent_runtime::StreamCallbacks&) override {
    requests.push_back(context.messages);
    AssistantMessage next = script_.front();
    script_.pop_front();
    return next;
  }

  std::vector<std::vector<agent_runtime::Message>> requests;

 private:
  std::deque<AssistantMessage> script_;
};

TEST(TurnRunnerTest, CompactedContinuationHintReachesTheRequestOnly) {
  // The first reply is cut off while reasoning and is continued with a follow-up.
  // Before the second call a compaction replaces the history, and the hint of the
  // output-limit extension is sent with the request but never persisted.
  agent_extension::AgentExtension compactor{
      "test-compactor", "", [](agent_extension::ExtensionApi& api) {
        api.BeforeLlmCallHandler([](const agent_extension::BeforeLlmCallInput& input) {
          if (input.context->messages.size() < 3) return agent_extension::BeforeLlmCallDecision{};
          agent_extension::BeforeLlmCallDecision replaced =
              agent_extension::BeforeLlmCallDecision::Replace(
                  {agent_runtime::UserMessage{"<summary>", 1}}, "compaction");
          replaced.compacted = true;
          return replaced;
        });
      }};
  agent_extension::ExtensionSet extensions;
  extensions.Add(compactor);
  extensions.Add(agent_extension::OutputLimitRecoveryExtension(
      agent_extension::OutputLimitRecoveryExtensionOptions{}));

  RecordingProvider provider({
      Reply({agent_runtime::ThinkingBlock{"long reasoning"}}, StopReason::kLength),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  agent_runtime::Context context;
  context.messages.push_back(agent_runtime::UserMessage{"question", 1});
  TurnOptions options = Options();
  options.extensions = &extensions;
  ToolRegistry tools;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(result.status, TurnStatus::kSucceeded);
  ASSERT_EQ(provider.requests.size(), 2u);
  const std::vector<agent_runtime::Message>& second = provider.requests[1];
  ASSERT_FALSE(second.empty());
  const auto* hint = std::get_if<agent_runtime::UserMessage>(&second.back());
  ASSERT_NE(hint, nullptr);
  EXPECT_EQ(hint->text, agent_extension::OutputLimitCompactedPrompt());
  // Persisted history: the summary and the final answer, no hint.
  ASSERT_EQ(context.messages.size(), 2u);
  const auto* summary = std::get_if<agent_runtime::UserMessage>(&context.messages[0]);
  ASSERT_NE(summary, nullptr);
  EXPECT_EQ(summary->text, "<summary>");
}

TEST(TurnRunnerTest, PermissionDenialBecomesAToolError) {
  std::vector<std::string> permission_blocked_ids;
  agent_extension::AgentExtension observer{
      "permission-observer", "", [&permission_blocked_ids](agent_extension::ExtensionApi& api) {
        api.StepEndHandler([&permission_blocked_ids](const agent_extension::StepEndEvent& event) {
          permission_blocked_ids = event.permission_blocked_tool_call_ids;
          return std::vector<std::string>();
        });
      }};
  agent_extension::ExtensionSet extensions;
  extensions.Add(observer);
  ScriptedProvider provider({
      Reply({ToolCallBlock{"c1", "echo", {{"text", "hi"}}}}, StopReason::kToolUse),
      Reply({TextBlock{"ok"}}, StopReason::kStop),
  });
  ToolRegistry tools;
  tools.Add(std::make_unique<EchoTool>());
  TurnOptions options = Options();
  options.authorize = [](const ToolDefinition&, const nlohmann::json&, std::string& reason) {
    reason = "denied by test";
    return false;
  };
  options.extensions = &extensions;
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);
  EXPECT_EQ(result.status, TurnStatus::kSucceeded);
  const auto& tool_message = std::get<ToolResultMessage>(context.messages[1]);
  EXPECT_TRUE(tool_message.is_error);
  EXPECT_EQ(tool_message.text, "denied by test");
  EXPECT_EQ(permission_blocked_ids, (std::vector<std::string>{"c1"}));
}

TEST(TurnRunnerTest, StructuredToolErrorCodeReachesStepObservers) {
  std::vector<std::string> observed_codes;
  agent_extension::AgentExtension observer{
      "error-code-observer", "", [&observed_codes](agent_extension::ExtensionApi& api) {
        api.StepEndHandler([&observed_codes](const agent_extension::StepEndEvent& event) {
          observed_codes = event.tool_error_codes;
          return std::vector<std::string>();
        });
      }};
  agent_extension::ExtensionSet extensions;
  extensions.Add(observer);
  ScriptedProvider provider({
      Reply({ToolCallBlock{"coded-call", "coded_error", nlohmann::json::object()}},
            StopReason::kToolUse),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  ToolRegistry tools;
  tools.Add(std::make_unique<StructuredErrorTool>());
  TurnOptions options = Options();
  options.extensions = &extensions;
  agent_runtime::Context context;
  const TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(result.status, TurnStatus::kSucceeded);
  EXPECT_EQ(observed_codes, (std::vector<std::string>{"EACCES"}));
}

TEST(TurnRunnerTest, RetriesRetryableFailuresWithoutOutput) {
  ScriptedProvider provider({
      Error(429, "rate limited"),
      Reply({TextBlock{"recovered"}}, StopReason::kStop),
  });
  ToolRegistry tools;
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, Options());
  EXPECT_EQ(result.status, TurnStatus::kSucceeded);
  EXPECT_EQ(result.retries, 1);
  EXPECT_EQ(result.final_text, "recovered");
  EXPECT_EQ(provider.seen_message_counts.size(), 2u);
}

TEST(TurnRunnerTest, RetriesEmptyResponsesWithinTheSharedRetryBudget) {
  ScriptedProvider provider({
      EmptyReply(),
      EmptyReply(),
      Reply({TextBlock{"recovered"}}, StopReason::kStop),
  });
  ToolRegistry tools;
  TurnOptions options = Options();
  options.retry.max_retries = 2;
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(result.status, TurnStatus::kSucceeded);
  EXPECT_EQ(result.retries, 2);
  EXPECT_EQ(result.final_text, "recovered");
  EXPECT_EQ(provider.seen_message_counts.size(), 3u);
}

TEST(TurnRunnerTest, EmptyResponseRetryLimitHandsTheFinalEmptyReplyOver) {
  ScriptedProvider provider({EmptyReply(), EmptyReply(), EmptyReply()});
  ToolRegistry tools;
  TurnOptions options = Options();
  options.retry.empty_retries = 1;
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(result.status, TurnStatus::kSucceeded);
  EXPECT_EQ(result.retries, 1);
  EXPECT_EQ(provider.seen_message_counts.size(), 2u);
  ASSERT_EQ(context.messages.size(), 1u);
  EXPECT_TRUE(agent_runtime::TextOf(std::get<AssistantMessage>(context.messages.front())).empty());
}

TEST(TurnRunnerTest, CountedAnthropicEmptyResponseIsNotRetried) {
  AssistantMessage counted = EmptyReply("anthropic-messages");
  counted.usage.input = 1;
  ScriptedProvider provider({counted, Reply({TextBlock{"unused"}}, StopReason::kStop)});
  ToolRegistry tools;
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, Options());

  EXPECT_EQ(result.status, TurnStatus::kSucceeded);
  EXPECT_EQ(result.retries, 0);
  EXPECT_EQ(provider.seen_message_counts.size(), 1u);
}

TEST(TurnRunnerTest, DoesNotRetryAfterVisibleOutput) {
  VisibleOutputFailureProvider provider;
  ToolRegistry tools;
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, Options());

  EXPECT_EQ(result.status, TurnStatus::kFailed);
  EXPECT_EQ(result.retries, 0);
  EXPECT_EQ(provider.calls, 1);
}

TEST(TurnRunnerTest, DoesNotRetryEmptyResponseAfterVisibleOutput) {
  VisibleOutputEmptyProvider provider;
  ToolRegistry tools;
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, Options());

  EXPECT_EQ(result.status, TurnStatus::kSucceeded);
  EXPECT_EQ(result.retries, 0);
  EXPECT_EQ(provider.calls, 1);
}

TEST(TurnRunnerTest, DoesNotRetryWhenCancellationArrivesWithAFailure) {
  std::atomic<bool> cancel{false};
  CancelDuringFailureProvider provider(&cancel);
  ToolRegistry tools;
  TurnOptions options = Options();
  options.cancel = &cancel;
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(result.status, TurnStatus::kCancelled);
  EXPECT_EQ(result.retries, 0);
  EXPECT_EQ(provider.calls, 1);
}

TEST(TurnRunnerTest, DoesNotRetryAuthFailures) {
  ScriptedProvider provider({Error(401, "bad key")});
  ToolRegistry tools;
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, Options());
  EXPECT_EQ(result.status, TurnStatus::kFailed);
  EXPECT_EQ(result.error.code, "LLM_AUTH_ERROR");
  EXPECT_EQ(result.retries, 0);
}

TEST(TurnRunnerTest, StopsAtTheStepLimit) {
  std::vector<AssistantMessage> script;
  for (int i = 0; i < 3; ++i) {
    script.push_back(Reply({ToolCallBlock{"c" + std::to_string(i), "echo", nlohmann::json::object()}},
                           StopReason::kToolUse));
  }
  ScriptedProvider provider(script);
  ToolRegistry tools;
  tools.Add(std::make_unique<EchoTool>());
  TurnOptions options = Options();
  options.max_steps = 2;
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);
  EXPECT_EQ(result.status, TurnStatus::kLimitExceeded);
  EXPECT_EQ(result.steps, 2);
  EXPECT_EQ(result.error.code, "LIMIT_EXCEEDED");
}

TEST(TurnRunnerTest, HonorsCancellationBeforeTheFirstStep) {
  ScriptedProvider provider({Reply({TextBlock{"x"}}, StopReason::kStop)});
  ToolRegistry tools;
  std::atomic<bool> cancel{true};
  TurnOptions options = Options();
  options.cancel = &cancel;
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);
  EXPECT_EQ(result.status, TurnStatus::kCancelled);
  EXPECT_TRUE(context.messages.empty());
}

TEST(TurnRunnerTest, HonorsAnExpiredDeadline) {
  ScriptedProvider provider({Reply({TextBlock{"x"}}, StopReason::kStop)});
  ToolRegistry tools;
  TurnOptions options = Options();
  options.deadline_ms = agent_runtime::NowMillis() - 1;
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);
  EXPECT_EQ(result.status, TurnStatus::kTimeout);
}

TEST(TurnRunnerTest, LoopGuardStopsARepetitiveReply) {
  LoopingProvider provider("Let me write the file.\n", 100);
  ToolRegistry tools;
  TurnOptions options = Options();
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);
  EXPECT_EQ(result.status, TurnStatus::kFailed);
  EXPECT_EQ(result.error.code, "LLM_REPLY_LOOP");
  EXPECT_NE(result.error.message.find("stuck in a loop"), std::string::npos);
}

TEST(RetryPolicyTest, ClassifiesFailures) {
  EXPECT_TRUE(IsRetryableFailure(Error(429, "x")));
  EXPECT_TRUE(IsRetryableFailure(Error(503, "x")));
  EXPECT_TRUE(IsRetryableFailure(Error(0, "connect failed")));
  EXPECT_FALSE(IsRetryableFailure(Error(400, "bad request")));
  EXPECT_FALSE(IsRetryableFailure(Error(401, "bad key")));
  EXPECT_FALSE(IsRetryableFailure(Reply({}, StopReason::kStop)));
}

TEST(RetryPolicyTest, DelayIsBoundedAndHonorsRetryAfter) {
  RetryPolicy policy;
  std::mt19937 random(7);
  for (int retry = 0; retry < 8; ++retry) {
    const std::int64_t delay = RetryDelayMs(policy, retry, std::nullopt, 600000, random);
    EXPECT_GE(delay, policy.base_delay_ms / 2);
    EXPECT_LE(delay, policy.max_delay_ms);
  }
  EXPECT_EQ(RetryDelayMs(policy, 0, 45000, 60000, random), 45000);
  EXPECT_EQ(RetryDelayMs(policy, 0, std::optional<std::int64_t>{0}, 60000, random), 0);
  EXPECT_GE(RetryDelayMs(policy, 0, std::nullopt, 60000, random),
            policy.base_delay_ms / 2);
  EXPECT_EQ(RetryDelayMs(policy, 0, 300000, 600000, random), 120000);
  EXPECT_EQ(RetryDelayMs(policy, 0, 300000, 30000, random), 30000);

  policy.max_delay_ms = 5000;
  policy.max_elapsed_ms = 20000;
  EXPECT_EQ(RetryDelayMs(policy, 0, 45000, 60000, random), 10000);
}

TEST(RetryPolicyTest, ParsesRetryAfterMillisecondsSecondsAndHttpDates) {
  constexpr std::int64_t k2025NewYearMs = 1735689600000;
  EXPECT_EQ(agent_runtime::ParseRetryAfterMs({{"Retry-After-Ms", "250.1"}, {"retry-after", "30"}},
                              k2025NewYearMs),
            251);
  EXPECT_EQ(agent_runtime::ParseRetryAfterMs({{"Retry-After", "2.25"}}, k2025NewYearMs), 2250);
  EXPECT_EQ(agent_runtime::ParseRetryAfterMs({{"Retry-After", "Wed, 01 Jan 2025 00:00:05 GMT"}},
                              k2025NewYearMs),
            5000);
  EXPECT_EQ(agent_runtime::ParseRetryAfterMs({{"Retry-After", "Tue, 31 Dec 2024 23:59:55 GMT"}},
                              k2025NewYearMs),
            0);
  EXPECT_EQ(agent_runtime::ParseRetryAfterMs({{"retry-after-ms", "not-a-number"}, {"Retry-After", "3"}},
                              k2025NewYearMs),
            3000);
  EXPECT_EQ(agent_runtime::ParseRetryAfterMs({{"Retry-After-Ms", "0"}}, k2025NewYearMs),
            std::optional<std::int64_t>{0});
  EXPECT_FALSE(agent_runtime::ParseRetryAfterMs({{"Retry-After", "invalid"}},
                                                k2025NewYearMs)
                   .has_value());
}

TEST(RetryPolicyTest, MapsFailuresToProtocolCodes) {
  EXPECT_EQ(FailureCode(Error(401, "x")), "LLM_AUTH_ERROR");
  EXPECT_EQ(FailureCode(Error(429, "x")), "LLM_RATE_LIMITED");
  EXPECT_EQ(FailureCode(Error(402, "x")), "LLM_CREDITS_EXHAUSTED");
  EXPECT_EQ(FailureCode(Error(500, "x")), "LLM_UPSTREAM_ERROR");
}

TEST(TurnFailureTest, AReplayResendsTheFailedRequestOnceWithoutTheBeforeCallHooks) {
  int before_calls = 0;
  int asked = 0;
  agent_extension::AgentExtension extension{
      "test-failure", "", [&](agent_extension::ExtensionApi& api) {
        api.BeforeLlmCallHandler([&](const agent_extension::BeforeLlmCallInput&) {
          ++before_calls;
          return agent_extension::BeforeLlmCallDecision{};
        });
        api.TurnFailureHandler([&](const agent_extension::TurnFailureEvent&) {
          ++asked;
          return asked == 1 ? agent_extension::TurnFailureDecision::Recover("bunny_resend", true)
                            : agent_extension::TurnFailureDecision::Continue();
        });
      }};
  agent_extension::ExtensionSet extensions;
  extensions.Add(extension);
  RecordingProvider provider({
      Error(400, "bad request"),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  agent_runtime::Context context;
  context.messages.push_back(agent_runtime::UserMessage{"question", 1});
  TurnOptions options = Options();
  options.extensions = &extensions;
  ToolRegistry tools;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(result.status, TurnStatus::kSucceeded);
  EXPECT_EQ(result.final_text, "done");
  EXPECT_EQ(asked, 1);
  EXPECT_EQ(before_calls, 1);
  // The resent request is the failed one as it was sent.
  ASSERT_EQ(provider.requests.size(), 2u);
  ASSERT_EQ(provider.requests[1].size(), provider.requests[0].size());
  EXPECT_EQ(std::get<agent_runtime::UserMessage>(provider.requests[1][0]).text, "question");
  // The failed response is dropped from the history, as a retried one is.
  EXPECT_EQ(context.messages.size(), 2u);
}

TEST(TurnFailureTest, ARecoveryThatIsNotAReplayRunsTheBeforeCallHooksAgain) {
  int before_calls = 0;
  int asked = 0;
  agent_extension::AgentExtension extension{
      "test-failure", "", [&](agent_extension::ExtensionApi& api) {
        api.BeforeLlmCallHandler([&](const agent_extension::BeforeLlmCallInput&) {
          ++before_calls;
          return agent_extension::BeforeLlmCallDecision{};
        });
        api.TurnFailureHandler([&](const agent_extension::TurnFailureEvent&) {
          ++asked;
          return asked == 1
                     ? agent_extension::TurnFailureDecision::Recover("bunny_emergency_rebuild", false)
                     : agent_extension::TurnFailureDecision::Continue();
        });
      }};
  agent_extension::ExtensionSet extensions;
  extensions.Add(extension);
  RecordingProvider provider({
      Error(400, "bad request"),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  agent_runtime::Context context;
  context.messages.push_back(agent_runtime::UserMessage{"question", 1});
  TurnOptions options = Options();
  options.extensions = &extensions;
  ToolRegistry tools;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(result.status, TurnStatus::kSucceeded);
  EXPECT_EQ(before_calls, 2);
  EXPECT_EQ(context.messages.size(), 2u);
}

TEST(TurnFailureTest, RecoveriesAreBoundedPerTurnAndThenTheFailureEndsTheTurn) {
  int asked = 0;
  agent_extension::AgentExtension extension{
      "test-failure", "", [&](agent_extension::ExtensionApi& api) {
        api.TurnFailureHandler([&](const agent_extension::TurnFailureEvent&) {
          ++asked;
          return agent_extension::TurnFailureDecision::Recover("bunny_resend", true);
        });
      }};
  agent_extension::ExtensionSet extensions;
  extensions.Add(extension);
  // The hook asks every time; the fifth failure is not offered again (4 recoveries per Turn).
  RecordingProvider provider({
      Error(400, "bad request"),
      Error(400, "bad request"),
      Error(400, "bad request"),
      Error(400, "bad request"),
      Error(400, "bad request"),
  });
  agent_runtime::Context context;
  context.messages.push_back(agent_runtime::UserMessage{"question", 1});
  TurnOptions options = Options();
  options.extensions = &extensions;
  ToolRegistry tools;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(result.status, TurnStatus::kFailed);
  EXPECT_EQ(result.error.code, "INTERNAL");
  EXPECT_EQ(asked, 4);
  EXPECT_EQ(provider.requests.size(), 5u);
}

TEST(TurnFailureTest, WithoutARecoveryTheFailureEndsTheTurnAsItDoesToday) {
  agent_extension::AgentExtension extension{
      "test-failure", "", [](agent_extension::ExtensionApi& api) {
        api.BeforeLlmCallHandler([](const agent_extension::BeforeLlmCallInput&) {
          return agent_extension::BeforeLlmCallDecision{};
        });
      }};
  agent_extension::ExtensionSet extensions;
  extensions.Add(extension);
  RecordingProvider provider({Error(400, "bad request")});
  agent_runtime::Context context;
  context.messages.push_back(agent_runtime::UserMessage{"question", 1});
  TurnOptions options = Options();
  options.extensions = &extensions;
  ToolRegistry tools;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(result.status, TurnStatus::kFailed);
  EXPECT_EQ(provider.requests.size(), 1u);
  EXPECT_EQ(context.messages.size(), 2u);
}

TEST(TurnFailureTest, RestoreEndsTheTurnWithTheFailureTheRecoveryReplaced) {
  int asked = 0;
  agent_extension::AgentExtension extension{
      "test-failure", "", [&](agent_extension::ExtensionApi& api) {
        api.TurnFailureHandler([&](const agent_extension::TurnFailureEvent&) {
          ++asked;
          // The repeated call fails for a reason of the host's own: report the failure the
          // recovery replaced instead of it (Pi's `restore`, spec 2.3, 3.7).
          return asked == 1 ? agent_extension::TurnFailureDecision::Recover("bunny_emergency_rebuild",
                                                                            false)
                            : agent_extension::TurnFailureDecision::Restore();
        });
      }};
  agent_extension::ExtensionSet extensions;
  extensions.Add(extension);
  RecordingProvider provider({
      Error(500, "upstream error"),
      Error(400, "bad request"),
  });
  agent_runtime::Context context;
  context.messages.push_back(agent_runtime::UserMessage{"question", 1});
  TurnOptions options = Options();
  // One physical attempt per failure: the 5xx retry loop would consume the script's second entry.
  options.retry.max_retries = 0;
  options.extensions = &extensions;
  ToolRegistry tools;
  const TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(result.status, TurnStatus::kFailed);
  EXPECT_EQ(asked, 2);
  // The restored failure is the one the first recovery replaced, not the retry's.
  EXPECT_EQ(result.error.code, "LLM_UPSTREAM_ERROR");
  EXPECT_EQ(result.error.message, "upstream error");
}

TEST(TurnFailureTest, AnAfterLlmRejectionIsOfferedToTheHookWithItsReason) {
  int asked = 0;
  std::string seen_reason;
  agent_extension::AgentExtension failing{"test-reject", "",
                                          [](agent_extension::ExtensionApi& api) {
                                            api.AfterLlmCallHandler(
                                                [](const agent_extension::AfterLlmCallEvent& event) {
                                                  if (event.message != nullptr &&
                                                      !agent_runtime::ToolCalls(*event.message)
                                                           .empty()) {
                                                    // A rejected response keeps a tool call that
                                                    // must never run.
                                                    return agent_extension::LlmDecision::Fail(
                                                        "request_media");
                                                  }
                                                  return agent_extension::LlmDecision::Continue();
                                                });
                                          }};
  agent_extension::AgentExtension recovering{
      "test-failure", "", [&](agent_extension::ExtensionApi& api) {
        api.TurnFailureHandler([&](const agent_extension::TurnFailureEvent& event) {
          ++asked;
          if (event.kind != agent_extension::TurnFailureReasonKind::kResponseRejected) {
            return agent_extension::TurnFailureDecision::Continue();
          }
          seen_reason = event.reason;
          return asked == 1 ? agent_extension::TurnFailureDecision::Recover("bunny_resend", true)
                            : agent_extension::TurnFailureDecision::Continue();
        });
      }};
  agent_extension::ExtensionSet extensions;
  extensions.Add(failing);
  extensions.Add(recovering);
  RecordingProvider provider({
      Reply({ToolCallBlock{"id-1", "echo", nlohmann::json{{"text", "x"}}}}, StopReason::kToolUse),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  agent_runtime::Context context;
  context.messages.push_back(agent_runtime::UserMessage{"question", 1});
  TurnOptions options = Options();
  options.extensions = &extensions;
  ToolRegistry tools;
  tools.Add(std::unique_ptr<Tool>(new EchoTool()));
  const TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(result.status, TurnStatus::kSucceeded);
  EXPECT_EQ(result.final_text, "done");
  EXPECT_EQ(asked, 1);
  EXPECT_EQ(seen_reason, "request_media");
}

TEST(TurnFailureTest, ARestoreWithoutAReplacedFailureLeavesTheFailureAsItIs) {
  agent_extension::AgentExtension extension{
      "test-failure", "", [](agent_extension::ExtensionApi& api) {
        api.TurnFailureHandler([](const agent_extension::TurnFailureEvent&) {
          return agent_extension::TurnFailureDecision::Restore();
        });
      }};
  agent_extension::ExtensionSet extensions;
  extensions.Add(extension);
  RecordingProvider provider({Error(503, "bad gateway")});
  agent_runtime::Context context;
  context.messages.push_back(agent_runtime::UserMessage{"question", 1});
  TurnOptions options = Options();
  options.retry.max_retries = 0;
  options.extensions = &extensions;
  ToolRegistry tools;
  const TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(result.status, TurnStatus::kFailed);
  EXPECT_EQ(result.error.code, "LLM_UPSTREAM_ERROR");
  EXPECT_EQ(result.error.message, "bad gateway");
}

class SchemaRecordingTool : public Tool {
 public:
  SchemaRecordingTool() {
    definition_.name = "weather__get_weather";
    definition_.description = "weather";
    definition_.schema = {{"type", "object"},
                          {"properties",
                           {{"city", {{"type", "string"}}}, {"days", {{"type", "integer"}}}}}};
  }
  const ToolDefinition& Definition() const override { return definition_; }
  ToolResult Execute(const nlohmann::json& arguments) override {
    received = arguments;
    return {definition_.name, "sunny", false, false, {}};
  }
  nlohmann::json received;

 private:
  ToolDefinition definition_;
};

TEST(TurnRunnerTest, DirectCallOfHiddenPtcChildRepairsArgumentsAndGetsReminder) {
  ScriptedProvider provider({
      Reply({ToolCallBlock{"c1", "weather__get_weather", {{"city", "北京"}, {"days", "3"}}}},
            StopReason::kToolUse),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  ToolRegistry tools;
  auto tool = std::make_unique<SchemaRecordingTool>();
  SchemaRecordingTool* recorded = tool.get();
  tools.Add(std::move(tool));
  TurnOptions options = Options();
  options.ptc_hidden_tools = {"weather__get_weather"};
  agent_runtime::Context context;
  TurnResult result = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(result.status, TurnStatus::kSucceeded);
  EXPECT_EQ(recorded->received["days"], 3);
  ASSERT_GE(context.messages.size(), 2u);
  const auto& tool_message = std::get<ToolResultMessage>(context.messages[1]);
  EXPECT_EQ(tool_message.text,
            "sunny\n" + RenderDirectCallReminder({"weather__get_weather"}));
}

TEST(TurnRunnerTest, DirectCallOutsidePtcLeavesArgumentsAndResultUntouched) {
  ScriptedProvider provider({
      Reply({ToolCallBlock{"c1", "weather__get_weather", {{"days", "3"}}}},
            StopReason::kToolUse),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  ToolRegistry tools;
  auto tool = std::make_unique<SchemaRecordingTool>();
  SchemaRecordingTool* recorded = tool.get();
  tools.Add(std::move(tool));
  agent_runtime::Context context;
  RunTurn(provider, Model(), context, tools, TurnEvents{}, Options());

  EXPECT_EQ(recorded->received["days"], "3");
  const auto& tool_message = std::get<ToolResultMessage>(context.messages[1]);
  EXPECT_EQ(tool_message.text, "sunny");
}

class CountingDeferredTool : public Tool {
 public:
  explicit CountingDeferredTool(std::string name) {
    definition_.name = std::move(name);
    definition_.description = "deferred";
    definition_.schema = {{"type", "object"}};
  }
  const ToolDefinition& Definition() const override { return definition_; }
  ToolResult Execute(const nlohmann::json&) override {
    ++runs;
    return {definition_.name, "ran", false, false, {}};
  }
  int runs = 0;

 private:
  ToolDefinition definition_;
};

class GatewayTool : public Tool {
 public:
  GatewayTool() {
    definition_.name = "mcp_invoke";
    definition_.description = "gateway";
    definition_.schema = {{"type", "object"}};
  }
  const ToolDefinition& Definition() const override { return definition_; }
  ToolResult Execute(const nlohmann::json&) override {
    return {definition_.name, "not routed", true, false, "INVALID_ARGUMENT"};
  }

 private:
  ToolDefinition definition_;
};

TEST(TurnRunnerTest, GatewayCallRunsTheTargetThroughTheAuthorizerUnderItsOwnName) {
  ScriptedProvider provider({
      Reply({ToolCallBlock{"g1", "mcp_invoke",
                           {{"tool_name", "weather__get_weather"}, {"arguments", {{"city", "北京"}}}}}},
            StopReason::kToolUse),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  ToolRegistry tools;
  auto target = std::make_unique<CountingDeferredTool>("weather__get_weather");
  CountingDeferredTool* counted = target.get();
  tools.Add(std::move(target));
  tools.Add(std::make_unique<GatewayTool>());
  std::vector<std::string> authorized;
  TurnOptions options = Options();
  options.deferred_tools = {"weather__get_weather"};
  options.resolve_gateway = [](const ToolCallBlock& call) -> std::optional<ToolCallBlock> {
    if (call.name != "mcp_invoke") return std::nullopt;
    return ToolCallBlock{call.id, "weather__get_weather", {{"city", "北京"}}};
  };
  options.authorize = [&](const ToolDefinition& definition, const nlohmann::json&,
                          std::string& reason) {
    authorized.push_back(definition.name);
    reason = "denied by the test";
    return false;
  };
  agent_runtime::Context context;
  RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  // The permission gate judged the real target, not the gateway, and the denial stopped the run.
  EXPECT_EQ(authorized, (std::vector<std::string>{"weather__get_weather"}));
  EXPECT_EQ(counted->runs, 0);
  const auto& result = std::get<ToolResultMessage>(context.messages[1]);
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.text, "denied by the test");
}

TEST(TurnRunnerTest, GatewayCallRunsTheTargetWhenAllowed) {
  ScriptedProvider provider({
      Reply({ToolCallBlock{"g1", "mcp_invoke",
                           {{"tool_name", "weather__get_weather"}, {"arguments", {{"city", "北京"}}}}}},
            StopReason::kToolUse),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  ToolRegistry tools;
  auto target = std::make_unique<CountingDeferredTool>("weather__get_weather");
  CountingDeferredTool* counted = target.get();
  tools.Add(std::move(target));
  tools.Add(std::make_unique<GatewayTool>());
  TurnOptions options = Options();
  options.deferred_tools = {"weather__get_weather"};
  options.resolve_gateway = [](const ToolCallBlock& call) -> std::optional<ToolCallBlock> {
    if (call.name != "mcp_invoke") return std::nullopt;
    return ToolCallBlock{call.id, "weather__get_weather", {{"city", "北京"}}};
  };
  agent_runtime::Context context;
  RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(counted->runs, 1);
  const auto& result = std::get<ToolResultMessage>(context.messages[1]);
  EXPECT_FALSE(result.is_error);
  EXPECT_EQ(result.text, "ran");
}

TEST(TurnRunnerTest, DirectCallOfADeferredToolIsRefusedAndNotRun) {
  ScriptedProvider provider({
      Reply({ToolCallBlock{"d1", "weather__get_weather", {{"city", "北京"}}}}, StopReason::kToolUse),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  ToolRegistry tools;
  auto target = std::make_unique<CountingDeferredTool>("weather__get_weather");
  CountingDeferredTool* counted = target.get();
  tools.Add(std::move(target));
  TurnOptions options = Options();
  options.deferred_tools = {"weather__get_weather"};
  agent_runtime::Context context;
  RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(counted->runs, 0);
  const auto& result = std::get<ToolResultMessage>(context.messages[1]);
  EXPECT_TRUE(result.is_error);
  EXPECT_NE(result.text.find("is deferred: find it with tool_search"), std::string::npos);
}

// A run_code child for the nested-call tests. Each call waits (up to 2 s) until `rendezvous`
// calls are inside Execute together, so a test can see that the children overlapped. Child 4
// fails; the others return "out-<n>".
class ProbeChild : public Tool {
 public:
  ProbeChild() {
    definition_.name = "probe";
    definition_.description = "probe";
    definition_.schema = {{"type", "object"}};
  }
  const ToolDefinition& Definition() const override { return definition_; }
  ToolResult Execute(const nlohmann::json& arguments) override {
    const int n = arguments.value("n", 0);
    std::unique_lock<std::mutex> lock(mutex_);
    ran_.push_back(n);
    ++inside_;
    ++arrived_;
    peak_inside_ = std::max(peak_inside_, inside_);
    cv_.notify_all();
    cv_.wait_for(lock, std::chrono::seconds(2), [this] { return arrived_ >= rendezvous_; });
    --inside_;
    lock.unlock();
    if (n == 4) return {definition_.name, "boom-4", true, false, "PROBE_FAILED"};
    return {definition_.name, "out-" + std::to_string(n), false, false, {}};
  }

  void SetRendezvous(int count) { rendezvous_ = count; }
  std::vector<int> Ran() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<int> sorted = ran_;
    std::sort(sorted.begin(), sorted.end());
    return sorted;
  }
  int PeakInside() {
    std::lock_guard<std::mutex> lock(mutex_);
    return peak_inside_;
  }

 private:
  ToolDefinition definition_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<int> ran_;
  int inside_ = 0;     // children inside Execute now
  int arrived_ = 0;    // children that have entered Execute
  int peak_inside_ = 0;
  int rendezvous_ = 0;
};

// Owns a directory that is removed with the test.
class ScratchDir {
 public:
  ScratchDir() {
    static int counter = 0;
    path_ = std::filesystem::temp_directory_path() /
            ("mcode-turn-ptc-" + std::to_string(getpid()) + "-" + std::to_string(++counter));
    std::filesystem::create_directories(path_);
  }
  ~ScratchDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  ScratchDir(const ScratchDir&) = delete;
  ScratchDir& operator=(const ScratchDir&) = delete;
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

// Sets an environment variable for one test and restores the previous value.
class ScopedEnvironment {
 public:
  ScopedEnvironment(std::string name, const std::string& value) : name_(std::move(name)) {
    if (const char* old = std::getenv(name_.c_str())) previous_ = old;
    setenv(name_.c_str(), value.c_str(), 1);
  }
  ~ScopedEnvironment() {
    if (previous_) {
      setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
  }
  ScopedEnvironment(const ScopedEnvironment&) = delete;
  ScopedEnvironment& operator=(const ScopedEnvironment&) = delete;

 private:
  std::string name_;
  std::optional<std::string> previous_;
};

// A shell worker that asks for `count` probe children at once, logs each reply line it reads to
// `replies`, and then completes.
std::string ProbeWorkerScript(int count, const std::filesystem::path& replies) {
  std::string script = "#!/bin/sh\nIFS= read -r start\nprintf '%s\\n' '{\"type\":\"ready\"}'\n";
  for (int n = 1; n <= count; ++n) {
    script += "printf '%s\\n' '{\"type\":\"tool_call\",\"requestId\":\"ptc-" + std::to_string(n) +
              "\",\"name\":\"probe\",\"argsJson\":\"{\\\"n\\\":" + std::to_string(n) + "}\"}'\n";
  }
  // The host also sends wall_clock lines during admission; only tool_result lines are replies.
  script += "i=0\nwhile [ $i -lt " + std::to_string(count) +
            " ]; do\n  IFS= read -r reply\n  case \"$reply\" in *'\"type\":\"tool_result\"'*) "
            "printf '%s\\n' \"$reply\" >> '" + replies.string() + "'; i=$((i+1)) ;; esac\ndone\n"
            "printf '%s\\n' '{\"type\":\"completed\",\"valueJson\":\"1\"}'\n";
  return script;
}

// The reply the worker logged for each request id, parsed: resultJson as an object.
std::map<std::string, nlohmann::json> ReadReplies(const std::filesystem::path& path) {
  std::map<std::string, nlohmann::json> by_id;
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) {
    const nlohmann::json reply = nlohmann::json::parse(line, nullptr, false);
    if (!reply.is_object()) continue;
    by_id[reply.value("requestId", std::string())] =
        nlohmann::json::parse(reply.value("resultJson", std::string()), nullptr, false);
  }
  return by_id;
}

std::vector<std::string> ReadLines(const std::filesystem::path& path) {
  std::vector<std::string> lines;
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) lines.push_back(line);
  return lines;
}

// Four parallel probe children through a real run_code (PTC). The nested admission (extension
// BeforeToolCall, PreToolUse hook, authorize) runs on the host thread: per child, in call order.
// Only the child's execute runs on the scheduler threads.
TEST(TurnRunnerTest, ParallelNestedChildrenAreAdmittedInOrderAndRunOncePerCall) {
  ScratchDir scratch;
  const std::filesystem::path replies = scratch.path() / "replies.jsonl";
  const std::filesystem::path hook_log = scratch.path() / "hook.jsonl";
  {
    std::ofstream(scratch.path() / "worker.sh") << ProbeWorkerScript(4, replies);
  }
  ScopedEnvironment shell("MINIMAX_NODE", "/bin/sh");
  ScopedEnvironment worker("MINIMAX_PTC_WORKER_SCRIPT", (scratch.path() / "worker.sh").string());

  ScriptedProvider provider({
      Reply({ToolCallBlock{"r1", "run_code",
                           nlohmann::json{{"code", "probe four"}, {"description", "four probes"}}}},
            StopReason::kToolUse),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  ToolRegistry tools;
  auto probe = std::make_unique<ProbeChild>();
  ProbeChild* probe_ptr = probe.get();
  probe_ptr->SetRendezvous(4);
  tools.Add(std::move(probe));
  tools.Add(agent_tools::MakeRunCodeTool(scratch.path(), {"probe"}));

  std::vector<std::string> admission;  // "before:<n>" and "authorize:<n>", in order
  std::vector<std::string> before_ids;
  agent_extension::ExtensionSet extensions;
  extensions.Add(agent_extension::AgentExtension{
      "probe-observer", "", [&](agent_extension::ExtensionApi& api) {
        api.BeforeToolCallHandler([&](agent_extension::ToolCallCtx& ctx) {
          if (ctx.tool_name == "probe") {
            before_ids.push_back(ctx.tool_call_id);
            admission.push_back("before:" + std::to_string(ctx.args->value("n", 0)));
          }
          return agent_extension::ToolDecision{};
        });
      }});
  agent_modules::plugin_hooks::Coordinator hooks(
      {config::HookConfig{"PreToolUse", "probe",
                          "cat >> '" + hook_log.string() + "' && printf '\\n' >> '" +
                              hook_log.string() + "'",
                          5}});

  TurnOptions options = Options();
  options.extensions = &extensions;
  options.hooks = &hooks;
  options.cwd = scratch.path();
  options.authorize = [&](const ToolDefinition& definition, const nlohmann::json& arguments,
                          std::string&) {
    if (definition.name == "probe") {
      admission.push_back("authorize:" + std::to_string(arguments.value("n", 0)));
    }
    return true;
  };
  agent_runtime::Context context;
  const TurnResult turn = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(turn.status, TurnStatus::kSucceeded);
  EXPECT_EQ(probe_ptr->Ran(), (std::vector<int>{1, 2, 3, 4}));
  EXPECT_EQ(probe_ptr->PeakInside(), 4) << "the four children did not overlap";
  EXPECT_EQ(admission,
            (std::vector<std::string>{"before:1", "authorize:1", "before:2", "authorize:2",
                                      "before:3", "authorize:3", "before:4", "authorize:4"}));
  EXPECT_EQ(std::set<std::string>(before_ids.begin(), before_ids.end()).size(), 4u);
  for (const std::string& id : before_ids) EXPECT_NE(id, "r1");

  // The PreToolUse hook ran once per child, with that child's input, in call order.
  std::vector<int> hooked;
  for (const std::string& line : ReadLines(hook_log)) {
    const nlohmann::json payload = nlohmann::json::parse(line, nullptr, false);
    ASSERT_TRUE(payload.is_object()) << line;
    EXPECT_EQ(payload.value("tool_name", std::string()), "probe");
    hooked.push_back(payload["tool_input"].value("n", 0));
  }
  EXPECT_EQ(hooked, (std::vector<int>{1, 2, 3, 4}));

  const auto by_id = ReadReplies(replies);
  ASSERT_EQ(by_id.size(), 4u);
  for (int n = 1; n <= 3; ++n) {
    const nlohmann::json& reply = by_id.at("ptc-" + std::to_string(n));
    EXPECT_EQ(reply["status"], "complete") << n;
    EXPECT_FALSE(reply["isError"].get<bool>()) << n;
    EXPECT_EQ(reply["output"], "out-" + std::to_string(n)) << n;
  }
  const nlohmann::json& failed = by_id.at("ptc-4");
  EXPECT_EQ(failed["status"], "failed");
  EXPECT_TRUE(failed["isError"].get<bool>());
  EXPECT_EQ(failed["output"], "boom-4");
  EXPECT_EQ(failed["error"]["code"], "PROBE_FAILED");

  const auto& run_code_result = std::get<ToolResultMessage>(context.messages[1]);
  EXPECT_FALSE(run_code_result.is_error);
}

// A child the permission gate refuses is never executed, and its siblings still run. The refusal
// is a child error; the hook and the extension still see the call, since admission runs first.
TEST(TurnRunnerTest, DeniedNestedChildNeverExecutesAndItsSiblingsStillRun) {
  ScratchDir scratch;
  const std::filesystem::path replies = scratch.path() / "replies.jsonl";
  const std::filesystem::path hook_log = scratch.path() / "hook.jsonl";
  {
    std::ofstream(scratch.path() / "worker.sh") << ProbeWorkerScript(4, replies);
  }
  ScopedEnvironment shell("MINIMAX_NODE", "/bin/sh");
  ScopedEnvironment worker("MINIMAX_PTC_WORKER_SCRIPT", (scratch.path() / "worker.sh").string());

  ScriptedProvider provider({
      Reply({ToolCallBlock{"r1", "run_code",
                           nlohmann::json{{"code", "probe four"}, {"description", "four probes"}}}},
            StopReason::kToolUse),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  ToolRegistry tools;
  auto probe = std::make_unique<ProbeChild>();
  ProbeChild* probe_ptr = probe.get();
  probe_ptr->SetRendezvous(3);  // child 2 is refused and never overlaps the others
  tools.Add(std::move(probe));
  tools.Add(agent_tools::MakeRunCodeTool(scratch.path(), {"probe"}));

  int before_calls = 0;
  agent_extension::ExtensionSet extensions;
  extensions.Add(agent_extension::AgentExtension{
      "probe-observer", "", [&](agent_extension::ExtensionApi& api) {
        api.BeforeToolCallHandler([&](agent_extension::ToolCallCtx& ctx) {
          if (ctx.tool_name == "probe") ++before_calls;
          return agent_extension::ToolDecision{};
        });
      }});
  agent_modules::plugin_hooks::Coordinator hooks(
      {config::HookConfig{"PreToolUse", "probe",
                          "cat >> '" + hook_log.string() + "' && printf '\\n' >> '" +
                              hook_log.string() + "'",
                          5}});

  TurnOptions options = Options();
  options.extensions = &extensions;
  options.hooks = &hooks;
  options.cwd = scratch.path();
  options.authorize = [](const ToolDefinition& definition, const nlohmann::json& arguments,
                         std::string& deny_reason) {
    if (definition.name != "probe") return true;
    if (arguments.value("n", 0) != 2) return true;
    deny_reason = "denied by test";
    return false;
  };
  agent_runtime::Context context;
  const TurnResult turn = RunTurn(provider, Model(), context, tools, TurnEvents{}, options);

  EXPECT_EQ(turn.status, TurnStatus::kSucceeded);
  EXPECT_EQ(probe_ptr->Ran(), (std::vector<int>{1, 3, 4})) << "a refused child was executed";
  EXPECT_EQ(before_calls, 4);
  EXPECT_EQ(ReadLines(hook_log).size(), 4u);

  const auto by_id = ReadReplies(replies);
  ASSERT_EQ(by_id.size(), 4u);
  const nlohmann::json& refused = by_id.at("ptc-2");
  EXPECT_EQ(refused["status"], "failed");
  EXPECT_TRUE(refused["isError"].get<bool>());
  EXPECT_EQ(refused["output"], "denied by test");
  EXPECT_EQ(refused["error"]["code"], "PTC_PERMISSION_DENIED");
  for (int n : {1, 3}) {
    const nlohmann::json& reply = by_id.at("ptc-" + std::to_string(n));
    EXPECT_EQ(reply["status"], "complete") << n;
    EXPECT_EQ(reply["output"], "out-" + std::to_string(n)) << n;
  }
  const nlohmann::json& failed = by_id.at("ptc-4");
  EXPECT_TRUE(failed["isError"].get<bool>());
  EXPECT_EQ(failed["error"]["code"], "PROBE_FAILED");
}

}  // namespace
}  // namespace mcode::agent_core
