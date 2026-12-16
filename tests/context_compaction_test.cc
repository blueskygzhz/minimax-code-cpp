#include <stdexcept>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "agent-modules/context-manager/checkpoint_protocol.h"
#include "agent-modules/context-manager/compaction.h"
#include "agent-modules/context-manager/history_reduction.h"
#include "agent-modules/context-manager/provider_budget.h"
#include "agent-modules/context-manager/summarizer.h"
#include "agent-modules/context-manager/token_estimator.h"

namespace mcode::agent_modules::context_manager {

namespace {

agent_runtime::Message User(const std::string& text) {
  return agent_runtime::UserMessage{text, 1};
}

agent_runtime::Message Assistant(const std::string& text) {
  agent_runtime::AssistantMessage message;
  message.content.push_back(agent_runtime::TextBlock{text});
  return message;
}

agent_runtime::Message ToolCall(const std::string& id, const std::string& name) {
  agent_runtime::AssistantMessage message;
  message.content.push_back(agent_runtime::ToolCallBlock{id, name, nlohmann::json::object()});
  return message;
}

agent_runtime::Message ToolResult(const std::string& id, const std::string& name,
                                  const std::string& text) {
  agent_runtime::ToolResultMessage result;
  result.tool_call_id = id;
  result.tool_name = name;
  result.text = text;
  return result;
}

Settings TestSettings() {
  Settings settings = Defaults();
  settings.min_messages_to_compact = 2;
  return settings;
}

}  // namespace

TEST(CompactionTest, CheckpointSummarizesAndReplacesThePrefix) {
  // A long history so the summary actually shrinks the transcript.
  std::vector<agent_runtime::Message> messages;
  for (int i = 0; i < 12; ++i) {
    messages.push_back(User(std::string(400, 'u')));
    messages.push_back(Assistant(std::string(400, 'a')));
  }
  Settings settings = TestSettings();
  int calls = 0;
  const CheckpointDecision decision =
      Checkpoint(messages, 200000, 100, "test-model", settings,
                 [&calls](const std::vector<agent_runtime::Message>& history, std::int64_t) {
                   ++calls;
                   EXPECT_EQ(history.size(), 24u);  // the whole history, no kept tail
                   CheckpointGeneration generation;
                   generation.text = "summary body";
                   return generation;
                 },
                 true);
  EXPECT_EQ(decision.kind, CheckpointDecision::Kind::kReplaceMessages);
  EXPECT_EQ(calls, 1);
  // The checkpoint replaces the whole history with one summary message.
  ASSERT_EQ(decision.messages.size(), 1u);
  const auto* head = std::get_if<agent_runtime::UserMessage>(&decision.messages.front());
  ASSERT_NE(head, nullptr);
  EXPECT_NE(head->text.find("<summary>\nsummary body"), std::string::npos);
  EXPECT_NE(head->text.find("<mavis-context-appendix version=\"6\">"), std::string::npos);
  EXPECT_LE(decision.tokens_after, decision.tokens_before);
}

TEST(CompactionTest, SummaryFailureLeavesTheHistoryAlone) {
  std::vector<agent_runtime::Message> messages{User("a"), Assistant("b"), User("c"),
                                               Assistant("d")};
  const CheckpointDecision decision =
      Checkpoint(messages, 200000, 100, "test-model", TestSettings(),
                 [](const std::vector<agent_runtime::Message>&, std::int64_t) -> CheckpointGeneration {
                   throw std::runtime_error("provider down");
                 },
                 true);
  EXPECT_EQ(decision.kind, CheckpointDecision::Kind::kContinue);
  EXPECT_EQ(decision.reason, "context_manager_summary_failed");
}

TEST(CompactionTest, RecoveryCompactsEvenUnderTheTrigger) {
  std::vector<agent_runtime::Message> messages{User("a"), Assistant("b"), User("c"),
                                               Assistant("d")};
  auto summarize = [](const std::vector<agent_runtime::Message>&, std::int64_t) {
    CheckpointGeneration generation;
    generation.text = "s";
    return generation;
  };
  const CheckpointDecision quiet =
      Checkpoint(messages, 1'000'000, 100, "test-model", TestSettings(), summarize, false);
  EXPECT_EQ(quiet.kind, CheckpointDecision::Kind::kContinue);
  EXPECT_EQ(quiet.reason, "context_manager_below_threshold");

  const CheckpointDecision forced =
      Checkpoint(messages, 1'000'000, 100, "test-model", TestSettings(), summarize, true);
  EXPECT_EQ(forced.kind, CheckpointDecision::Kind::kReplaceMessages);
}

TEST(CompactionTest, DisabledAndTooShortSkip) {
  std::vector<agent_runtime::Message> messages{User("a"), Assistant("b")};
  Settings disabled = TestSettings();
  disabled.enabled = false;
  EXPECT_EQ(Checkpoint(messages, 1000, 100, "m", disabled, {}, false).reason,
            "context_manager_disabled");

  Settings strict = Defaults();
  strict.min_messages_to_compact = 10;
  EXPECT_EQ(Checkpoint(messages, 1000, 100, "m", strict, {}, false).reason,
            "context_manager_not_enough_messages");
}

TEST(EstimatorTest, UsageAnchorsThePrefixAndTrailingMessagesAreEstimated) {
  agent_runtime::Context context;
  context.messages.push_back(User("hello"));
  agent_runtime::AssistantMessage assistant;
  assistant.content.push_back(agent_runtime::TextBlock{"answer"});
  assistant.usage.total_tokens = 1000;
  context.messages.push_back(assistant);
  context.messages.push_back(User("next turn"));

  const Estimate estimate = EstimateContext(context);
  EXPECT_EQ(estimate.usage_tokens, 1000);
  EXPECT_EQ(estimate.last_usage_index, 1);
  EXPECT_GT(estimate.trailing_tokens, 0);
  EXPECT_EQ(estimate.tokens, 1000 + estimate.trailing_tokens);
}

TEST(EstimatorTest, StructuralOverheadIsChargedPerMessage) {
  // Each message adds four structural tokens on top of its text.
  EXPECT_EQ(EstimateMessageTokens(User("hi")), EstimateTextTokens("hi") + 4);
}

namespace {

agent_runtime::ModelConfig Model(agent_runtime::Api api, const std::string& effort) {
  agent_runtime::ModelConfig model;
  model.id = "test-model";
  model.api = api;
  model.effort = effort;
  return model;
}

}  // namespace

TEST(DynamicBudgetTest, PiThinkingBudgetsMatchTheReference) {
  // dynamic-max-tokens.ts PI_DEFAULT_THINKING_BUDGETS.
  EXPECT_EQ(PiDefaultThinkingBudget("minimal"), 1024);
  EXPECT_EQ(PiDefaultThinkingBudget("low"), 2048);
  EXPECT_EQ(PiDefaultThinkingBudget("medium"), 8192);
  EXPECT_EQ(PiDefaultThinkingBudget("high"), 16384);
  EXPECT_EQ(PiDefaultThinkingBudget("xhigh"), 0);
}

TEST(DynamicBudgetTest, RoomForTheConfiguredOutputKeepsIt) {
  agent_runtime::Context context;
  context.messages.push_back(User("short"));
  const CallBudget budget = ResolveCallBudget(context, Model(agent_runtime::Api::kOpenAICompletions, "medium"),
                                              128000, 8192, Defaults());
  EXPECT_EQ(budget.max_tokens, 8192);
  EXPECT_FALSE(budget.disable_reasoning);
}

// About 100k tokens of ordinary text (one token per " word").
agent_runtime::Context LargeContext(std::int64_t* tokens) {
  std::string text;
  for (int i = 0; i < 100000; ++i) text += " word";
  agent_runtime::Context context;
  context.messages.push_back(User(text));
  *tokens = EstimateMessages(context.messages);
  return context;
}

TEST(DynamicBudgetTest, LargeInputShrinksTheOutputToTheWindowRemainder) {
  std::int64_t tokens = 0;
  const agent_runtime::Context context = LargeContext(&tokens);
  // 20000 tokens of room after the input and the safety margin.
  const std::int64_t window = tokens + 2048 + 20000;
  const CallBudget budget = ResolveCallBudget(
      context, Model(agent_runtime::Api::kOpenAICompletions, ""), window, 32768, Defaults());
  EXPECT_EQ(budget.max_tokens, 20000);
  EXPECT_FALSE(budget.disable_reasoning);
}

TEST(DynamicBudgetTest, FloorIsTheReserveButNeverBelowOneKilotoken) {
  agent_runtime::Context context;
  context.messages.push_back(User(std::string(4 * 100000, 'a')));
  // Remaining room is negative: the floor is min(configured, reserve) = 16384.
  const CallBudget floored = ResolveCallBudget(
      context, Model(agent_runtime::Api::kOpenAICompletions, ""), 90000, 32768, Defaults());
  EXPECT_EQ(floored.max_tokens, 16384);
  // A configured output below the floor is never raised above itself.
  const CallBudget small = ResolveCallBudget(
      context, Model(agent_runtime::Api::kOpenAICompletions, ""), 90000, 512, Defaults());
  EXPECT_EQ(small.max_tokens, 512);
}

TEST(DynamicBudgetTest, AnthropicReasoningReservesItsThinkingBudget) {
  std::int64_t tokens = 0;
  const agent_runtime::Context context = LargeContext(&tokens);
  const std::int64_t window = tokens + 2048 + 20000;  // 20000 tokens of room
  // The medium thinking budget (8192) comes out of the room.
  EXPECT_EQ(ResolveCallBudget(context, Model(agent_runtime::Api::kAnthropicMessages, "medium"),
                              window, 32768, Defaults())
                .max_tokens,
            20000 - 8192);
  // "max" is the high level (16384).
  EXPECT_EQ(ResolveCallBudget(context, Model(agent_runtime::Api::kAnthropicMessages, "max"),
                              window, 32768, Defaults())
                .max_tokens,
            20000 - 16384);
  // The 1024 floor applies after the thinking budget is subtracted.
  EXPECT_EQ(ResolveCallBudget(context, Model(agent_runtime::Api::kAnthropicMessages, "high"),
                              tokens + 2048 + 17000, 32768, Defaults())
                .max_tokens,
            1024);
  // Without a reasoning level, or on a non-Anthropic API, nothing is reserved.
  EXPECT_EQ(ResolveCallBudget(context, Model(agent_runtime::Api::kAnthropicMessages, ""), window,
                              32768, Defaults())
                .max_tokens,
            20000);
  EXPECT_EQ(ResolveCallBudget(context, Model(agent_runtime::Api::kOpenAICompletions, "high"),
                              window, 32768, Defaults())
                .max_tokens,
            20000);
}

TEST(DynamicBudgetTest, UnknownWindowKeepsTheConfiguredBudget) {
  agent_runtime::Context context;
  context.messages.push_back(User("hi"));
  const CallBudget budget = ResolveCallBudget(
      context, Model(agent_runtime::Api::kOpenAICompletions, ""), 0, 8192, Defaults());
  EXPECT_EQ(budget.max_tokens, 8192);
}

}  // namespace mcode::agent_modules::context_manager

namespace mcode::agent_modules::context_manager {
namespace {

const char* const kEightSections[] = {
    "## Goal\nShip the fix.\n", "## Constraints & Preferences\n- (none)\n",
    "## Completed Work\n- [x] reproduced\n", "## Current State\nTests red.\n",
    "## Blockers\n(none)\n", "## Key Decisions\n- **Scope**: tool only\n",
    "## Pending User Asks\n1. fix it\n", "## Critical Context & Relevant Files\n- a.cc\n"};

std::string JoinSections(const std::vector<std::string>& sections) {
  std::string text;
  for (const std::string& section : sections) text += section;
  return text;
}

std::vector<std::string> AllSections() {
  std::vector<std::string> sections;
  for (const char* section : kEightSections) sections.push_back(section);
  return sections;
}

CheckpointGeneration Generated(const std::string& text) {
  CheckpointGeneration generation;
  generation.text = text;
  generation.output_tokens = 10;
  return generation;
}

class ErrorThenTextProvider : public agent_runtime::Provider {
 public:
  agent_runtime::AssistantMessage Stream(const agent_runtime::ModelConfig& model,
                                         const agent_runtime::Context& context,
                                         const agent_runtime::StreamCallbacks&) override {
    requests.push_back({model.max_tokens, context});
    agent_runtime::AssistantMessage message;
    if (requests.size() == 1) {
      message.stop_reason = agent_runtime::StopReason::kError;
      message.error_message = "transient";
      return message;
    }
    message.stop_reason = agent_runtime::StopReason::kStop;
    message.content.push_back(agent_runtime::TextBlock{"checkpoint"});
    message.usage.output = 7;
    return message;
  }

  struct Request {
    std::int64_t max_tokens;
    agent_runtime::Context context;
  };
  std::vector<Request> requests;
};

}  // namespace

TEST(CheckpointProtocolTest, HeadingsAreTheEightProtocolSectionsInOrder) {
  const std::vector<std::string> expected = {
      "Goal", "Constraints & Preferences", "Completed Work", "Current State",
      "Blockers", "Key Decisions", "Pending User Asks", "Critical Context & Relevant Files"};
  EXPECT_EQ(CheckpointHeadings(), expected);
}

TEST(CheckpointProtocolTest, ExactSectionsAreAcceptedAndOtherTextIsASoftFallback) {
  CheckpointGeneration exact = Generated(JoinSections(AllSections()));
  EXPECT_EQ(ValidateCheckpointGeneration(exact, 1000).schema, CheckpointSchema::kExact);

  std::vector<std::string> missing = AllSections();
  missing.erase(missing.begin() + 2);
  EXPECT_EQ(ValidateCheckpointGeneration(Generated(JoinSections(missing)), 1000).schema,
            CheckpointSchema::kSoftFallback);

  std::vector<std::string> swapped = AllSections();
  std::swap(swapped[0], swapped[1]);
  EXPECT_EQ(ValidateCheckpointGeneration(Generated(JoinSections(swapped)), 1000).schema,
            CheckpointSchema::kSoftFallback);

  std::vector<std::string> empty_goal = AllSections();
  empty_goal[0] = "## Goal\n   \n";
  EXPECT_EQ(ValidateCheckpointGeneration(Generated(JoinSections(empty_goal)), 1000).schema,
            CheckpointSchema::kSoftFallback);

  // The text is trimmed before it is kept.
  const ValidCheckpoint trimmed =
      ValidateCheckpointGeneration(Generated("  plain notes \n"), 1000);
  EXPECT_EQ(trimmed.summary, "plain notes");
}

TEST(CheckpointProtocolTest, HardInvalidResponsesAreRefused) {
  CheckpointGeneration errored = Generated("x");
  errored.stop_reason = agent_runtime::StopReason::kError;
  EXPECT_THROW(ValidateCheckpointGeneration(errored, 1000), InvalidCheckpoint);

  CheckpointGeneration tool = Generated("x");
  tool.has_tool_call = true;
  EXPECT_THROW(ValidateCheckpointGeneration(tool, 1000), InvalidCheckpoint);

  EXPECT_THROW(ValidateCheckpointGeneration(Generated("x"), 5), InvalidCheckpoint);
  EXPECT_THROW(ValidateCheckpointGeneration(Generated(" \n "), 1000), InvalidCheckpoint);

  // A truncated checkpoint that still carries text is kept.
  CheckpointGeneration truncated = Generated("partial checkpoint");
  truncated.stop_reason = agent_runtime::StopReason::kLength;
  EXPECT_EQ(ValidateCheckpointGeneration(truncated, 1000).summary, "partial checkpoint");
}

TEST(CheckpointProtocolTest, OutputBudgetIsTheLargerOfReserveAndWindowShareCappedByTheModel) {
  // checkpointMaxOutputTokens: max(floor(4/5 * reserve), floor(window / 8)), capped.
  EXPECT_EQ(CheckpointMaxOutputTokens(16384, 32768, 128000), 16000);
  EXPECT_EQ(CheckpointMaxOutputTokens(16384, 32768, 0), 13107);
  EXPECT_EQ(CheckpointMaxOutputTokens(16384, 8000, 128000), 8000);
  EXPECT_EQ(CheckpointMaxOutputTokens(16384, 32768, 1000000), 32768);
}

TEST(CheckpointProtocolTest, OutputBudgetValidatesSafeIntegerInputsAndSupportsZero) {
  EXPECT_THROW(CheckpointMaxOutputTokens(-1, 100, 0), std::invalid_argument);
  EXPECT_THROW(CheckpointMaxOutputTokens(100, -1, 0), std::invalid_argument);

  EXPECT_EQ(CheckpointMaxOutputTokens(0, 0, 0), 0);
  EXPECT_EQ(CheckpointMaxOutputTokens(0, 100, 0), 0);
  EXPECT_EQ(CheckpointMaxOutputTokens(100, 0, 0), 0);

  constexpr std::int64_t kMaxSafeInteger = 9007199254740991LL;
  EXPECT_EQ(CheckpointMaxOutputTokens(kMaxSafeInteger, kMaxSafeInteger, 0),
            7205759403792792LL);
  EXPECT_THROW(CheckpointMaxOutputTokens(kMaxSafeInteger + 1, kMaxSafeInteger, 0),
               std::invalid_argument);
  EXPECT_THROW(CheckpointMaxOutputTokens(kMaxSafeInteger, kMaxSafeInteger + 1, 0),
               std::invalid_argument);
}

TEST(CheckpointProtocolTest, RequestCarriesTheProtocolAndTheControlMessageWithoutTools) {
  std::vector<agent_runtime::Message> history{User("first"), Assistant("answer")};
  const agent_runtime::Context request = BuildCheckpointRequest(history);
  EXPECT_NE(request.system_prompt.find("You are creating a loss-aware checkpoint"),
            std::string::npos);
  EXPECT_TRUE(request.tools.empty());
  ASSERT_EQ(request.messages.size(), 3u);
  const auto* control = std::get_if<agent_runtime::UserMessage>(&request.messages.back());
  ASSERT_NE(control, nullptr);
  EXPECT_EQ(control->text.rfind("Checkpoint control: summarize the preceding conversation now.", 0),
            0u);
}

TEST(CheckpointProtocolTest, AppendixRoundTripsTheRecentQueries) {
  const std::string empty = AppendCompactionState("body", {});
  EXPECT_NE(empty.find("<mavis-context-appendix version=\"6\">\n## Recent user queries\n_None_"),
            std::string::npos);
  EXPECT_TRUE(ParseRecentUserQueries(empty).empty());

  const std::vector<RecentUserQuery> queries{{"quote \" and\nnewline", 1234}, {"second", 5}};
  const std::string text = AppendCompactionState("body", queries);
  EXPECT_NE(text.find("### Query\n- Text: \"quote \\\" and\\nnewline\"\n- Timestamp ms: 1234"),
            std::string::npos);
  const std::vector<RecentUserQuery> parsed = ParseRecentUserQueries(text);
  ASSERT_EQ(parsed.size(), 2u);
  EXPECT_EQ(parsed[0].text, "quote \" and\nnewline");
  EXPECT_EQ(parsed[0].timestamp_ms, 1234);
  EXPECT_EQ(parsed[1].text, "second");
}

TEST(CheckpointProtocolTest, RecentQueriesAreKeptAcrossCheckpointsAndNoteIsAddedOnlyWhenPresent) {
  std::vector<agent_runtime::Message> messages;
  for (int i = 0; i < 6; ++i) {
    messages.push_back(User("query " + std::to_string(i)));
    messages.push_back(Assistant(std::string(400, 'a')));
  }
  messages.push_back(User("/compact"));
  messages.push_back(User("<system-reminder>not a query</system-reminder>"));
  Settings settings = TestSettings();
  const SummaryGenerator summarize = [](const std::vector<agent_runtime::Message>&,
                                        std::int64_t) { return Generated(JoinSections(AllSections())); };
  const CheckpointDecision first =
      Checkpoint(messages, 200000, 100, "test-model", settings, summarize, true);
  ASSERT_EQ(first.kind, CheckpointDecision::Kind::kReplaceMessages) << first.reason;
  EXPECT_EQ(first.schema, CheckpointSchema::kExact);
  const auto* summary = std::get_if<agent_runtime::UserMessage>(&first.messages.front());
  ASSERT_NE(summary, nullptr);
  // Only the last two genuine queries; /compact and reminders are not queries.
  EXPECT_EQ(ParseRecentUserQueries(summary->text).size(), 2u);
  EXPECT_NE(summary->text.find("query 5"), std::string::npos);
  EXPECT_EQ(summary->text.find("/compact"), std::string::npos);
  EXPECT_NE(summary->text.find(RecentQueryPrecedenceNote()), std::string::npos);

  // The next checkpoint inherits the recorded queries and adds the new one.
  std::vector<agent_runtime::Message> next{first.messages.front(), User("query 9"),
                                           Assistant(std::string(400, 'b'))};
  for (int i = 0; i < 3; ++i) next.push_back(Assistant(std::string(400, 'c')));
  const CheckpointDecision second =
      Checkpoint(next, 200000, 100, "test-model", settings, summarize, true);
  ASSERT_EQ(second.kind, CheckpointDecision::Kind::kReplaceMessages);
  const auto* again = std::get_if<agent_runtime::UserMessage>(&second.messages.front());
  ASSERT_NE(again, nullptr);
  const std::vector<RecentUserQuery> carried = ParseRecentUserQueries(again->text);
  ASSERT_EQ(carried.size(), 2u);
  EXPECT_EQ(carried[0].text, "query 5");
  EXPECT_EQ(carried[1].text, "query 9");

  // No genuine query: the appendix says none and the note is absent.
  std::vector<agent_runtime::Message> quiet{Assistant("a"), Assistant(std::string(400, 'a')),
                                            Assistant(std::string(400, 'a'))};
  const CheckpointDecision none =
      Checkpoint(quiet, 200000, 100, "test-model", settings, summarize, true);
  const auto* bare = std::get_if<agent_runtime::UserMessage>(&none.messages.front());
  ASSERT_NE(bare, nullptr);
  EXPECT_NE(bare->text.find("_None_"), std::string::npos);
  EXPECT_EQ(bare->text.find(RecentQueryPrecedenceNote()), std::string::npos);
}

TEST(CheckpointProtocolTest, InvalidResponseFailsOpenWithAReason) {
  std::vector<agent_runtime::Message> messages{User("a"), Assistant("b"), User("c"),
                                               Assistant("d")};
  const CheckpointDecision decision = Checkpoint(
      messages, 200000, 100, "test-model", TestSettings(),
      [](const std::vector<agent_runtime::Message>&, std::int64_t) {
        CheckpointGeneration generation = Generated("x");
        generation.has_tool_call = true;
        return generation;
      },
      true);
  EXPECT_EQ(decision.kind, CheckpointDecision::Kind::kContinue);
  EXPECT_EQ(decision.reason, "context_manager_summary_invalid");
}

TEST(SummarizerTest, CheckpointRequestRetriesAnErrorOnceThenSucceeds) {
  ErrorThenTextProvider provider;
  agent_runtime::ModelConfig model;
  model.id = "test-model";
  const CheckpointGeneration generation =
      GenerateCheckpoint(provider, model, {User("hello")}, 4321);
  ASSERT_EQ(provider.requests.size(), 2u);
  EXPECT_EQ(provider.requests.front().max_tokens, 4321);
  EXPECT_TRUE(provider.requests.front().context.tools.empty());
  EXPECT_EQ(generation.text, "checkpoint");
  EXPECT_EQ(generation.output_tokens, 7);
  EXPECT_EQ(generation.stop_reason, agent_runtime::StopReason::kStop);
}

}  // namespace mcode::agent_modules::context_manager

namespace mcode::agent_modules::context_manager {
namespace {

// Tokens of a checkpoint request for `history`, as the ladder's fits() measures them.
std::int64_t RequestTokens(const std::vector<agent_runtime::Message>& history) {
  const agent_runtime::Context request = BuildCheckpointRequest(history);
  return EstimateTextTokens(request.system_prompt) + EstimateMessages(request.messages);
}

}  // namespace

TEST(CheckpointLadderTest, HallClearsToolResultsWhenTheWholeHistoryDoesNotFit) {
  const std::string big(6000, 'x');
  const std::vector<agent_runtime::Message> messages{
      User("look at the file"), ToolCall("c1", "read"), ToolResult("c1", "read", big),
      Assistant("it says x"), User("summarize that"), Assistant("done")};
  const std::vector<agent_runtime::Message> hall =
      BuildAllToolResultsCandidate(messages).messages;
  ASSERT_LT(RequestTokens(hall) + 10, RequestTokens(messages));
  // The input limit admits the cleared history only.
  const std::int64_t window = 16384 + RequestTokens(hall) + 5;
  std::vector<std::size_t> sizes;
  std::string seen_tool_text;
  const CheckpointDecision decision = Checkpoint(
      messages, window, 100, "test-model", TestSettings(),
      [&](const std::vector<agent_runtime::Message>& history, std::int64_t) {
        sizes.push_back(history.size());
        for (const agent_runtime::Message& message : history) {
          if (const auto* result = std::get_if<agent_runtime::ToolResultMessage>(&message)) {
            seen_tool_text = result->text;
          }
        }
        return Generated(JoinSections(AllSections()));
      },
      true);
  ASSERT_EQ(decision.kind, CheckpointDecision::Kind::kReplaceMessages) << decision.reason;
  ASSERT_EQ(sizes.size(), 1u);
  EXPECT_EQ(sizes.front(), messages.size());
  EXPECT_EQ(seen_tool_text, kToolResultRemovedText);
}

TEST(CheckpointLadderTest, HminSendsOnlyTheLatestQueryWhenNothingElseFits) {
  const std::vector<agent_runtime::Message> messages{
      User("first query"), Assistant(std::string(3000, 'a')), User("latest query")};
  const std::vector<agent_runtime::Message> minimal{User("latest query")};
  const std::int64_t window = 16384 + RequestTokens(minimal) + 2;
  std::vector<std::vector<agent_runtime::Message>> candidates;
  const CheckpointDecision decision = Checkpoint(
      messages, window, 100, "test-model", TestSettings(),
      [&](const std::vector<agent_runtime::Message>& history, std::int64_t) {
        candidates.push_back(history);
        return Generated(JoinSections(AllSections()));
      },
      true);
  ASSERT_EQ(decision.kind, CheckpointDecision::Kind::kReplaceMessages) << decision.reason;
  ASSERT_EQ(candidates.size(), 1u);
  ASSERT_EQ(candidates.front().size(), 1u);
  const auto* query = std::get_if<agent_runtime::UserMessage>(&candidates.front().front());
  ASSERT_NE(query, nullptr);
  EXPECT_EQ(query->text, "latest query");
}

TEST(CheckpointLadderTest, AnOverflowRejectionMovesToTheNextCandidate) {
  const std::vector<agent_runtime::Message> messages{
      User("q1"), Assistant(std::string(400, 'a')), User("q2"), Assistant(std::string(400, 'b'))};
  int calls = 0;
  std::size_t second_size = 0;
  const CheckpointDecision decision = Checkpoint(
      messages, 200000, 100, "test-model", TestSettings(),
      [&](const std::vector<agent_runtime::Message>& history, std::int64_t) {
        ++calls;
        if (calls == 1) {
          CheckpointGeneration rejected = Generated("");
          rejected.stop_reason = agent_runtime::StopReason::kError;
          rejected.error_message = "Request too large: context length exceeded";
          return rejected;
        }
        second_size = history.size();
        return Generated(JoinSections(AllSections()));
      },
      true);
  EXPECT_EQ(decision.kind, CheckpointDecision::Kind::kReplaceMessages) << decision.reason;
  EXPECT_EQ(calls, 2);
  // The second candidate deleted one closure from the middle of the history.
  EXPECT_EQ(second_size, 3u);
}

TEST(CheckpointLadderTest, AProviderFailureIsNotAnOverflowAndFailsOpen) {
  const std::vector<agent_runtime::Message> messages{User("a"), Assistant("b"), User("c"),
                                                     Assistant("d")};
  int calls = 0;
  const CheckpointDecision decision = Checkpoint(
      messages, 200000, 100, "test-model", TestSettings(),
      [&](const std::vector<agent_runtime::Message>&, std::int64_t) {
        ++calls;
        CheckpointGeneration failed = Generated("");
        failed.stop_reason = agent_runtime::StopReason::kError;
        failed.error_message = "upstream 500";
        return failed;
      },
      true);
  EXPECT_EQ(decision.kind, CheckpointDecision::Kind::kContinue);
  EXPECT_EQ(decision.reason, "context_manager_summary_failed");
  EXPECT_EQ(calls, 1);
}

}  // namespace mcode::agent_modules::context_manager
