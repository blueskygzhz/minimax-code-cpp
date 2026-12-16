#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include "agent-extension/api.h"
#include "agent-extension/context_manager.h"
#include "agent-modules/context-manager/compaction.h"
#include "agent-modules/context-manager/token_estimator.h"
#include "agent-modules/segment-compaction/budget.h"
#include "agent-modules/segment-compaction/coordinator.h"
#include "agent-modules/segment-compaction/protocol.h"
#include "agent-modules/segment-compaction/rebuild.h"
#include "agent-runtime/provider.h"
#include "agent-runtime/types.h"

namespace mcode::agent_modules::segment_compaction {
namespace {

namespace ar = agent_runtime;

// The reference's control text for a fixed input (tables/gen_segment_texts.js).
#include "agent-modules/segment-compaction/tables/segment_texts.inc"

struct BudgetRow {
  std::int64_t window;
  std::int64_t max_output;
  std::int64_t system;
  std::int64_t effective_window;
  std::int64_t soft_line;
  std::int64_t rebuild_budget;
  std::int64_t growth;
  std::int64_t summary;
  std::int64_t recent_turns;
  std::int64_t user_words;
  std::int64_t ledger;
  std::int64_t spaces;
  std::int64_t status;
  std::int64_t hard_line;
  std::int64_t provider_input_limit;
};

// Generated from the reference budget modules (tests/gen_segment_budget_fixture.js).
const BudgetRow kBudgetRows[] = {
#include "segment_budget_fixture.inc"
};

const char kSystemPrompt[] = "system prompt of the segment test";

ar::Message User(const std::string& text, std::int64_t timestamp = 1) {
  return ar::UserMessage{text, timestamp};
}

ar::AssistantMessage Failed(int status, const std::string& text) {
  ar::AssistantMessage message;
  message.stop_reason = ar::StopReason::kError;
  message.error_message = text;
  message.http_status = status;
  return message;
}

ar::Message Reply(const std::string& text) {
  ar::AssistantMessage message;
  message.content.push_back(ar::TextBlock{text});
  return message;
}

ar::AssistantMessage Answer(const std::string& text) {
  ar::AssistantMessage message;
  message.content.push_back(ar::TextBlock{text});
  message.stop_reason = ar::StopReason::kStop;
  return message;
}

// A well-formed checkpoint answer: five sections, an empty ledger and an empty media block.
std::string ValidAnswer() {
  return "## 目标与当前话题\n测试目标\n\n## 进行中的事与下一步\n（无）\n\n## 刚完成的事\n（无）\n\n"
         "## 等待中的事\n（无）\n\n## 检索线索\n（无）\n\n<ledger_delta>\n</ledger_delta>\n"
         "<media_descriptions>\n</media_descriptions>";
}

// A user text whose estimated message tokens are the largest not above `target`.
std::string TextOfTokens(std::int64_t target) {
  const std::string unit = "lorem ipsum dolor sit amet ";
  std::int64_t low = 0;
  std::int64_t high = target + 1;
  while (low < high) {
    const std::int64_t mid = (low + high + 1) / 2;
    std::string text;
    text.reserve(static_cast<std::size_t>(mid) * unit.size());
    for (std::int64_t i = 0; i < mid; ++i) text += unit;
    if (context_manager::EstimateMessageTokens(User(text)) <= target) {
      low = mid;
    } else {
      high = mid - 1;
    }
  }
  std::string text;
  for (std::int64_t i = 0; i < low; ++i) text += unit;
  return text;
}

// The provider double: each request is answered by the responder; requests are recorded.
class FakeProvider : public ar::Provider {
 public:
  using Responder = std::function<ar::AssistantMessage(int call, const ar::Context& context,
                                                      const ar::StreamCallbacks& callbacks)>;

  explicit FakeProvider(Responder responder) : responder_(std::move(responder)) {}

  ar::AssistantMessage Stream(const ar::ModelConfig& model, const ar::Context& context,
                              const ar::StreamCallbacks& callbacks) override {
    const int call = ++calls_;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      models_.push_back(model);
      requests_.push_back(context);
    }
    return responder_(call, context, callbacks);
  }

  int calls() const { return calls_.load(); }

  std::vector<ar::Context> requests() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_;
  }

  std::vector<ar::ModelConfig> models() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return models_;
  }

 private:
  Responder responder_;
  std::atomic<int> calls_{0};
  mutable std::mutex mutex_;
  std::vector<ar::Context> requests_;
  std::vector<ar::ModelConfig> models_;
};

FakeProvider::Responder AlwaysAnswer(std::string text) {
  return [text](int, const ar::Context&, const ar::StreamCallbacks&) {
    return Answer(text);
  };
}

// One coordinator, one provider and a clock the test moves.
struct Harness {
  std::atomic<std::int64_t> clock{1'000'000};
  std::mutex trace_mutex;
  std::vector<SegmentTraceEvent> traces;
  std::shared_ptr<FakeProvider> provider;
  SegmentRoute route;
  std::unique_ptr<SegmentCompactionCoordinator> coordinator;

  explicit Harness(FakeProvider::Responder responder,
                   const std::function<void(CoordinatorOptions&)>& tweak = {}) {
    provider = std::make_shared<FakeProvider>(std::move(responder));
    route.model.id = "segment-model";
    route.model.api = ar::Api::kAnthropicMessages;
    route.model.context_window = 200000;
    route.model.max_tokens = 16384;
    route.provider = provider;
    CoordinatorOptions options;
    options.now_ms = [this] { return clock.load(); };
    options.trace = [this](const SegmentTraceEvent& event) {
      std::lock_guard<std::mutex> lock(trace_mutex);
      traces.push_back(event);
    };
    if (tweak) tweak(options);
    coordinator = std::make_unique<SegmentCompactionCoordinator>(options);
  }

  SegmentCall Call(const std::string& session, const std::string& turn, ar::Context& context,
                   bool recovery = false, const std::atomic<bool>* cancel = nullptr) {
    SegmentCall call;
    call.session_id = session;
    call.turn_id = turn;
    call.context = &context;
    call.route = route;
    call.recovery = recovery;
    call.cancel = cancel;
    return call;
  }

  SegmentCompactionTokenBudget Budget() const {
    return coordinator->Budget(route, kSystemPrompt, {});
  }

  std::vector<SegmentTraceEvent> Traces() {
    std::lock_guard<std::mutex> lock(trace_mutex);
    return traces;
  }

  std::vector<std::string> TraceOutcomes(const std::string& outcome) {
    std::vector<std::string> reasons;
    for (const SegmentTraceEvent& event : Traces()) {
      if (event.outcome == outcome) reasons.push_back(event.trigger + "/" + event.reason);
    }
    return reasons;
  }

  // The emergency records of the session, as the reference's bunny.emergency events carry them.
  std::vector<SegmentTraceEvent> EmergencyRecords() {
    std::vector<SegmentTraceEvent> records;
    for (const SegmentTraceEvent& event : Traces()) {
      if (event.event == "bunny.emergency") records.push_back(event);
    }
    return records;
  }

  // `action/result` of each emergency record with the given result.
  std::vector<std::string> EmergencyResults(const std::string& result) {
    std::vector<std::string> found;
    for (const SegmentTraceEvent& event : EmergencyRecords()) {
      if (event.result == result) found.push_back(event.action + "/" + event.result);
    }
    return found;
  }
};

ar::Context MakeContext(std::vector<ar::Message> messages) {
  ar::Context context;
  context.system_prompt = kSystemPrompt;
  context.messages = std::move(messages);
  return context;
}

// Tokens the request weighs with no tools: the system prompt and the messages.
std::int64_t RequestTokens(const std::vector<ar::Message>& messages) {
  return context_manager::EstimateTextTokens(kSystemPrompt) +
         context_manager::EstimateMessages(messages);
}

// A history whose request is `target` tokens: a big earlier turn, its reply, and the prompt.
std::vector<ar::Message> HistoryOfRequestTokens(std::int64_t target) {
  const std::int64_t fixed = RequestTokens({User(""), Reply("ok"), User("next question")});
  return {User(TextOfTokens(target - fixed)), Reply("ok"), User("next question")};
}

}  // namespace

// --- Budget (budget.h; shared/segment-context-budget.ts and provider-budget.ts) -----------------

TEST(SegmentBudgetTest, MatchesTheReferenceFixtureForEveryCase) {
  for (const BudgetRow& row : kBudgetRows) {
    SCOPED_TRACE("window=" + std::to_string(row.window) + " max=" + std::to_string(row.max_output) +
                 " system=" + std::to_string(row.system));
    SegmentContextBudgetInput input;
    input.context_window = row.window;
    input.max_output_tokens = row.max_output;
    input.system_tokens = row.system;
    const SegmentContextBudget foreground = ResolveSegmentContextBudget(input);
    EXPECT_EQ(foreground.effective_window, row.effective_window);
    EXPECT_EQ(foreground.soft_line, row.soft_line);
    EXPECT_EQ(foreground.rebuild_budget, row.rebuild_budget);
    EXPECT_EQ(foreground.segment_growth, row.growth);
    const SegmentCompactionTokenBudget budget =
        ResolveSegmentCompactionBudget(row.window, row.max_output, foreground);
    EXPECT_EQ(budget.shares.summary, row.summary);
    EXPECT_EQ(budget.shares.recent_turns, row.recent_turns);
    EXPECT_EQ(budget.shares.user_words, row.user_words);
    EXPECT_EQ(budget.shares.ledger, row.ledger);
    EXPECT_EQ(budget.shares.spaces, row.spaces);
    EXPECT_EQ(budget.shares.status, row.status);
    EXPECT_EQ(budget.hard_line, row.hard_line);
    EXPECT_EQ(budget.provider_input_limit, row.provider_input_limit);
  }
}

TEST(SegmentBudgetTest, UnknownSystemLayerUsesTheReferenceEstimateAndSmallerGrowthRoom) {
  SegmentContextBudgetInput input;
  input.context_window = 128000;
  input.max_output_tokens = 8192;
  const SegmentContextBudget estimated = ResolveSegmentContextBudget(input);
  // S = floor(0.6 * (128000 - 8192)) = 71884; B = floor(0.2 * S) = 14376; G = S - 20000 - 2500 - B.
  EXPECT_EQ(estimated.soft_line, 71884);
  EXPECT_EQ(estimated.rebuild_budget, 14376);
  EXPECT_EQ(estimated.segment_growth, 35008);
}

// --- Protocol (protocol.h; coordinator-text/segment-compaction.ts, output-parser.ts) -----------

TEST(SegmentProtocolTest, ControlTextIsTheReferenceFixture) {
  ControlInput input;
  input.index = {ControlIndexLine{1, "user", "帮我看看 foo.cc"},
                 ControlIndexLine{2, "coordinator", "好的，先读文件"}};
  input.summary_budget_tokens = 4321;
  EXPECT_EQ(BuildControlText(input), std::string(kFixtureControl));
}

TEST(SegmentProtocolTest, SharedPrefixControlUsesTheReferenceProtocolWrapper) {
  ControlInput input;
  input.index = {ControlIndexLine{1, "user", "帮我看看 foo.cc"},
                 ControlIndexLine{2, "coordinator", "好的，先读文件"}};
  input.summary_budget_tokens = 4321;
  const std::string expected =
      std::string(kSegmentSharedPrefixPreamble) + "\n\n<checkpoint-protocol>\n" +
      SegmentProtocol() + "\n</checkpoint-protocol>\n\n" + kFixtureControl + "\n\n" +
      kSegmentSharedPrefixTrailer;
  EXPECT_EQ(BuildSharedPrefixControlText(input), expected);
}

TEST(SegmentProtocolTest, ProtocolNamesTheFiveHeadingsInOrder) {
  const std::vector<std::string>& headings = SummaryHeadings();
  ASSERT_EQ(headings.size(), 5u);
  EXPECT_EQ(headings[0], "目标与当前话题");
  EXPECT_EQ(headings[4], "检索线索");
  for (const std::string& heading : headings) {
    EXPECT_NE(SegmentProtocol().find("## " + heading), std::string::npos) << heading;
  }
}

TEST(SegmentProtocolTest, AcceptsAWellFormedAnswerWithLedgerAndMedia) {
  const std::string answer =
      "## 目标与当前话题\n目标\n## 进行中的事与下一步\n下一步\n## 刚完成的事\n完成\n"
      "## 等待中的事\n等待\n## 检索线索\n消息 3\n\n<ledger_delta>\n"
      "{\"op\":\"add\",\"kind\":\"correction\",\"scope\":\"global\",\"text\":\"现在用表格\","
      "\"replaces\":\"旧做法\",\"source\":3}\n"
      "{\"op\":\"close\",\"id\":\"e1\",\"reason\":\"answered\",\"note\":\"\",\"source\":4}\n"
      "</ledger_delta>\n<media_descriptions>\n"
      "{\"asset\":\"a1\",\"source\":2,\"description\":\"没有看过内容：视频\",\"seen\":false}\n"
      "</media_descriptions>";
  const ParsedCheckpoint parsed = ParseCheckpoint(answer);
  ASSERT_EQ(parsed.sections.size(), 5u);
  EXPECT_EQ(parsed.sections[1].body, "下一步");
  ASSERT_EQ(parsed.ledger.size(), 2u);
  EXPECT_EQ(parsed.ledger[0].op, "add");
  EXPECT_EQ(parsed.ledger[0].replaces, "旧做法");
  EXPECT_EQ(parsed.ledger[0].source.value_or(0), 3);
  EXPECT_EQ(parsed.ledger[1].op, "close");
  EXPECT_EQ(parsed.ledger[1].reason, "answered");
  EXPECT_EQ(parsed.ledger[1].note, "");  // a blank note is no note
  ASSERT_EQ(parsed.media.size(), 1u);
  EXPECT_FALSE(parsed.media[0].seen);
}

TEST(SegmentProtocolTest, AcceptsCarriageReturnsAndAMediaBlockCutOffAfterItsOpeningTag) {
  std::string answer = ValidAnswer();
  for (std::size_t at = answer.find('\n'); at != std::string::npos; at = answer.find('\n', at + 2)) {
    answer.insert(at, "\r");
  }
  EXPECT_NO_THROW(ParseCheckpoint(answer));
  const std::string cut =
      "## 目标与当前话题\n目标\n## 进行中的事与下一步\n下一步\n## 刚完成的事\n完成\n"
      "## 等待中的事\n等待\n## 检索线索\n线索\n<ledger_delta>\n</ledger_delta>\n<media_descriptions>";
  const ParsedCheckpoint parsed = ParseCheckpoint(cut);
  EXPECT_TRUE(parsed.media.empty());
}

TEST(SegmentProtocolTest, RejectsEveryBrokenAnswer) {
  const std::string head =
      "## 目标与当前话题\n目标\n## 进行中的事与下一步\n下一步\n## 刚完成的事\n完成\n"
      "## 等待中的事\n等待\n## 检索线索\n线索\n";
  const std::string tail = "\n<ledger_delta>\n</ledger_delta>\n<media_descriptions>\n</media_descriptions>";
  const std::vector<std::pair<std::string, std::string>> broken = {
      {"no ledger block", head},
      {"text before the first section", "stray\n" + head + tail},
      {"reordered headings",
       "## 进行中的事与下一步\n下一步\n## 目标与当前话题\n目标\n## 刚完成的事\n完成\n"
       "## 等待中的事\n等待\n## 检索线索\n线索" + tail},
      {"an extra section", head + "## 额外\n内容" + tail},
      {"a missing section", "## 目标与当前话题\n目标\n## 进行中的事与下一步\n下一步" + tail},
      {"an empty section", "## 目标与当前话题\n\n## 进行中的事与下一步\n下一步\n## 刚完成的事\n完成\n"
                           "## 等待中的事\n等待\n## 检索线索\n线索" + tail},
      {"a malformed ledger line", head + "\n<ledger_delta>\n{not json}\n</ledger_delta>\n<media_descriptions>\n</media_descriptions>"},
      {"an unknown op", head + "\n<ledger_delta>\n{\"op\":\"remove\",\"id\":\"e1\"}\n</ledger_delta>\n<media_descriptions>\n</media_descriptions>"},
      {"an add without a source", head + "\n<ledger_delta>\n{\"op\":\"add\",\"kind\":\"constraint\",\"scope\":\"global\",\"text\":\"x\"}\n</ledger_delta>\n<media_descriptions>\n</media_descriptions>"},
      {"replaces on a constraint", head + "\n<ledger_delta>\n{\"op\":\"add\",\"kind\":\"constraint\",\"scope\":\"global\",\"text\":\"x\",\"replaces\":\"y\",\"source\":1}\n</ledger_delta>\n<media_descriptions>\n</media_descriptions>"},
      {"a context gap without a space", head + "\n<ledger_delta>\n{\"op\":\"add\",\"kind\":\"context_gap\",\"scope\":\"global\",\"text\":\"x\",\"source\":1}\n</ledger_delta>\n<media_descriptions>\n</media_descriptions>"},
      {"a close with an unknown reason", head + "\n<ledger_delta>\n{\"op\":\"close\",\"id\":\"e1\",\"reason\":\"later\"}\n</ledger_delta>\n<media_descriptions>\n</media_descriptions>"},
      {"an unseen media line without the prefix", head + "\n<ledger_delta>\n</ledger_delta>\n<media_descriptions>\n{\"asset\":\"a\",\"source\":1,\"description\":\"视频\",\"seen\":false}\n</media_descriptions>"},
      {"an unexpected field", head + "\n<ledger_delta>\n{\"op\":\"update\",\"id\":\"e1\",\"text\":\"x\",\"source\":1,\"extra\":1}\n</ledger_delta>\n<media_descriptions>\n</media_descriptions>"},
  };
  for (const auto& [name, text] : broken) {
    SCOPED_TRACE(name);
    EXPECT_THROW(ParseCheckpoint(text), SegmentFormatError);
  }
}

// --- Rebuild pieces (rebuild.h) ------------------------------------------------------------------

TEST(SegmentRebuildTest, IsolatedTranscriptDropsThinkingAndEmptyAssistantMessages) {
  ar::AssistantMessage thinking_only;
  thinking_only.content.push_back(ar::ThinkingBlock{"private"});
  ar::AssistantMessage mixed;
  mixed.content.push_back(ar::ThinkingBlock{"private"});
  mixed.content.push_back(ar::TextBlock{"visible"});
  const std::vector<ar::Message> transcript =
      IsolatedTranscript({User("q"), thinking_only, mixed});
  ASSERT_EQ(transcript.size(), 2u);
  const auto& kept = std::get<ar::AssistantMessage>(transcript[1]);
  ASSERT_EQ(kept.content.size(), 1u);
  EXPECT_EQ(std::get<ar::TextBlock>(kept.content[0]).text, "visible");
}

TEST(SegmentRebuildTest, IndexNumbersUserAndAssistantTextOnly) {
  ar::ToolResultMessage result;
  result.tool_call_id = "c1";
  result.text = "tool output";
  const std::vector<ControlIndexLine> index =
      BuildMessageIndex({User("first"), Reply("answer"), result, User("second")});
  ASSERT_EQ(index.size(), 3u);
  EXPECT_EQ(index[0].number, 1);
  EXPECT_EQ(index[0].role, "user");
  EXPECT_EQ(index[1].role, "coordinator");
  EXPECT_EQ(index[2].number, 3);
  EXPECT_EQ(index[2].text, "second");
}

TEST(SegmentRebuildTest, SummaryIsCutOnlyWhenOverItsShare) {
  const std::string summary = "一二三四五六七八九十";
  EXPECT_EQ(CutSummaryToBudget(summary, 100000), summary);
  const std::string cut = CutSummaryToBudget(std::string(4000, 'x'), 10);
  EXPECT_NE(cut.find("交接摘要超出份额"), std::string::npos);
  EXPECT_LT(cut.size(), 4000u);
}

TEST(SegmentRebuildTest, RetainsWholeRecentTurnsWithinTheBudget) {
  const std::vector<ar::Message> covered = {
      User("old turn", 1), Reply("old answer"),
      User("recent turn", 2), Reply("recent answer"),
  };
  const std::vector<ar::Message> all = RetainRecentTurns(covered, 1000000);
  EXPECT_EQ(all.size(), 4u);
  const std::int64_t recent_cost =
      context_manager::EstimateMessages({User("recent turn", 2), Reply("recent answer")});
  const std::vector<ar::Message> latest = RetainRecentTurns(covered, recent_cost);
  ASSERT_EQ(latest.size(), 2u);
  EXPECT_EQ(std::get<ar::UserMessage>(latest[0]).text, "recent turn");
  EXPECT_TRUE(RetainRecentTurns(covered, 0).empty());
}

TEST(SegmentRebuildTest, FingerprintIsExact) {
  const std::vector<ar::Message> base = {User("a", 1), Reply("b")};
  EXPECT_EQ(Fingerprint(base), Fingerprint({User("a", 1), Reply("b")}));
  EXPECT_NE(Fingerprint(base), Fingerprint({User("a", 2), Reply("b")}));
  EXPECT_NE(Fingerprint(base), Fingerprint({User("a", 1), Reply("c")}));
}

// --- Coordinator decisions (coordinator.h) -------------------------------------------------------

TEST(SegmentCoordinatorTest, ProfileOffLeavesTheCallToTheDefaultPath) {
  Harness off(AlwaysAnswer(ValidAnswer()), [](CoordinatorOptions& o) { o.profile_enabled = false; });
  ar::Context context = MakeContext(HistoryOfRequestTokens(off.Budget().hard_line + 1000));
  EXPECT_FALSE(off.coordinator->BeforeLlm(off.Call("s", "t1", context)).has_value());
  off.coordinator->EndTurn(off.Call("s", "t1", context));
  EXPECT_EQ(off.provider->calls(), 0);

  Harness switched_off(AlwaysAnswer(ValidAnswer()),
                       [](CoordinatorOptions& o) { o.background_compaction = false; });
  EXPECT_FALSE(switched_off.coordinator->BeforeLlm(switched_off.Call("s", "t1", context)).has_value());
}

TEST(SegmentCoordinatorTest, CheckpointRequestUsesTheReferenceOutputBudget) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  harness.route.model.context_window = 200000;
  harness.route.model.max_tokens = 100000;
  ar::Context context = MakeContext(HistoryOfRequestTokens(5000));

  harness.coordinator->CompactManual(harness.Call("s", "t1", context), context.messages.size());

  const std::vector<ar::ModelConfig> models = harness.provider->models();
  ASSERT_EQ(models.size(), 1u);
  // min(max(4/5 * 16384, 1/8 * 200000), configured 100000)
  EXPECT_EQ(models.front().max_tokens, 25000);
  EXPECT_EQ(harness.route.model.max_tokens, 100000);
}

TEST(SegmentCoordinatorTest, SharedPrefixRequestReusesTheCapturedMainContext) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  harness.route.shared_prefix_allowed = true;
  ar::Message assistant = Reply("answer");
  std::get<ar::AssistantMessage>(assistant).content.insert(
      std::get<ar::AssistantMessage>(assistant).content.begin(), ar::ThinkingBlock{"private"});
  ar::Context context = MakeContext({User(TextOfTokens(5000), 10), assistant, User("latest", 30)});
  ar::ToolSpec tool;
  tool.name = "read";
  tool.description = "Read a file";
  tool.parameters = nlohmann::json{{"type", "object"}};
  context.tools.push_back(tool);
  ASSERT_TRUE(harness.coordinator->BeforeLlm(harness.Call("s", "t1", context)).has_value());

  const auto compact = harness.coordinator->CompactManual(harness.Call("s", "t1", context),
                                                           context.messages.size());
  SCOPED_TRACE(harness.TraceOutcomes("failed").empty() ? "no failed trace"
                                                        : harness.TraceOutcomes("failed").back());
  ASSERT_TRUE(compact.has_value());
  const std::vector<ar::Context> requests = harness.provider->requests();
  ASSERT_EQ(requests.size(), 1u);
  const ar::Context& request = requests.front();
  EXPECT_EQ(request.system_prompt, context.system_prompt);
  ASSERT_EQ(request.tools.size(), 1u);
  EXPECT_EQ(request.tools.front().name, tool.name);
  EXPECT_EQ(request.tools.front().description, tool.description);
  EXPECT_EQ(request.tools.front().parameters, tool.parameters);
  ASSERT_EQ(request.messages.size(), context.messages.size() + 1);
  const std::vector<ar::Message> prefix(request.messages.begin(), request.messages.end() - 1);
  EXPECT_EQ(Fingerprint(prefix), Fingerprint(context.messages));
  ASSERT_EQ(std::get<ar::AssistantMessage>(request.messages[1]).content.size(), 2u);
  EXPECT_TRUE(std::holds_alternative<ar::ThinkingBlock>(
      std::get<ar::AssistantMessage>(request.messages[1]).content.front()));
  ControlInput control;
  control.index = BuildMessageIndex(context.messages);
  control.summary_budget_tokens = harness.Budget().shares.summary;
  EXPECT_EQ(std::get<ar::UserMessage>(request.messages.back()).text,
            BuildSharedPrefixControlText(control));
  EXPECT_EQ(std::get<ar::UserMessage>(request.messages.back()).timestamp_ms, 30);
  EXPECT_EQ(harness.provider->calls(), 1);
  const std::vector<ar::ModelConfig> models = harness.provider->models();
  ASSERT_EQ(models.size(), 1u);
  EXPECT_EQ(models.front().max_tokens, harness.route.model.max_tokens);
  EXPECT_EQ(models.front().session_id, "s");
}

TEST(SegmentCoordinatorTest, SharedPrefixToolCallRetriesTheSameCandidateInIsolatedShape) {
  ar::AssistantMessage tool_call;
  tool_call.stop_reason = ar::StopReason::kToolUse;
  tool_call.content.push_back(ar::ToolCallBlock{"c1", "read", nlohmann::json::object()});
  Harness harness([tool_call](int call, const ar::Context&, const ar::StreamCallbacks&) {
    return call == 1 ? tool_call : Answer(ValidAnswer());
  });
  harness.route.shared_prefix_allowed = true;
  ar::Message assistant = Reply("answer");
  std::get<ar::AssistantMessage>(assistant).content.insert(
      std::get<ar::AssistantMessage>(assistant).content.begin(), ar::ThinkingBlock{"private"});
  ar::Context context = MakeContext({User(TextOfTokens(5000), 10), assistant, User("latest", 30)});
  ar::ToolSpec tool;
  tool.name = "read";
  tool.description = "Read a file";
  tool.parameters = nlohmann::json{{"type", "object"}};
  context.tools.push_back(tool);
  ASSERT_TRUE(harness.coordinator->BeforeLlm(harness.Call("s", "t1", context)).has_value());

  ASSERT_TRUE(harness.coordinator->CompactManual(harness.Call("s", "t1", context),
                                                 context.messages.size())
                  .has_value());
  const std::vector<ar::Context> requests = harness.provider->requests();
  ASSERT_EQ(requests.size(), 2u);
  EXPECT_EQ(requests[0].system_prompt, context.system_prompt);
  ASSERT_EQ(requests[0].tools.size(), 1u);
  EXPECT_EQ(requests[0].tools.front().name, tool.name);
  ASSERT_EQ(requests[0].messages.size(), context.messages.size() + 1);
  const std::vector<ar::Message> shared_prefix(requests[0].messages.begin(),
                                               requests[0].messages.end() - 1);
  EXPECT_EQ(Fingerprint(shared_prefix), Fingerprint(context.messages));
  ControlInput shared_control;
  shared_control.index = BuildMessageIndex(context.messages);
  shared_control.summary_budget_tokens = harness.Budget().shares.summary;
  EXPECT_EQ(std::get<ar::UserMessage>(requests[0].messages.back()).text,
            BuildSharedPrefixControlText(shared_control));
  EXPECT_EQ(requests[1].system_prompt, SegmentProtocol());
  EXPECT_TRUE(requests[1].tools.empty());
  const std::vector<ar::Message> isolated = IsolatedTranscript(context.messages);
  ASSERT_EQ(requests[1].messages.size(), isolated.size() + 1);
  const std::vector<ar::Message> fallback_prefix(requests[1].messages.begin(),
                                                 requests[1].messages.end() - 1);
  EXPECT_EQ(Fingerprint(fallback_prefix), Fingerprint(isolated));
  ControlInput control;
  control.index = BuildMessageIndex(context.messages);
  control.summary_budget_tokens = harness.Budget().shares.summary;
  EXPECT_EQ(std::get<ar::UserMessage>(requests[1].messages.back()).text, BuildControlText(control));
  const std::vector<ar::ModelConfig> models = harness.provider->models();
  ASSERT_EQ(models.size(), 2u);
  EXPECT_EQ(models[0].max_tokens, models[1].max_tokens);
  EXPECT_EQ(models[0].session_id, "s");
  EXPECT_TRUE(models[1].session_id.empty());
  EXPECT_EQ(harness.route.model.max_tokens, 16384);
}

TEST(SegmentCoordinatorTest, HigherRequestedEffortSkipsSharedPrefixAndUsesCheckpointEffort) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  harness.route.shared_prefix_allowed = true;
  harness.route.model.reasoning = true;
  harness.route.model.effort = "high";
  ar::Context context =
      MakeContext({User(TextOfTokens(5000), 10), Reply("answer"), User("latest", 30)});
  ASSERT_TRUE(harness.coordinator->BeforeLlm(harness.Call("s", "t1", context)).has_value());

  ASSERT_TRUE(harness.coordinator->CompactManual(harness.Call("s", "t1", context),
                                                 context.messages.size())
                  .has_value());
  const std::vector<ar::Context> requests = harness.provider->requests();
  ASSERT_EQ(requests.size(), 1u);
  EXPECT_EQ(requests.front().system_prompt, SegmentProtocol());
  EXPECT_TRUE(requests.front().tools.empty());
  const std::vector<ar::ModelConfig> models = harness.provider->models();
  ASSERT_EQ(models.size(), 1u);
  EXPECT_EQ(models.front().effort, "low");
  EXPECT_TRUE(models.front().session_id.empty());
}

TEST(SegmentCoordinatorTest, SharedPrefixProviderErrorEmptyAndTimeoutDoNotFallback) {
  struct Case {
    std::string name;
    ar::AssistantMessage answer;
  };
  ar::AssistantMessage empty;
  empty.stop_reason = ar::StopReason::kStop;
  ar::AssistantMessage aborted;
  aborted.stop_reason = ar::StopReason::kAborted;
  const std::vector<Case> cases = {
      {"provider error", Failed(503, "upstream failure")},
      {"empty", empty},
      // The C++ Provider contract reports timeout as a kError message rather than a distinct status.
      {"timeout", Failed(0, "timeout")},
      {"aborted", aborted},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.name);
    Harness harness([answer = test_case.answer](int, const ar::Context&,
                                               const ar::StreamCallbacks&) { return answer; });
    harness.route.shared_prefix_allowed = true;
    ar::Context context = MakeContext({User("first", 10), Reply("answer"), User("latest", 30)});
    ASSERT_TRUE(harness.coordinator->BeforeLlm(harness.Call("s", "t1", context)).has_value());
    EXPECT_FALSE(harness.coordinator->CompactManual(harness.Call("s", "t1", context),
                                                    context.messages.size())
                     .has_value());
    EXPECT_EQ(harness.provider->calls(), 1);
    const std::vector<ar::Context> requests = harness.provider->requests();
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_EQ(requests.front().system_prompt, context.system_prompt);
    ASSERT_EQ(requests.front().messages.size(), context.messages.size() + 1);
  }
}

TEST(SegmentCoordinatorTest, UnderTheHardLineTheRequestIsSentAsItIs) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  ar::Context context = MakeContext({User("hello"), Reply("hi"), User("again")});
  const std::optional<SegmentOutcome> outcome =
      harness.coordinator->BeforeLlm(harness.Call("s", "t1", context));
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome->kind, SegmentOutcomeKind::kContinue);
  EXPECT_FALSE(outcome->replaced);
  harness.coordinator->Settle("s");
  EXPECT_EQ(harness.provider->calls(), 0);
}

TEST(SegmentCoordinatorTest, OverTheHardLineSendsNowAndCommitsTheBackgroundResultAtTheNextTurn) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  const SegmentCompactionTokenBudget budget = harness.Budget();
  // Between the hard line and the provider input limit.
  const std::int64_t target = (budget.hard_line + budget.provider_input_limit) / 2;
  std::vector<ar::Message> history = HistoryOfRequestTokens(target);
  ar::Context context = MakeContext(history);
  ASSERT_GT(RequestTokens(history), budget.hard_line);
  ASSERT_LE(RequestTokens(history), budget.provider_input_limit);

  const std::optional<SegmentOutcome> first =
      harness.coordinator->BeforeLlm(harness.Call("s", "t1", context));
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->kind, SegmentOutcomeKind::kContinue);
  EXPECT_FALSE(first->replaced);

  harness.coordinator->Settle("s");
  EXPECT_TRUE(harness.coordinator->Inspect("s").ready);
  ASSERT_EQ(harness.provider->calls(), 1);
  const ar::Context request = harness.provider->requests().front();
  EXPECT_EQ(request.system_prompt, SegmentProtocol());
  EXPECT_TRUE(request.tools.empty());
  // The covered range is the earlier turn and its reply; the control message ends the request.
  ASSERT_EQ(request.messages.size(), 3u);
  EXPECT_EQ(std::get<ar::UserMessage>(request.messages.back()).text.rfind(kControlHeader, 0), 0u);

  // The next Turn's first request commits the result: the history becomes the header and the
  // Turn's own records.
  history.push_back(Reply("final answer"));
  history.push_back(User("third question"));
  ar::Context next = MakeContext(history);
  const std::int64_t before_tokens = RequestTokens(history);
  const std::optional<SegmentOutcome> second =
      harness.coordinator->BeforeLlm(harness.Call("s", "t2", next));
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second->kind, SegmentOutcomeKind::kContinue);
  EXPECT_TRUE(second->replaced);
  ASSERT_FALSE(second->messages.empty());
  EXPECT_TRUE(context_manager::IsCompactionSummaryMessage(second->messages.front()));
  const std::string header = std::get<ar::UserMessage>(second->messages.front()).text;
  EXPECT_NE(header.find("<bunny-handoff>"), std::string::npos);
  EXPECT_NE(header.find("### 目标与当前话题\n测试目标"), std::string::npos);
  EXPECT_EQ(std::get<ar::UserMessage>(second->messages.back()).text, "third question");
  EXPECT_LT(second->tokens_after, before_tokens);
  EXPECT_LT(RequestTokens(second->messages), budget.hard_line);

}

TEST(SegmentCoordinatorTest, OverTheInputLimitWaitsForTheRebuildAndCommitsItWhenItLands) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  const SegmentCompactionTokenBudget budget = harness.Budget();
  std::vector<ar::Message> history = HistoryOfRequestTokens(budget.provider_input_limit + 5000);
  ar::Context context = MakeContext(history);
  ASSERT_GT(RequestTokens(history), budget.provider_input_limit);
  const std::optional<SegmentOutcome> outcome =
      harness.coordinator->BeforeLlm(harness.Call("s", "t1", context));
  ASSERT_TRUE(outcome.has_value());
  // The rebuild landed inside the bounded wait, so the request is sent over the replaced history.
  EXPECT_EQ(outcome->kind, SegmentOutcomeKind::kContinue);
  EXPECT_TRUE(outcome->replaced);
  EXPECT_LT(RequestTokens(outcome->messages), budget.hard_line);
  EXPECT_EQ(harness.provider->calls(), 1);
  EXPECT_TRUE(harness.TraceOutcomes("started").size() == 1);
  EXPECT_EQ(harness.TraceOutcomes("committed").size(), 1u);
}

TEST(SegmentCoordinatorTest, AWaitThatRunsOutHandsOverWithTheRemainingLimitAndKeepsTheResult) {
  std::atomic<bool> released{false};
  Harness harness(
      [&released](int, const ar::Context&, const ar::StreamCallbacks& callbacks) {
        // The rebuild stays in flight until the test releases it (or it is aborted).
        while (!released.load() && !(callbacks.abort != nullptr && callbacks.abort->load())) {
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (callbacks.abort != nullptr && callbacks.abort->load()) {
          ar::AssistantMessage aborted;
          aborted.stop_reason = ar::StopReason::kAborted;
          return aborted;
        }
        return Answer(ValidAnswer());
      },
      [](CoordinatorOptions& o) {
        o.foreground_wait_ms = 60;
        o.foreground_limit_ms = 1000;
      });
  const SegmentCompactionTokenBudget budget = harness.Budget();
  ar::Context context = MakeContext(HistoryOfRequestTokens(budget.provider_input_limit + 5000));
  const std::optional<SegmentOutcome> outcome =
      harness.coordinator->BeforeLlm(harness.Call("s", "t1", context));
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome->kind, SegmentOutcomeKind::kDefault);
  EXPECT_EQ(outcome->reason, "wait_timeout");
  ASSERT_TRUE(outcome->time_limit_ms.has_value());
  EXPECT_GT(*outcome->time_limit_ms, 0);
  EXPECT_LE(*outcome->time_limit_ms, 1000);
  EXPECT_FALSE(outcome->replaced);

  // The rebuild goes on after the Turn gave up; its result waits for a later Turn start.
  released = true;
  harness.coordinator->Settle("s");
  EXPECT_TRUE(harness.coordinator->Inspect("s").ready);
  EXPECT_EQ(harness.coordinator->Inspect("s").failures, 0);
}

TEST(SegmentCoordinatorTest, AFailedRebuildHandsOverAndBacksOffTheNextBackgroundAttempt) {
  Harness harness([](int, const ar::Context&, const ar::StreamCallbacks&) {
    ar::AssistantMessage error;
    error.stop_reason = ar::StopReason::kError;
    error.error_message = "upstream rejected";
    return error;
  });
  const SegmentCompactionTokenBudget budget = harness.Budget();
  ar::Context context = MakeContext(HistoryOfRequestTokens(budget.provider_input_limit + 5000));
  const std::optional<SegmentOutcome> outcome =
      harness.coordinator->BeforeLlm(harness.Call("s", "t1", context));
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome->kind, SegmentOutcomeKind::kDefault);
  EXPECT_EQ(outcome->reason, "rebuild_failed");
  harness.coordinator->Settle("s");
  SegmentCompactionCoordinator::Inspection after = harness.coordinator->Inspect("s");
  EXPECT_EQ(after.failures, 1);
  EXPECT_TRUE(after.retry_waiting);

  // A Turn end over the soft line starts a background attempt; inside the 60 s wait it is skipped.
  ar::Context over_soft = MakeContext(HistoryOfRequestTokens(budget.foreground.soft_line + 1000));
  harness.coordinator->EndTurn(harness.Call("s", "t2", over_soft));
  harness.coordinator->Settle("s");
  EXPECT_EQ(harness.provider->calls(), 1);
  EXPECT_EQ(harness.TraceOutcomes("skipped"), std::vector<std::string>{"soft_line/retry_wait"});

  // After the wait the attempt runs; the second failure lengthens the next wait to 300 s.
  harness.clock += 60001;
  harness.coordinator->EndTurn(harness.Call("s", "t3", over_soft));
  harness.coordinator->Settle("s");
  EXPECT_EQ(harness.provider->calls(), 2);
  after = harness.coordinator->Inspect("s");
  EXPECT_EQ(after.failures, 2);
  harness.clock += 60001;
  EXPECT_TRUE(harness.coordinator->Inspect("s").retry_waiting);
  harness.clock += 240000;
  EXPECT_FALSE(harness.coordinator->Inspect("s").retry_waiting);
}

TEST(SegmentCoordinatorTest, AnAnswerThatBreaksTheProtocolFailsTheRebuildWithItsRule) {
  struct Case {
    std::string name;
    ar::AssistantMessage answer;
    std::string reason;
  };
  ar::AssistantMessage tool_call;
  tool_call.stop_reason = ar::StopReason::kToolUse;
  tool_call.content.push_back(ar::ToolCallBlock{"c1", "read", nlohmann::json::object()});
  ar::AssistantMessage empty;
  empty.stop_reason = ar::StopReason::kStop;
  const std::vector<Case> cases = {
      {"tool call", tool_call, "tool_call"},
      {"empty", empty, "empty"},
      {"missing ledger block", Answer("## 目标与当前话题\n目标"), "ledger block is missing"},
      {"wrong heading", Answer(ValidAnswer().replace(0, 0, "## 错误\n")), "summary must have exactly five sections"},
  };
  for (const Case& test_case : cases) {
    SCOPED_TRACE(test_case.name);
    Harness harness([answer = test_case.answer](int, const ar::Context&,
                                               const ar::StreamCallbacks&) { return answer; },
                    [](CoordinatorOptions& o) { o.retry_delays_ms = {}; });
    harness.clock = 5'000'000;
    ar::Context over_soft = MakeContext(HistoryOfRequestTokens(harness.Budget().foreground.soft_line + 1000));
    harness.coordinator->EndTurn(harness.Call("s", "t1", over_soft));
    harness.coordinator->Settle("s");
    EXPECT_FALSE(harness.coordinator->Inspect("s").ready);
    EXPECT_EQ(harness.coordinator->Inspect("s").failures, 1);
    EXPECT_EQ(harness.TraceOutcomes("failed"), std::vector<std::string>{"soft_line/" + test_case.reason});
  }
}

TEST(SegmentCoordinatorTest, ARecoveryRequestDiscardsThePendingResultAndHandsOver) {
  // The emergency rebuild is switched off here: this is the hand-over path of the recovery.
  Harness harness(AlwaysAnswer(ValidAnswer()),
                  [](CoordinatorOptions& o) { o.emergency_rebuild = false; });
  const SegmentCompactionTokenBudget budget = harness.Budget();
  ar::Context context = MakeContext(HistoryOfRequestTokens((budget.hard_line + budget.provider_input_limit) / 2));
  harness.coordinator->BeforeLlm(harness.Call("s", "t1", context));
  harness.coordinator->Settle("s");
  ASSERT_TRUE(harness.coordinator->Inspect("s").ready);
  const std::uint64_t generation = harness.coordinator->Inspect("s").generation;

  const std::optional<SegmentOutcome> recovered =
      harness.coordinator->BeforeLlm(harness.Call("s", "t1", context, /*recovery=*/true));
  ASSERT_TRUE(recovered.has_value());
  EXPECT_EQ(recovered->kind, SegmentOutcomeKind::kDefault);
  EXPECT_EQ(recovered->reason, "provider_recovery");
  EXPECT_EQ(recovered->messages.size(), context.messages.size());
  const SegmentCompactionCoordinator::Inspection after = harness.coordinator->Inspect("s");
  EXPECT_FALSE(after.ready);
  EXPECT_GT(after.generation, generation);
  EXPECT_EQ(harness.TraceOutcomes("voided").size(), 1u);
  EXPECT_EQ(harness.TraceOutcomes("delegated").size(), 1u);
}

TEST(SegmentCoordinatorTest, DiscardPendingVoidsAReadyResult) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  const SegmentCompactionTokenBudget budget = harness.Budget();
  ar::Context context = MakeContext(HistoryOfRequestTokens((budget.hard_line + budget.provider_input_limit) / 2));
  harness.coordinator->BeforeLlm(harness.Call("s", "t1", context));
  harness.coordinator->Settle("s");
  ASSERT_TRUE(harness.coordinator->Inspect("s").ready);
  harness.coordinator->DiscardPending("s", "user_stop");
  EXPECT_FALSE(harness.coordinator->Inspect("s").ready);
  EXPECT_EQ(harness.TraceOutcomes("voided").size(), 1u);
}

TEST(SegmentCoordinatorTest, TheTriggersOfTheSoftLineModelSwitchAndToolResultWatermark) {
  // Soft line: the history is over S at the Turn end.
  Harness soft(AlwaysAnswer(ValidAnswer()));
  ar::Context over = MakeContext(HistoryOfRequestTokens(soft.Budget().foreground.soft_line + 1000));
  soft.coordinator->EndTurn(soft.Call("s", "t1", over));
  soft.coordinator->Settle("s");
  EXPECT_EQ(soft.TraceOutcomes("started"), std::vector<std::string>{"soft_line/"});

  // Model switch: the first Turn ends under S on model A, the next over S on model B.
  Harness switched(AlwaysAnswer(ValidAnswer()));
  ar::Context small = MakeContext({User("hi"), Reply("hello")});
  switched.coordinator->EndTurn(switched.Call("s", "t1", small));
  switched.coordinator->Settle("s");
  EXPECT_EQ(switched.provider->calls(), 0);
  SegmentCall other = switched.Call("s", "t2", over);
  other.route.model.id = "other-model";
  switched.coordinator->EndTurn(other);
  switched.coordinator->Settle("s");
  EXPECT_EQ(switched.TraceOutcomes("started"), std::vector<std::string>{"model_switch/"});

  // Tool result watermark: old tool output past 256 KiB, while the history is under S.
  Harness watermark(AlwaysAnswer(ValidAnswer()));
  ar::ToolResultMessage big;
  big.tool_call_id = "c1";
  big.tool_name = "read";
  // Ordinary words: a long run of one letter would be priced at its byte count by the estimator.
  const std::string words = "lorem ipsum dolor sit amet ";
  while (big.text.size() <= 300 * 1024) big.text += words;
  ar::Context huge_output = MakeContext({User("read it"), big, User("ok")});
  ASSERT_LT(RequestTokens(huge_output.messages), watermark.Budget().foreground.soft_line);
  watermark.coordinator->EndTurn(watermark.Call("s", "t1", huge_output));
  watermark.coordinator->Settle("s");
  EXPECT_EQ(watermark.TraceOutcomes("started"), std::vector<std::string>{"tool_result_watermark/"});
}

TEST(SegmentCoordinatorTest, EachStepOfAPassIsTracedWithItsTriggerAndOutcome) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  const SegmentCompactionTokenBudget budget = harness.Budget();
  ar::Context context = MakeContext(HistoryOfRequestTokens((budget.hard_line + budget.provider_input_limit) / 2));
  harness.coordinator->BeforeLlm(harness.Call("s", "t1", context));
  harness.coordinator->Settle("s");
  ar::Context next = MakeContext(context.messages);
  next.messages.push_back(Reply("final"));
  next.messages.push_back(User("third"));
  harness.coordinator->BeforeLlm(harness.Call("s", "t2", next));
  const std::vector<SegmentTraceEvent> traces = harness.Traces();
  std::vector<std::string> outcomes;
  for (const SegmentTraceEvent& event : traces) outcomes.push_back(event.outcome);
  EXPECT_EQ(outcomes, (std::vector<std::string>{"started", "ready", "committed"}));
  EXPECT_EQ(traces.front().trigger, "hard_line");
  EXPECT_TRUE(traces.front().background);
  EXPECT_EQ(traces.front().covered_count.value_or(0), 2u);
  EXPECT_EQ(traces.back().covered_count.value_or(0), 2u);
}

// --- The extension hook (agent-extension/context_manager.h) --------------------------------------

namespace {

agent_extension::TurnCtx SegmentTurn() {
  agent_extension::TurnCtx turn;
  turn.session_id = "s";
  turn.turn_id = "t";
  return turn;
}

}  // namespace

TEST(SegmentExtensionHookTest, AReplacementFromTheProfileIsSentAndReportedAsACompaction) {
  agent_extension::ContextManagerExtensionOptions options;
  options.segment = [](const agent_extension::BeforeLlmCallInput&, bool) {
    SegmentOutcome outcome;
    outcome.kind = SegmentOutcomeKind::kContinue;
    outcome.replaced = true;
    outcome.messages = {User("<bunny-handoff>")};
    outcome.tokens_before = 100;
    outcome.tokens_after = 10;
    return std::optional<SegmentOutcome>(outcome);
  };
  std::size_t reported_before = 0;
  std::size_t reported_messages = 0;
  options.on_compacted = [&](const agent_extension::TurnCtx&,
                             const context_manager::CheckpointDecision& decision,
                             const std::vector<ar::Message>& before) {
    reported_before = before.size();
    reported_messages = decision.messages.size();
  };
  agent_extension::ExtensionSet set;
  set.Add(agent_extension::ContextManagerExtension(options));
  ar::Context context;
  context.messages = {User("old"), Reply("answer")};
  const agent_extension::BeforeLlmCallDecision decision =
      set.BeforeLlmCall(agent_extension::BeforeLlmCallInput{SegmentTurn(), &context});
  EXPECT_EQ(decision.kind, agent_extension::BeforeLlmCallKind::kReplaceMessages);
  EXPECT_TRUE(decision.compacted);
  ASSERT_EQ(decision.messages.size(), 1u);
  EXPECT_EQ(std::get<ar::UserMessage>(decision.messages[0]).text, "<bunny-handoff>");
  EXPECT_EQ(reported_before, 2u);
  EXPECT_EQ(reported_messages, 1u);
}

TEST(SegmentExtensionHookTest, AHandOverRunsTheBuiltInPathWithTheRecoveryFlag) {
  bool recovery_seen = false;
  agent_extension::ContextManagerExtensionOptions options;
  options.recovery = [](const agent_extension::TurnCtx&) { return true; };
  options.segment = [&recovery_seen](const agent_extension::BeforeLlmCallInput&, bool recovery) {
    recovery_seen = recovery;
    SegmentOutcome outcome;
    outcome.kind = SegmentOutcomeKind::kDefault;
    outcome.reason = "provider_recovery";
    return std::optional<SegmentOutcome>(outcome);
  };
  agent_extension::ExtensionSet set;
  set.Add(agent_extension::ContextManagerExtension(options));
  ar::Context context;
  context.messages = {User("only")};
  const agent_extension::BeforeLlmCallDecision decision =
      set.BeforeLlmCall(agent_extension::BeforeLlmCallInput{SegmentTurn(), &context});
  EXPECT_TRUE(recovery_seen);
  // Too few messages to checkpoint: the built-in path leaves the request as it is.
  EXPECT_EQ(decision.kind, agent_extension::BeforeLlmCallKind::kContinue);
}

TEST(SegmentExtensionHookTest, WithoutAProfileDecisionTheBuiltInPathIsUnchanged) {
  bool asked = false;
  agent_extension::ContextManagerExtensionOptions options;
  options.segment = [&asked](const agent_extension::BeforeLlmCallInput&, bool) {
    asked = true;
    return std::optional<SegmentOutcome>();
  };
  agent_extension::ExtensionSet set;
  set.Add(agent_extension::ContextManagerExtension(options));
  ar::Context context;
  context.messages = {User("a"), Reply("b")};
  const agent_extension::BeforeLlmCallDecision decision =
      set.BeforeLlmCall(agent_extension::BeforeLlmCallInput{SegmentTurn(), &context});
  EXPECT_TRUE(asked);
  EXPECT_EQ(decision.kind, agent_extension::BeforeLlmCallKind::kContinue);
}

// --- Merge, manual compaction, reset, idle and emergency rebuild (coordinator.h) ----------------

TEST(SegmentCoordinatorTest, AMergeRebuildsThePendingResultWithTheRunningTurnsHistory) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  const SegmentCompactionTokenBudget budget = harness.Budget();
  // An earlier Turn over the soft line leaves its background result ready.
  std::vector<ar::Message> history = HistoryOfRequestTokens(budget.foreground.soft_line + 1000);
  ar::Context earlier = MakeContext(history);
  harness.coordinator->EndTurn(harness.Call("s", "t1", earlier));
  harness.coordinator->Settle("s");
  ASSERT_TRUE(harness.coordinator->Inspect("s").ready);

  // The running Turn's reply is over the input limit. The pending result would still leave the
  // reply over the hard line, so it is deferred at the Turn start and merged at the first request.
  history.push_back(Reply(TextOfTokens(budget.provider_input_limit + 5000)));
  history.push_back(User("next question"));
  ar::Context context = MakeContext(history);
  ASSERT_GT(RequestTokens(history), budget.provider_input_limit);
  const std::optional<SegmentOutcome> outcome =
      harness.coordinator->BeforeLlm(harness.Call("s", "t2", context));
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome->kind, SegmentOutcomeKind::kContinue);
  EXPECT_TRUE(outcome->replaced);
  ASSERT_FALSE(outcome->messages.empty());
  EXPECT_TRUE(context_manager::IsCompactionSummaryMessage(outcome->messages.front()));
  EXPECT_EQ(std::get<ar::UserMessage>(outcome->messages.back()).text, "next question");
  EXPECT_LT(RequestTokens(outcome->messages), budget.hard_line);
  // One request for the background result, one for the merged rebuild.
  EXPECT_EQ(harness.provider->calls(), 2);
  EXPECT_EQ(harness.TraceOutcomes("deferred"),
            std::vector<std::string>{"soft_line/hard_line_expected"});
  EXPECT_EQ(harness.TraceOutcomes("merged"), std::vector<std::string>{"hard_line/hard_line"});
  EXPECT_FALSE(harness.coordinator->Inspect("s").ready);
  EXPECT_EQ(harness.coordinator->Inspect("s").failures, 0);
}

TEST(SegmentCoordinatorTest, AFailedMergeHandsOverAndDropsThePendingResult) {
  Harness harness([](int call, const ar::Context&, const ar::StreamCallbacks&) {
    if (call == 1) return Answer(ValidAnswer());
    ar::AssistantMessage error;
    error.stop_reason = ar::StopReason::kError;
    error.error_message = "upstream rejected";
    return error;
  });
  const SegmentCompactionTokenBudget budget = harness.Budget();
  std::vector<ar::Message> history = HistoryOfRequestTokens(budget.foreground.soft_line + 1000);
  ar::Context earlier = MakeContext(history);
  harness.coordinator->EndTurn(harness.Call("s", "t1", earlier));
  harness.coordinator->Settle("s");
  ASSERT_TRUE(harness.coordinator->Inspect("s").ready);

  history.push_back(Reply(TextOfTokens(budget.provider_input_limit + 5000)));
  history.push_back(User("next question"));
  ar::Context context = MakeContext(history);
  const std::optional<SegmentOutcome> outcome =
      harness.coordinator->BeforeLlm(harness.Call("s", "t2", context));
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome->kind, SegmentOutcomeKind::kDefault);
  EXPECT_EQ(outcome->reason, "provider_error");
  EXPECT_FALSE(outcome->replaced);
  EXPECT_EQ(harness.TraceOutcomes("failed"), std::vector<std::string>{"hard_line/provider_error"});
  EXPECT_FALSE(harness.coordinator->Inspect("s").ready);
}

TEST(SegmentCoordinatorTest, ManualCompactionRebuildsTheWholeHistoryAndCommitsIt) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  std::vector<ar::Message> history = {User(TextOfTokens(5000), 1), Reply(TextOfTokens(5000)),
                                      User("latest question", 2)};
  ar::Context context = MakeContext(history);
  const std::optional<ManualCompaction> manual =
      harness.coordinator->CompactManual(harness.Call("s", "t9", context), history.size());
  ASSERT_TRUE(manual.has_value());
  ASSERT_FALSE(manual->messages.empty());
  EXPECT_TRUE(context_manager::IsCompactionSummaryMessage(manual->messages.front()));
  EXPECT_EQ(std::get<ar::UserMessage>(manual->messages.back()).text, "latest question");
  EXPECT_LT(manual->tokens_after, manual->tokens_before);
  EXPECT_EQ(manual->tokens_before, RequestTokens(history));
  // The checkpoint covers every record: the transcript and the control message.
  EXPECT_EQ(harness.provider->calls(), 1);
  const ar::Context request = harness.provider->requests().front();
  EXPECT_EQ(request.messages.size(), history.size() + 1);
  EXPECT_EQ(harness.TraceOutcomes("committed"), std::vector<std::string>{"manual/"});
  EXPECT_EQ(harness.coordinator->Inspect("s").failures, 0);
}

TEST(SegmentCoordinatorTest, ManualCompactionRefusesAStaleCountAndAProfileOff) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  ar::Context context = MakeContext({User("a"), Reply("b"), User("c")});
  EXPECT_FALSE(harness.coordinator->CompactManual(harness.Call("s", "t9", context), 2).has_value());
  EXPECT_FALSE(harness.coordinator->CompactManual(harness.Call("s", "t9", context), 0).has_value());
  EXPECT_EQ(harness.provider->calls(), 0);

  Harness off(AlwaysAnswer(ValidAnswer()), [](CoordinatorOptions& o) { o.profile_enabled = false; });
  EXPECT_FALSE(off.coordinator->CompactManual(off.Call("s", "t9", context), 3).has_value());
  EXPECT_EQ(off.provider->calls(), 0);
}

TEST(SegmentCoordinatorTest, ContextResetReplacesTheHistoryWithOneHeaderAndVoidsThePendingResult) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  const SegmentCompactionTokenBudget budget = harness.Budget();
  ar::Context earlier = MakeContext(HistoryOfRequestTokens(budget.foreground.soft_line + 1000));
  harness.coordinator->EndTurn(harness.Call("s", "t1", earlier));
  harness.coordinator->Settle("s");
  ASSERT_TRUE(harness.coordinator->Inspect("s").ready);
  const std::string old_segment = harness.coordinator->Inspect("s").segment_id;

  ar::Context reset_context = MakeContext({User("old question", 1), Reply("old answer")});
  const std::vector<ResetUnrepliedMessage> unreplied = {{"m7", "pending"}};
  const ContextReset reset = harness.coordinator->ResetContext(
      harness.Call("s", "t2", reset_context), std::optional<std::vector<ResetUnrepliedMessage>>(unreplied));
  ASSERT_EQ(reset.messages.size(), 1u);
  EXPECT_EQ(reset.messages_before, 2u);
  EXPECT_TRUE(context_manager::IsCompactionSummaryMessage(reset.messages.front()));
  const std::string header = std::get<ar::UserMessage>(reset.messages.front()).text;
  EXPECT_NE(header.find(kHandoffOpen), std::string::npos);
  EXPECT_NE(header.find(std::string(kHandoffSummaryHeading) + "\n" + kHandoffResetNoSummary),
            std::string::npos);
  const std::string note = kResetNoteOpenPrefix + FormatTime(harness.clock.load()) +
                           kResetNoteOpenSuffix + "\n" + kResetNoteUnrepliedLine + "\n- 消息 m7：pending";
  EXPECT_NE(header.find(std::string(kHandoffResetHeading) + "\n" + note), std::string::npos);
  EXPECT_EQ(reset.tokens_after, context_manager::EstimateMessages(reset.messages));

  const SegmentCompactionCoordinator::Inspection after = harness.coordinator->Inspect("s");
  EXPECT_FALSE(after.ready);
  EXPECT_NE(after.segment_id, old_segment);
  EXPECT_EQ(harness.TraceOutcomes("voided"), std::vector<std::string>{"soft_line/user_reset"});
  EXPECT_EQ(harness.TraceOutcomes("completed"), std::vector<std::string>{"user_reset/"});
  EXPECT_EQ(harness.provider->calls(), 1);  // the reset makes no model request
}

TEST(SegmentRebuildTest, ResetNoteBranchesAreTheReferenceTexts) {
  EXPECT_EQ(ResetNote("2026-12-14 10:30", std::nullopt), std::string(kResetNoteUnreadable));
  EXPECT_EQ(ResetNote("2026-12-14 10:30", std::vector<ResetUnrepliedMessage>{}),
            std::string(kResetNoteAllRead));
  EXPECT_EQ(ResetNote("2026-12-14 10:30",
                      std::vector<ResetUnrepliedMessage>{{"m1", "第一条没回复"}, {"m2", "第二条没回复"}}),
            std::string(kResetNoteUnreplied));
}

TEST(SegmentCoordinatorTest, IdleIsTracedOnceAfterTheThresholdAndResumedAtTheNextTurn) {
  std::mutex idle_mutex;
  std::vector<SegmentIdleEvent> idle;
  Harness harness(AlwaysAnswer(ValidAnswer()), [&](CoordinatorOptions& o) {
    o.idle_trace_ms = 1000;
    o.idle_trace = [&](const SegmentIdleEvent& event) {
      std::lock_guard<std::mutex> lock(idle_mutex);
      idle.push_back(event);
    };
  });
  ar::Context context = MakeContext({User("hello"), Reply("hi"), User("again")});
  harness.coordinator->EndTurn(harness.Call("s", "t1", context));
  harness.coordinator->CheckIdle("s");
  harness.clock += 999;
  harness.coordinator->CheckIdle("s");
  EXPECT_TRUE(idle.empty());

  harness.clock += 1;
  harness.coordinator->CheckIdle("s");
  harness.coordinator->CheckIdle("s");
  ASSERT_EQ(idle.size(), 1u);
  EXPECT_EQ(idle[0].phase, "idle");
  EXPECT_EQ(idle[0].idle_ms, 1000);
  EXPECT_FALSE(idle[0].continued);
  EXPECT_EQ(idle[0].segment_growth_messages.value_or(-1), 3);
  EXPECT_GT(idle[0].segment_growth_tokens.value_or(0), 0);

  harness.clock += 5000;
  ar::Context next = MakeContext({User("hello"), Reply("hi"), User("again"), Reply("ok"), User("more")});
  EXPECT_TRUE(harness.coordinator->BeforeLlm(harness.Call("s", "t2", next)).has_value());
  ASSERT_EQ(idle.size(), 2u);
  EXPECT_EQ(idle[1].phase, "resumed");
  EXPECT_EQ(idle[1].idle_ms, 6000);
  EXPECT_TRUE(idle[1].continued);

  // Nothing more: the next Turn's own requests trace nothing until it ends and idles again.
  harness.coordinator->BeforeLlm(harness.Call("s", "t2", next));
  EXPECT_EQ(idle.size(), 2u);
}

TEST(SegmentCoordinatorTest, ARecoveryRebuildsTheSegmentWithoutAModelCall) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  const SegmentCompactionTokenBudget budget = harness.Budget();
  std::vector<ar::Message> history = HistoryOfRequestTokens(budget.foreground.soft_line / 2);
  ar::Context context = MakeContext(history);
  // The Turn's request must be past the first call before its failure can be handled: the profile
  // is asked about the request that fails (recovery is not a rebuild request of its own).
  harness.coordinator->BeforeLlm(harness.Call("s", "t1", context));
  const ar::AssistantMessage rejected = Failed(413, "request entity too large");
  SegmentFailure failure;
  failure.session_id = "s";
  failure.turn_id = "t1";
  failure.message = &rejected;
  ASSERT_EQ(harness.coordinator->OnTurnFailure(failure),
            SegmentCompactionCoordinator::FailureAction::kRebuild);
  const std::optional<SegmentOutcome> outcome =
      harness.coordinator->BeforeLlm(harness.Call("s", "t1", context, /*recovery=*/true));
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome->kind, SegmentOutcomeKind::kContinue);
  EXPECT_TRUE(outcome->replaced);
  EXPECT_EQ(harness.provider->calls(), 0);
  ASSERT_FALSE(outcome->messages.empty());
  EXPECT_TRUE(context_manager::IsCompactionSummaryMessage(outcome->messages.front()));
  const std::string header = std::get<ar::UserMessage>(outcome->messages.front()).text;
  EXPECT_NE(header.find(std::string(kHandoffSummaryHeading) + "\n" + kHandoffNoSummary),
            std::string::npos);
  // The Turn's prompt is kept verbatim at the end.
  EXPECT_EQ(std::get<ar::UserMessage>(outcome->messages.back()).text, "next question");
  EXPECT_LT(outcome->tokens_after, outcome->tokens_before);
  EXPECT_EQ(outcome->tokens_after, RequestTokens(outcome->messages));
  EXPECT_EQ(harness.TraceOutcomes("committed"), std::vector<std::string>{"emergency_rebuild/"});
  EXPECT_FALSE(harness.coordinator->Inspect("s").ready);
}

TEST(SegmentCoordinatorTest, AnEmergencyRebuildVoidsThePendingResultAndIsMadeOncePerTurn) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  const SegmentCompactionTokenBudget budget = harness.Budget();
  ar::Context over_soft = MakeContext(HistoryOfRequestTokens(budget.foreground.soft_line + 1000));
  harness.coordinator->EndTurn(harness.Call("s", "t0", over_soft));
  harness.coordinator->Settle("s");
  ASSERT_TRUE(harness.coordinator->Inspect("s").ready);
  const std::int64_t calls_before = harness.provider->calls();

  const ar::AssistantMessage rejected = Failed(413, "request entity too large");
  SegmentFailure failure;
  failure.session_id = "s";
  failure.turn_id = "t1";
  failure.message = &rejected;

  ar::Context first = MakeContext(HistoryOfRequestTokens(budget.foreground.soft_line / 2));
  harness.coordinator->BeforeLlm(harness.Call("s", "t1", first));
  ASSERT_EQ(harness.coordinator->OnTurnFailure(failure),
            SegmentCompactionCoordinator::FailureAction::kRebuild);
  const std::optional<SegmentOutcome> rebuilt =
      harness.coordinator->BeforeLlm(harness.Call("s", "t1", first, /*recovery=*/true));
  ASSERT_TRUE(rebuilt.has_value());
  EXPECT_TRUE(rebuilt->replaced);
  EXPECT_FALSE(harness.coordinator->Inspect("s").ready);
  // The Turn-start commit voids the pending result before the rebuild covers the history (11.5,
  // 4.8); the rebuild then finds nothing left to void.
  EXPECT_EQ(harness.TraceOutcomes("voided").size(), 1u);

  // A second rejection in the same Turn takes the hand-over: one rebuild per Turn (3.5).
  const std::optional<SegmentOutcome> again =
      harness.coordinator->BeforeLlm(harness.Call("s", "t1", first, /*recovery=*/true));
  ASSERT_TRUE(again.has_value());
  EXPECT_EQ(again->kind, SegmentOutcomeKind::kDefault);
  EXPECT_EQ(again->reason, "provider_recovery");

  // The next Turn asks for a rebuild too, and is refused while its segment is the emergency one
  // and no Turn has succeeded since (3.5).
  ar::Context second = MakeContext(HistoryOfRequestTokens(budget.foreground.soft_line / 2));
  harness.coordinator->BeforeLlm(harness.Call("s", "t2", second));
  SegmentFailure t2 = failure;
  t2.turn_id = "t2";
  EXPECT_EQ(harness.coordinator->OnTurnFailure(t2),
            SegmentCompactionCoordinator::FailureAction::kContinue);
  EXPECT_EQ(harness.EmergencyResults("limit_reached"),
            std::vector<std::string>{"rebuild/limit_reached"});

  // A completed Turn ends the limit: the following rejection is rebuilt again.
  SegmentCall done = harness.Call("s", "t2", second);
  done.turn_completed = true;
  harness.coordinator->EndTurn(done);
  ar::Context third = MakeContext(HistoryOfRequestTokens(budget.foreground.soft_line / 2));
  harness.coordinator->BeforeLlm(harness.Call("s", "t3", third));
  SegmentFailure t3 = failure;
  t3.turn_id = "t3";
  ASSERT_EQ(harness.coordinator->OnTurnFailure(t3),
            SegmentCompactionCoordinator::FailureAction::kRebuild);
  const std::optional<SegmentOutcome> later =
      harness.coordinator->BeforeLlm(harness.Call("s", "t3", third, /*recovery=*/true));
  ASSERT_TRUE(later.has_value());
  EXPECT_TRUE(later->replaced);
  EXPECT_EQ(harness.provider->calls(), calls_before);
}

TEST(SegmentCoordinatorTest, AnEmergencyRebuildOfAFixedPrefixOverTheInputLimitIsRefused) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  const SegmentCompactionTokenBudget budget = harness.Budget();
  const std::string big_system = TextOfTokens(budget.provider_input_limit + 1000);
  ar::Context context;
  context.system_prompt = big_system;
  context.messages = {User("first", 1), Reply("answer"), User("next question", 2)};
  const ar::AssistantMessage rejected = Failed(413, "request entity too large");
  SegmentFailure failure;
  failure.session_id = "s";
  failure.turn_id = "t1";
  failure.message = &rejected;
  ASSERT_EQ(harness.coordinator->OnTurnFailure(failure),
            SegmentCompactionCoordinator::FailureAction::kRebuild);
  const std::optional<SegmentOutcome> outcome =
      harness.coordinator->BeforeLlm(harness.Call("s", "t1", context, /*recovery=*/true));
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome->kind, SegmentOutcomeKind::kDefault);
  EXPECT_EQ(outcome->reason, "provider_recovery");
  EXPECT_FALSE(outcome->replaced);
  EXPECT_EQ(harness.EmergencyResults("fixed_prefix_over_limit"),
            std::vector<std::string>{"rebuild/fixed_prefix_over_limit"});
  EXPECT_EQ(harness.provider->calls(), 0);
}

// --- Turn failure (onTurnFailing, spec 3.4 to 3.6) ----------------------------------------------

TEST(SegmentFailureTest, AServerErrorIsResentOnceThenRebuiltThenEndsTheTurn) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  const SegmentCompactionTokenBudget budget = harness.Budget();
  ar::Context context = MakeContext(HistoryOfRequestTokens(budget.foreground.soft_line / 2));
  const ar::AssistantMessage failure = Failed(500, "upstream error");
  SegmentFailure call;
  call.session_id = "s";
  call.turn_id = "t1";
  call.message = &failure;

  EXPECT_EQ(harness.coordinator->OnTurnFailure(call), SegmentCompactionCoordinator::FailureAction::kResend);
  // The resent request fails too: the rebuild is asked for (3.4).
  EXPECT_EQ(harness.coordinator->OnTurnFailure(call), SegmentCompactionCoordinator::FailureAction::kRebuild);
  const std::optional<SegmentOutcome> rebuilt =
      harness.coordinator->BeforeLlm(harness.Call("s", "t1", context, /*recovery=*/true));
  ASSERT_TRUE(rebuilt.has_value());
  EXPECT_TRUE(rebuilt->replaced);
  // One rebuild per Turn: a later failure of the Turn ends it (3.5, 3.6).
  EXPECT_EQ(harness.coordinator->OnTurnFailure(call), SegmentCompactionCoordinator::FailureAction::kContinue);
  EXPECT_EQ(harness.EmergencyResults("resent"), std::vector<std::string>{"resend/resent"});
  // The rebuild's own record settles with the Turn (12.1): nothing is reported before its end.
  EXPECT_TRUE(harness.EmergencyResults("recovered").empty());
  EXPECT_EQ(harness.provider->calls(), 0);
}

TEST(SegmentFailureTest, AFreshTurnGetsItsOwnResend) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  const ar::AssistantMessage failure = Failed(502, "bad gateway");
  SegmentFailure call;
  call.session_id = "s";
  call.message = &failure;
  call.turn_id = "t1";
  EXPECT_EQ(harness.coordinator->OnTurnFailure(call), SegmentCompactionCoordinator::FailureAction::kResend);
  call.turn_id = "t2";
  EXPECT_EQ(harness.coordinator->OnTurnFailure(call), SegmentCompactionCoordinator::FailureAction::kResend);
}

TEST(SegmentFailureTest, AnEarlierRebuildsSegmentLimitEndsTheTurnAsItDoesToday) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  const SegmentCompactionTokenBudget budget = harness.Budget();
  const ar::AssistantMessage failure = Failed(413, "request entity too large");
  SegmentFailure call;
  call.session_id = "s";
  call.message = &failure;
  // t1 rebuilds: its segment is the emergency one, and no Turn has succeeded since (3.5).
  call.turn_id = "t1";
  ar::Context first = MakeContext(HistoryOfRequestTokens(budget.foreground.soft_line / 2));
  EXPECT_EQ(harness.coordinator->OnTurnFailure(call), SegmentCompactionCoordinator::FailureAction::kRebuild);
  ASSERT_TRUE(harness.coordinator->BeforeLlm(harness.Call("s", "t1", first, /*recovery=*/true)).has_value());

  // t2 is refused its rebuild: the limit holds, and the failure ends the Turn.
  call.turn_id = "t2";
  ar::Context second = MakeContext(HistoryOfRequestTokens(budget.foreground.soft_line / 2));
  harness.coordinator->BeforeLlm(harness.Call("s", "t2", second));
  EXPECT_EQ(harness.coordinator->OnTurnFailure(call), SegmentCompactionCoordinator::FailureAction::kContinue);
  EXPECT_EQ(harness.EmergencyResults("limit_reached"),
            std::vector<std::string>{"rebuild/limit_reached"});
  EXPECT_EQ(harness.provider->calls(), 0);
}

TEST(SegmentFailureTest, FailuresTheRebuildDoesNotHandleEndTheTurnAsTheyDo) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  SegmentFailure call;
  call.session_id = "s";
  call.turn_id = "t1";
  // Auth, rate limit, overload and a transport failure are environmental: a new context cannot
  // fix them (spec 2.2).
  for (const ar::AssistantMessage& failure :
       {Failed(401, "bad key"), Failed(429, "rate limited"), Failed(529, "overloaded"),
        Failed(0, "connect failed")}) {
    call.message = &failure;
    call.transport_failure = failure.http_status == 0;
    EXPECT_EQ(harness.coordinator->OnTurnFailure(call),
              SegmentCompactionCoordinator::FailureAction::kContinue);
  }
  EXPECT_TRUE(harness.Traces().empty());
}

TEST(SegmentFailureTest, WithoutTheProfileOrTheRebuildTheFailureIsLeftAlone) {
  const ar::AssistantMessage failure = Failed(500, "upstream error");
  SegmentFailure call;
  call.session_id = "s";
  call.turn_id = "t1";
  call.message = &failure;
  Harness off(AlwaysAnswer(ValidAnswer()), [](CoordinatorOptions& o) { o.profile_enabled = false; });
  EXPECT_EQ(off.coordinator->OnTurnFailure(call), SegmentCompactionCoordinator::FailureAction::kContinue);
  Harness no_rebuild(AlwaysAnswer(ValidAnswer()), [](CoordinatorOptions& o) { o.emergency_rebuild = false; });
  EXPECT_EQ(no_rebuild.coordinator->OnTurnFailure(call), SegmentCompactionCoordinator::FailureAction::kContinue);
  Harness harness(AlwaysAnswer(ValidAnswer()));
  std::atomic<bool> stop{true};
  call.cancel = &stop;
  EXPECT_EQ(harness.coordinator->OnTurnFailure(call), SegmentCompactionCoordinator::FailureAction::kContinue);
  EXPECT_TRUE(harness.Traces().empty());
}

// --- Turn failure classification (spec 2.4, the reference's row table) --------------------------

TEST(SegmentFailureClassificationTest, EveryRowOfTheReferenceTableIsClassified) {
  struct Row {
    int status;
    std::string text;
    FailureCategory category;
    bool resend_first;
    RebuildLevel level;
  };
  const std::vector<Row> rows = {
      // safety: a refusal signal, and a 400 naming a filter.
      {400, "stop_reason: refusal", FailureCategory::kSafety, false, RebuildLevel::kSafety},
      {400, "content policy violation", FailureCategory::kSafety, false, RebuildLevel::kSafety},
      // A 400 whose text names a filter is the safety row; the same words inside a 5xx are not.
      {400, "this prompt was blocked by the safety layer", FailureCategory::kSafety, false,
       RebuildLevel::kSafety},
      {500, "blocked by the safety layer", FailureCategory::kServerError, true,
       RebuildLevel::kTight},
      // context overflow fits at the standard level; a rebuild of the whole history is enough.
      {400, "prompt is too long: 250000 tokens > 200000 maximum", FailureCategory::kContextOverflow,
       false, RebuildLevel::kStandard},
      {400, "invalid params, context window exceeds limit (2013)",
       FailureCategory::kContextOverflow, false, RebuildLevel::kStandard},
      // images and an over-size request drop media at the image level.
      {400, "Too many images in request: 31 > 30", FailureCategory::kImageLimit, false,
       RebuildLevel::kImage},
      {413, "request entity too large", FailureCategory::kRequestTooLarge, false,
       RebuildLevel::kImage},
      {400, "payload_too_large", FailureCategory::kRequestTooLarge, false, RebuildLevel::kImage},
      // a truncated stream and an empty reply fit like a 5xx: resent once, then rebuilt.
      {0, "stream ended without stop_reason: count=12, ms=1008", FailureCategory::kIncompleteStream,
       true, RebuildLevel::kTight},
      {0, "empty response from the provider", FailureCategory::kEmptyResponse, true,
       RebuildLevel::kTight},
      // a bare 400 is its own row; another 4xx is unclassified.
      {400, "bad request", FailureCategory::kBadRequest, false, RebuildLevel::kTight},
      {422, "unprocessable entity", FailureCategory::kUnknown, true, RebuildLevel::kTight},
      {500, "upstream error", FailureCategory::kServerError, true, RebuildLevel::kTight},
      {502, "bad gateway", FailureCategory::kServerError, true, RebuildLevel::kTight},
  };
  for (const Row& row : rows) {
    const ar::AssistantMessage failure = Failed(row.status, row.text);
    SegmentFailure call;
    call.session_id = "s";
    call.turn_id = "t1";
    call.message = &failure;
    const std::optional<FailureClassification> classified = ClassifyFailure(call);
    ASSERT_TRUE(classified.has_value()) << row.text;
    EXPECT_EQ(classified->category, row.category) << row.text;
    EXPECT_EQ(classified->resend_first, row.resend_first) << row.text;
    EXPECT_EQ(classified->level, row.level) << row.text;
    EXPECT_FALSE(classified->excerpt.empty()) << row.text;
  }
}

TEST(SegmentFailureClassificationTest, AReplyTheLoopGuardStoppedIsNotATransportFailure) {
  // The loop guard's error message carries no status; it is a stream-layer failure (unknown row),
  // not the network failure a status-less provider error is.
  const ar::AssistantMessage loop =
      Failed(0, "The reply was stopped: the model's text was stuck in a loop, its last 400 lines");
  SegmentFailure call;
  call.session_id = "s";
  call.turn_id = "t1";
  call.message = &loop;
  const std::optional<FailureClassification> classified = ClassifyFailure(call);
  ASSERT_TRUE(classified.has_value());
  EXPECT_EQ(classified->category, FailureCategory::kUnknown);
  EXPECT_TRUE(classified->resend_first);

  // The same status as a transport failure is environmental.
  call.transport_failure = true;
  EXPECT_FALSE(ClassifyFailure(call).has_value());
}

TEST(SegmentFailureClassificationTest, EnvironmentalFailuresAreLeftToEndTheTurn) {
  for (const ar::AssistantMessage& failure :
       {Failed(401, "bad key"), Failed(403, "forbidden"), Failed(404, "missing"),
        Failed(429, "rate limited"), Failed(529, "overloaded"), Failed(0, "ECONNRESET"),
        Failed(402, "credits exhausted"), Failed(400, "usage limit reached")}) {
    SegmentFailure call;
    call.session_id = "s";
    call.turn_id = "t1";
    call.message = &failure;
    // HTTP status 0 is a transport failure before a status line (`APICallError` without a status).
    call.transport_failure = failure.http_status == 0;
    EXPECT_FALSE(ClassifyFailure(call).has_value()) << failure.error_message.value_or("");
  }
}

TEST(SegmentFailureClassificationTest, ATopicRefusalIsNotRebuilt) {
  // A refusal that names its category is the model declining the topic (dogfood fixes 5.1).
  const ar::AssistantMessage failure =
      Failed(400, "stop_reason: refusal; category: cyber");
  SegmentFailure call;
  call.session_id = "s";
  call.turn_id = "t1";
  call.message = &failure;
  EXPECT_FALSE(ClassifyFailure(call).has_value());
}

TEST(SegmentFailureClassificationTest, TheHostsOwnRejectionsAreHostInternal) {
  SegmentFailure rejected;
  rejected.session_id = "s";
  rejected.turn_id = "t1";
  rejected.kind = SegmentFailureKind::kResponseRejected;
  rejected.reason = "request_media";
  const std::optional<FailureClassification> reason = ClassifyFailure(rejected);
  ASSERT_TRUE(reason.has_value());
  EXPECT_EQ(reason->category, FailureCategory::kHostInternal);
  EXPECT_TRUE(reason->resend_first);

  // The output-limit recovery has its own row.
  SegmentFailure exhausted = rejected;
  exhausted.reason = "output_limit_exhausted";
  const std::optional<FailureClassification> limit = ClassifyFailure(exhausted);
  ASSERT_TRUE(limit.has_value());
  EXPECT_EQ(limit->category, FailureCategory::kOutputLimitExhausted);
  EXPECT_TRUE(limit->resend_first);

  // A history write that failed cannot be recovered: the Turn fails as it does today.
  const ar::AssistantMessage write_failure =
      Failed(0, "before_llm_append_persistence_failed: ENOSPC");
  SegmentFailure call;
  call.session_id = "s";
  call.turn_id = "t1";
  call.message = &write_failure;
  EXPECT_FALSE(ClassifyFailure(call).has_value());

  // The host's own step before a request is host internal.
  const ar::AssistantMessage aborted =
      Failed(0, "before_llm_checkpoint_aborted: stopped");
  SegmentFailure step;
  step.session_id = "s";
  step.turn_id = "t1";
  step.message = &aborted;
  const std::optional<FailureClassification> host = ClassifyFailure(step);
  ASSERT_TRUE(host.has_value());
  EXPECT_EQ(host->category, FailureCategory::kHostInternal);
}

TEST(SegmentFailureTest, ARetriedRebuildThatFailsRestoresTheFailureItReplaced) {
  Harness harness(AlwaysAnswer(ValidAnswer()));
  const SegmentCompactionTokenBudget budget = harness.Budget();
  ar::Context context = MakeContext(HistoryOfRequestTokens(budget.foreground.soft_line / 2));
  const ar::AssistantMessage failure = Failed(500, "upstream error");
  SegmentFailure call;
  call.session_id = "s";
  call.turn_id = "t1";
  call.message = &failure;
  harness.coordinator->BeforeLlm(harness.Call("s", "t1", context));

  ASSERT_EQ(harness.coordinator->OnTurnFailure(call),
            SegmentCompactionCoordinator::FailureAction::kResend);
  ASSERT_EQ(harness.coordinator->OnTurnFailure(call),
            SegmentCompactionCoordinator::FailureAction::kRebuild);
  // The rebuild is asked for but never made: its retry is the one that failed (2.3, 3.7).
  EXPECT_EQ(harness.coordinator->OnTurnFailure(call),
            SegmentCompactionCoordinator::FailureAction::kRestore);
  // The rebuild record settles as failed with the step that failed, and is traced once.
  EXPECT_EQ(harness.EmergencyResults("rebuild_failed"), std::vector<std::string>{"rebuild/rebuild_failed"});
  const std::vector<SegmentTraceEvent> records = harness.EmergencyRecords();
  ASSERT_FALSE(records.empty());
  EXPECT_EQ(records.back().failure_reason, "commit_failed");
  EXPECT_EQ(records.back().event, "bunny.emergency");
  // The Turn's later failures are its own.
  EXPECT_EQ(harness.coordinator->OnTurnFailure(call),
            SegmentCompactionCoordinator::FailureAction::kContinue);
}

TEST(SegmentFailureTest, ACommittedRebuildRecordsRecoveredOnlyWhenTheTurnSucceeds) {
  int metrics = 0;
  Harness harness(AlwaysAnswer(ValidAnswer()), [&metrics](CoordinatorOptions& options) {
    options.metric = [&metrics](const SegmentMetricEvent& event) {
      if (event.name == "bunny_emergency_rebuild_total") ++metrics;
    };
  });
  const SegmentCompactionTokenBudget budget = harness.Budget();
  ar::Context context = MakeContext(HistoryOfRequestTokens(budget.foreground.soft_line / 2));
  const ar::AssistantMessage failure = Failed(413, "request entity too large");
  SegmentFailure call;
  call.session_id = "s";
  call.turn_id = "t1";
  call.message = &failure;
  harness.coordinator->BeforeLlm(harness.Call("s", "t1", context));
  ASSERT_EQ(harness.coordinator->OnTurnFailure(call),
            SegmentCompactionCoordinator::FailureAction::kRebuild);
  ASSERT_TRUE(
      harness.coordinator->BeforeLlm(harness.Call("s", "t1", context, /*recovery=*/true)).has_value());
  // Nothing is recorded before the Turn settles.
  EXPECT_TRUE(harness.EmergencyResults("recovered").empty());
  EXPECT_EQ(metrics, 0);

  SegmentCall done = harness.Call("s", "t1", context);
  done.turn_completed = true;
  harness.coordinator->EndTurn(done);
  const std::vector<SegmentTraceEvent> records = harness.EmergencyRecords();
  ASSERT_EQ(records.size(), 1u);
  EXPECT_EQ(records.front().action, "rebuild");
  EXPECT_EQ(records.front().result, "recovered");
  EXPECT_EQ(records.front().category, "request_too_large");
  EXPECT_TRUE(records.front().affinity_rotated);
  EXPECT_EQ(metrics, 1);
}

}  // namespace mcode::agent_modules::segment_compaction
