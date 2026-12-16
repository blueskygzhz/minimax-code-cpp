#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "agent-extension/api.h"
#include "agent-modules/system-reminder/providers.h"
#include "agent-extension/context_manager.h"
#include "agent-extension/output_limit_recovery.h"
#include "agent-extension/permission.h"
#include "agent-extension/request_media.h"
#include "agent-extension/runaway_guard.h"
#include "agent-extension/session_report.h"
#include "agent-extension/skills.h"
#include "agent-extension/source_reference.h"
#include "agent-extension/system_reminder.h"
#include "agent-extension/terminal_response_recovery.h"
#include "agent-extension/tool_output_budget.h"
#include "agent-modules/context-manager/token_estimator.h"

namespace mcode::agent_extension {
namespace fs = std::filesystem;
namespace permission = mcode::agent_modules::permission;

namespace {

TurnCtx Turn(const std::string& turn_id = "turn-1") {
  TurnCtx turn;
  turn.session_id = "session-1";
  turn.turn_id = turn_id;
  return turn;
}

agent_runtime::AssistantMessage Message(agent_runtime::StopReason stop,
                                        std::vector<agent_runtime::ContentBlock> content) {
  agent_runtime::AssistantMessage message;
  message.stop_reason = stop;
  message.content = std::move(content);
  return message;
}

agent_runtime::ToolResultMessage Result(const std::string& name, const std::string& text,
                                        bool is_error = false) {
  agent_runtime::ToolResultMessage result;
  result.tool_call_id = name + "-id";
  result.tool_name = name;
  result.text = text;
  result.is_error = is_error;
  return result;
}

LlmDecision AfterLlm(ExtensionSet& set, const TurnCtx& turn,
                     const agent_runtime::AssistantMessage& message, int step = 1) {
  return set.AfterLlmCall(AfterLlmCallEvent{turn, &message, step});
}

}  // namespace

TEST(ExtensionSetTest, FirstBlockingToolDecisionShortCircuits) {
  ExtensionSet set;
  int later_calls = 0;
  set.Add(AgentExtension{"first", "", [](ExtensionApi& api) {
                           api.BeforeToolCallHandler(
                               [](ToolCallCtx&) { return ToolDecision::Block("nope"); });
                         }});
  set.Add(AgentExtension{"second", "", [&later_calls](ExtensionApi& api) {
                           api.BeforeToolCallHandler([&later_calls](ToolCallCtx&) {
                             ++later_calls;
                             return ToolDecision::Allow();
                           });
                         }});
  nlohmann::json args = nlohmann::json::object();
  ToolCallCtx ctx;
  ctx.turn = Turn();
  ctx.tool_name = "bash";
  ctx.args = &args;
  const ToolDecision decision = set.BeforeToolCall(ctx);
  EXPECT_TRUE(decision.block);
  EXPECT_EQ(decision.reason, "nope");
  EXPECT_EQ(later_calls, 0);
}

TEST(ExtensionSetTest, AfterToolCallReplacementsChain) {
  ExtensionSet set;
  set.Add(AgentExtension{"a", "", [](ExtensionApi& api) {
                           api.AfterToolCallHandler(
                               [](const ToolCallCtx&, const std::string& text, bool)
                                   -> std::optional<std::string> { return text + "+a"; });
                         }});
  set.Add(AgentExtension{"b", "", [](ExtensionApi& api) {
                           api.AfterToolCallHandler(
                               [](const ToolCallCtx&, const std::string& text, bool)
                                   -> std::optional<std::string> { return text + "+b"; });
                         }});
  ToolCallCtx ctx;
  ctx.tool_name = "read";
  EXPECT_EQ(set.AfterToolCall(ctx, "x", false), std::optional<std::string>("x+a+b"));
}

TEST(TerminalRecoveryTest, OneEmptyAfterToolsRetriesThenFailsVisibly) {
  ExtensionSet set;
  set.Add(TerminalResponseRecoveryExtension({}));
  const TurnCtx turn = Turn();

  // Tools succeeded, then the model answers with nothing.
  set.StepEnd(StepEndEvent{turn, {Result("read", "ok")}, {nlohmann::json::object()}, false});
  const agent_runtime::AssistantMessage empty =
      Message(agent_runtime::StopReason::kStop, {});
  LlmDecision first = AfterLlm(set, turn, empty);
  EXPECT_EQ(first.kind, LlmDecisionKind::kRetry);
  EXPECT_EQ(first.reason, "terminal_empty");
  EXPECT_FALSE(first.prompt.empty());

  // The retry is also empty: the turn fails rather than reporting a blank success.
  LlmDecision second = AfterLlm(set, turn, empty);
  EXPECT_EQ(second.kind, LlmDecisionKind::kFail);
  EXPECT_EQ(second.reason, "terminal_empty");
}

TEST(TerminalRecoveryTest, VisibleTextAfterRetryRecovers) {
  ExtensionSet set;
  set.Add(TerminalResponseRecoveryExtension({}));
  const TurnCtx turn = Turn();
  set.StepEnd(StepEndEvent{turn, {Result("read", "ok")}, {nlohmann::json::object()}, false});
  AfterLlm(set, turn, Message(agent_runtime::StopReason::kStop, {}));
  const agent_runtime::AssistantMessage answer =
      Message(agent_runtime::StopReason::kStop, {agent_runtime::TextBlock{"done"}});
  EXPECT_EQ(AfterLlm(set, turn, answer).kind, LlmDecisionKind::kContinue);
}

TEST(OutputLimitTest, ReasoningCutOffIsContinuedNotRetried) {
  agent_runtime::AssistantMessage cut =
      Message(agent_runtime::StopReason::kLength, {agent_runtime::ThinkingBlock{"thinking"}});
  const OutputLimitDecision decision = DecideOutputLimitRecovery(cut, 0, 3);
  EXPECT_EQ(decision.kind, OutputLimitDecisionKind::kContinue);
  EXPECT_EQ(decision.attempts, 1);
  EXPECT_FALSE(decision.truncated_tool_call);
}

TEST(OutputLimitTest, ToolCallCutOffIsRetriedAndExhaustsAtTheLimit) {
  agent_runtime::AssistantMessage cut = Message(
      agent_runtime::StopReason::kLength,
      {agent_runtime::ToolCallBlock{"c1", "write", nlohmann::json::object()}});
  const OutputLimitDecision retry = DecideOutputLimitRecovery(cut, 0, 2);
  EXPECT_EQ(retry.kind, OutputLimitDecisionKind::kRetry);
  EXPECT_TRUE(retry.truncated_tool_call);
  EXPECT_EQ(DecideOutputLimitRecovery(cut, 2, 2).kind, OutputLimitDecisionKind::kExhausted);
}

TEST(OutputLimitTest, RecoveredOnlyAfterAnAttemptAndASettledReply) {
  const agent_runtime::AssistantMessage answer =
      Message(agent_runtime::StopReason::kStop, {agent_runtime::TextBlock{"hi"}});
  EXPECT_EQ(DecideOutputLimitRecovery(answer, 0, 3).kind, OutputLimitDecisionKind::kNone);
  EXPECT_EQ(DecideOutputLimitRecovery(answer, 1, 3).kind, OutputLimitDecisionKind::kRecovered);
}

TEST(ToolOutputBudgetTest, SmallOutputIsLeftAlone) {
  ToolOutputBudgetExtensionOptions options;
  options.max_inline_bytes = 100;
  ExtensionSet set;
  set.Add(ToolOutputBudgetExtension(options));
  ToolCallCtx ctx;
  ctx.tool_name = "bash";
  EXPECT_FALSE(set.AfterToolCall(ctx, std::string(50, 'a'), false).has_value());
}

TEST(ToolOutputBudgetTest, LargeOutputBecomesAReceiptWithTheArtifact) {
  ToolOutputBudgetExtensionOptions options;
  options.max_inline_bytes = 100;
  options.write_artifact = [](const ToolOutputArtifactInput&) {
    return std::optional<ToolOutputArtifact>(ToolOutputArtifact{"file:/tmp/a.txt"});
  };
  ExtensionSet set;
  set.Add(ToolOutputBudgetExtension(options));
  nlohmann::json args{{"pattern", "needle"}, {"path", "src"}};
  ToolCallCtx ctx;
  ctx.tool_name = "grep";
  ctx.args = &args;
  const std::optional<std::string> receipt =
      set.AfterToolCall(ctx, std::string(500, 'x'), false);
  ASSERT_TRUE(receipt.has_value());
  EXPECT_NE(receipt->find("[Tool output externalized"), std::string::npos);
  EXPECT_NE(receipt->find("Artifact: file:/tmp/a.txt"), std::string::npos);
  EXPECT_NE(receipt->find("Source: pattern=\"needle\"; path=\"src\""), std::string::npos);
  EXPECT_NE(receipt->find("Do not treat this receipt as evidence.]"), std::string::npos);
}

TEST(ToolOutputBudgetTest, ReceiptNamesTheSourceLikeTheReference) {
  nlohmann::json args{{"query", "  two\n\n words  "}};
  ToolOutputArtifact artifact{"file:/tmp/a.txt", "chunked_jsonl_v1"};
  const std::string receipt = RenderExternalizedReceipt(artifact, "web_search", args, true);
  EXPECT_EQ(receipt.rfind("[Tool output externalized\nTool: web_search\n"
                          "Source: query=\"two words\"\nResult: error\n"
                          "Artifact: file:/tmp/a.txt\n"
                          "Artifact format: chunked JSONL; concatenate each chunk row's text field "
                          "in index order.\n\n",
                          0),
            0u);
  EXPECT_EQ(receipt.back(), ']');
  // A source line longer than 256 bytes keeps 253 bytes and an ellipsis: `url="` then u's.
  nlohmann::json long_args{{"url", std::string(300, 'u')}};
  const std::string long_receipt =
      RenderExternalizedReceipt(ToolOutputArtifact{"file:/a"}, "web_fetch", long_args, false);
  EXPECT_NE(long_receipt.find("Source: url=\"" + std::string(248, 'u') + "\xE2\x80\xA6\n"),
            std::string::npos);
}

TEST(ToolOutputBudgetTest, PerToolLimitSensitivityAndReadAvailability) {
  ToolOutputBudgetExtensionOptions options;
  options.max_inline_bytes = 100;
  options.per_tool_max_inline_bytes = {{"bash", 10}};
  options.sensitive_tools = {"bash"};
  bool sensitive_seen = false;
  options.write_artifact = [&sensitive_seen](const ToolOutputArtifactInput& input) {
    sensitive_seen = input.sensitive;
    return std::optional<ToolOutputArtifact>(ToolOutputArtifact{"file:/a"});
  };
  ExtensionSet set;
  set.Add(ToolOutputBudgetExtension(options));
  ToolCallCtx bash;
  bash.tool_name = "bash";
  // 50 bytes: over the per-tool limit of 10 although under the shared 100.
  EXPECT_TRUE(set.AfterToolCall(bash, std::string(50, 'a'), false).has_value());
  EXPECT_TRUE(sensitive_seen);
  ToolCallCtx read;
  read.tool_name = "read";
  EXPECT_FALSE(set.AfterToolCall(read, std::string(50, 'a'), false).has_value());

  ToolOutputBudgetExtensionOptions without_read;
  without_read.max_inline_bytes = 10;
  without_read.read_tool_available = false;
  without_read.write_artifact = [](const ToolOutputArtifactInput&) {
    return std::optional<ToolOutputArtifact>(ToolOutputArtifact{"file:/a"});
  };
  ExtensionSet no_read;
  no_read.Add(ToolOutputBudgetExtension(without_read));
  EXPECT_FALSE(no_read.AfterToolCall(bash, std::string(50, 'a'), false).has_value());
}

TEST(ToolOutputBudgetTest, ReadFormatAddsTheChunkedInstructionOnlyWhenDeclared) {
  const std::string plain = RenderExternalizedReceipt(ToolOutputArtifact{"file:/a"}, "bash",
                                                      nlohmann::json(), false);
  EXPECT_EQ(plain.find("Artifact format"), std::string::npos);
  EXPECT_NE(plain.find("Artifact: file:/a\n\nRecover"), std::string::npos);
}

TEST(ToolOutputBudgetTest, HeadTailPreviewCutsOnCodePointBoundaries) {
  // Budget 3: two bytes of head (one `é`) and one byte of tail, which is too small for `é`.
  EXPECT_EQ(HeadTailPreview("ééé", 3, "|"), "é|");
  EXPECT_EQ(HeadTailPreview("abcdefgh", 4, "|"), "ab|gh");
  EXPECT_EQ(HeadTailPreview("abcde", 3, "|"), "ab|e");
}

TEST(ToolOutputBudgetTest, FallbackRepeatsTheTextWhenThePreviewBudgetCoversIt) {
  // Reference behaviour (tool-output-budget.ts): when each half of the budget covers the
  // whole text, head and tail both take all of it, so the preview is text + notice + text.
  EXPECT_EQ(HeadTailPreview("abc", 10, "|"), "abc|abc");
  // A 60-byte text with a 100-byte budget is not covered: each half keeps 50 bytes.
  EXPECT_EQ(HeadTailPreview(std::string(60, 'z'), 100, "|"),
            std::string(50, 'z') + "|" + std::string(50, 'z'));
  ToolOutputBudgetExtensionOptions options;
  options.max_inline_bytes = 10;
  options.fallback_preview_bytes = 100;
  options.write_artifact = [](const ToolOutputArtifactInput&) {
    return std::optional<ToolOutputArtifact>();
  };
  ExtensionSet set;
  set.Add(ToolOutputBudgetExtension(options));
  ToolCallCtx ctx;
  ctx.tool_name = "bash";
  const std::string text(40, 'z');
  const std::optional<std::string> preview = set.AfterToolCall(ctx, text, false);
  ASSERT_TRUE(preview.has_value());
  const std::string notice =
      "\n\n[tool output truncated: 40 bytes; artifact persistence failed]\n\n";
  EXPECT_EQ(*preview, text + notice + text);
}

TEST(ToolOutputBudgetTest, FallbackDefaultsToTheSmallerOfTheLimitAndTwoKiB) {
  ToolOutputBudgetExtensionOptions options;
  options.max_inline_bytes = 100;
  options.write_artifact = [](const ToolOutputArtifactInput&) {
    return std::optional<ToolOutputArtifact>();
  };
  ExtensionSet set;
  set.Add(ToolOutputBudgetExtension(options));
  ToolCallCtx ctx;
  ctx.tool_name = "bash";
  const std::string text = std::string(60, 'a') + std::string(60, 'b');
  const std::optional<std::string> preview = set.AfterToolCall(ctx, text, false);
  ASSERT_TRUE(preview.has_value());
  // The default preview budget is the 100-byte limit: 50 head bytes and 50 tail bytes.
  EXPECT_EQ(preview->substr(0, 50), std::string(50, 'a'));
  EXPECT_EQ(preview->substr(preview->size() - 50), std::string(50, 'b'));
  EXPECT_THROW(
      [] {
        ToolOutputBudgetExtensionOptions invalid;
        invalid.max_inline_bytes = 0;
        ToolOutputBudgetExtension(invalid);
      }(),
      std::invalid_argument);
}

TEST(WebSearchContentBudgetTest, LargePagesGetAnArtifactAndAHeadTailPreview) {
  WebSearchContentBudgetExtensionOptions options;
  options.max_content_bytes = 20;
  std::vector<std::string> parts;
  options.write_artifact = [&parts](const ToolOutputArtifactInput& input) {
    parts.push_back(input.part);
    return std::optional<ToolOutputArtifact>(ToolOutputArtifact{"file:/" + input.part});
  };
  ExtensionSet set;
  set.Add(WebSearchContentBudgetExtension(options));
  ToolCallCtx ctx;
  ctx.tool_name = "web_search";
  const std::string text =
      R"({"query":"q","results":[{"title":"t","content":"0123456789012345678901234567"},)"
      R"({"title":"u","content":"short"}]})";
  const std::optional<std::string> replaced = set.AfterToolCall(ctx, text, false);
  ASSERT_TRUE(replaced.has_value());
  EXPECT_EQ(parts, (std::vector<std::string>{"result-01", "result-02"}));
  const nlohmann::json payload = nlohmann::json::parse(*replaced);
  const nlohmann::json& first = payload["results"][0];
  EXPECT_EQ(first["content_file"], "file:/result-01");
  EXPECT_NE(first["content"].get<std::string>().find("middle omitted. Full content: content_file]"),
            std::string::npos);
  // Every page names its artifact; only the large one is cut.
  EXPECT_EQ(payload["results"][1]["content"], "short");
  EXPECT_EQ(payload["results"][1]["content_file"], "file:/result-02");
  // Field order: `content_file` sits right after `content`, before the next page.
  const std::size_t content_at = replaced->find("\"content\":");
  EXPECT_LT(content_at, replaced->find("\"content_file\""));
  EXPECT_LT(replaced->find("\"content_file\""), replaced->find("\"title\": \"u\""));
}

TEST(WebSearchContentBudgetTest, OtherToolsErrorsAndFailedWritesKeepTheResult) {
  WebSearchContentBudgetExtensionOptions options;
  options.max_content_bytes = 4;
  options.write_artifact = [](const ToolOutputArtifactInput&) -> std::optional<ToolOutputArtifact> {
    return std::nullopt;
  };
  ExtensionSet set;
  set.Add(WebSearchContentBudgetExtension(options));
  const std::string text = R"({"results":[{"content":"0123456789"}]})";
  ToolCallCtx other;
  other.tool_name = "bash";
  EXPECT_FALSE(set.AfterToolCall(other, text, false).has_value());
  ToolCallCtx search;
  search.tool_name = "web_search";
  EXPECT_FALSE(set.AfterToolCall(search, text, true).has_value());
  EXPECT_FALSE(set.AfterToolCall(search, text, false).has_value());
  EXPECT_THROW(
      [] {
        WebSearchContentBudgetExtensionOptions invalid;
        invalid.max_content_bytes = 0;
        WebSearchContentBudgetExtension(invalid);
      }(),
      std::invalid_argument);
}

TEST(ToolOutputBudgetTest, FailedPersistenceKeepsAHeadTailPreview) {
  ToolOutputBudgetExtensionOptions options;
  options.max_inline_bytes = 100;
  options.fallback_preview_bytes = 20;
  options.write_artifact = [](const ToolOutputArtifactInput&) -> std::optional<ToolOutputArtifact> {
    return std::nullopt;
  };
  ExtensionSet set;
  set.Add(ToolOutputBudgetExtension(options));
  ToolCallCtx ctx;
  ctx.tool_name = "bash";
  const std::string text = std::string(300, 'h') + std::string(300, 't');
  const std::optional<std::string> preview = set.AfterToolCall(ctx, text, false);
  ASSERT_TRUE(preview.has_value());
  EXPECT_NE(preview->find("artifact persistence failed"), std::string::npos);
  EXPECT_EQ(preview->substr(0, 10), std::string(10, 'h'));
}

namespace {

agent_modules::skills::Winner SkillWinner(const std::string& name, const std::string& description,
                                          agent_modules::skills::SourceKind kind =
                                              agent_modules::skills::SourceKind::kGlobal) {
  agent_modules::skills::Entry entry;
  entry.name = name;
  entry.description = description;
  entry.first_description_line = description;
  entry.root_kind = kind;
  return agent_modules::skills::Winner{entry, {}};
}

std::int64_t DescriptionCost(const std::string& description) {
  return agent_modules::context_manager::EstimateTextTokens(": " + description);
}

}  // namespace

TEST(SkillsCatalogTest, DescriptionsKeepUsageThenFreshThenBuiltinThenNameOrder) {
  const std::string long_description(400, 'd');
  // A budget of one long description plus a margin: exactly one of three is kept.
  SkillRenderOptions options;
  options.context_window_tokens = (DescriptionCost(long_description) + 10) * 50;
  agent_modules::skills::Snapshot snapshot;
  snapshot.winners = {SkillWinner("alpha", long_description), SkillWinner("beta", long_description),
                      SkillWinner("gamma", long_description)};

  const std::string by_name = RenderAvailableSkillsCatalog(snapshot, options);
  EXPECT_NE(by_name.find("listed by name only"), std::string::npos);
  EXPECT_NE(by_name.find("- alpha: " + long_description), std::string::npos);
  EXPECT_NE(by_name.find("- beta\n"), std::string::npos);

  SkillRenderOptions used = options;
  used.now_ms = 100 * 24LL * 3600 * 1000;
  used.usage["gamma"] = SkillUsage{3, *used.now_ms, std::nullopt};
  const std::string by_usage = RenderAvailableSkillsCatalog(snapshot, used);
  EXPECT_NE(by_usage.find("- gamma: " + long_description), std::string::npos);
  EXPECT_NE(by_usage.find("- alpha\n"), std::string::npos);

  // Decay: 30 days halves the score, so a recent single use beats an old triple use.
  SkillRenderOptions decayed = options;
  decayed.now_ms = 200 * 24LL * 3600 * 1000;
  decayed.usage["gamma"] = SkillUsage{3, decayed.now_ms.value() - 90LL * 24 * 3600 * 1000, {}};
  decayed.usage["beta"] = SkillUsage{1, decayed.now_ms.value(), {}};
  const std::string decay_order = RenderAvailableSkillsCatalog(snapshot, decayed);
  EXPECT_NE(decay_order.find("- beta: " + long_description), std::string::npos);

  // A never-used Skill first seen within 7 days is protected over older ones.
  SkillRenderOptions fresh = options;
  fresh.now_ms = 50 * 24LL * 3600 * 1000;
  fresh.usage["gamma"] = SkillUsage{0, 0, *fresh.now_ms - 2LL * 24 * 3600 * 1000};
  fresh.usage["alpha"] = SkillUsage{0, 0, *fresh.now_ms - 30LL * 24 * 3600 * 1000};
  const std::string fresh_order = RenderAvailableSkillsCatalog(snapshot, fresh);
  EXPECT_NE(fresh_order.find("- gamma: " + long_description), std::string::npos);

  // Without usage the builtin tier comes before the name.
  agent_modules::skills::Snapshot builtin;
  builtin.winners = {SkillWinner("alpha", long_description), SkillWinner("beta", long_description,
                                 agent_modules::skills::SourceKind::kBuiltin)};
  const std::string tier_order = RenderAvailableSkillsCatalog(builtin, options);
  EXPECT_NE(tier_order.find("- beta: " + long_description), std::string::npos);
  EXPECT_NE(tier_order.find("- alpha\n"), std::string::npos);
}

TEST(SkillsCatalogTest, PluginSkillsOfTheOfficeSetShareTheBuiltinTier) {
  const std::string long_description(400, 'p');
  SkillRenderOptions options;
  options.context_window_tokens = (DescriptionCost(long_description) + 10) * 50;
  agent_modules::skills::Snapshot snapshot;
  snapshot.winners = {SkillWinner("alpha", long_description),
                      SkillWinner("pdf:pdf", long_description)};
  const std::string body = RenderAvailableSkillsCatalog(snapshot, options);
  EXPECT_NE(body.find("- pdf:pdf: " + long_description), std::string::npos);
  EXPECT_NE(body.find("- alpha\n"), std::string::npos);
}

TEST(SkillsCatalogTest, ProtectedDescriptionsAreWholeAndOthersAreCappedAtOneKiloPoint) {
  const std::string long_text(1500, 'x');
  agent_modules::skills::Snapshot snapshot;
  snapshot.winners = {SkillWinner("minimax-code-product", long_text),
                      SkillWinner("plain", long_text)};
  const std::string body = RenderAvailableSkillsCatalog(snapshot, SkillRenderOptions{});
  EXPECT_NE(body.find("- minimax-code-product: " + long_text + "\n"), std::string::npos);
  EXPECT_NE(body.find("- plain: " + std::string(1024, 'x')), std::string::npos);
  EXPECT_EQ(body.find("- plain: " + std::string(1025, 'x')), std::string::npos);
}

TEST(SkillsCatalogTest, NamesOrderLikeIcuLocaleCompare) {
  // `localeCompare` (ICU root collation) order of these names, produced by node 14 and
  // fed in reverse. Protected Skills are excluded: they always list first.
  const std::vector<std::string> expected = {
      "a_b",
      "a-b",
      "a,b",
      "a;b",
      "a!b",
      "a?b",
      "a'b",
      "a\"b",
      "a(b)",
      "a[b]",
      "a{b}",
      "a@b",
      "a*b",
      "a/b",
      "a&b",
      "a#b",
      "a%b",
      "a`b",
      "a^b",
      "a+b",
      "a<b",
      "a=b",
      "a|b",
      "a~b",
      "alpha",
      "Beta",
      "excel:xlsx",
      "g_a",
      "g-a",
      "ga",
      "ga1",
      "gamma",
      "gaMma",
      "Gamma",
      "pdf:pdf",
      "ppt:pptx",
      "tool_2",
      "tool-2",
      "tool1",
      "Tool1",
      "tool10",
      "word:docx",
      "x y",
      "x:y",
      "x.y",
      "x$",
      "xa",
      "xA",
      "xy",
      "zeta",
      "Zeta",
  };
  const std::vector<std::string> fed = {
      "a^b",
      "a`b",
      "a\"b",
      "a'b",
      "a;b",
      "a,b",
      "a?b",
      "a!b",
      "a~b",
      "a|b",
      "a<b",
      "a=b",
      "a+b",
      "a%b",
      "a#b",
      "a&b",
      "a/b",
      "a*b",
      "a@b",
      "a{b}",
      "a[b]",
      "a(b)",
      "Tool1",
      "tool1",
      "tool10",
      "tool_2",
      "tool-2",
      "Gamma",
      "gaMma",
      "gamma",
      "ga1",
      "ga",
      "g-a",
      "g_a",
      "xy",
      "xA",
      "xa",
      "x$",
      "x.y",
      "x:y",
      "x y",
      "zeta",
      "Zeta",
      "a-b",
      "a_b",
      "alpha",
      "Beta",
      "word:docx",
      "ppt:pptx",
      "pdf:pdf",
      "excel:xlsx",
  };
  agent_modules::skills::Snapshot snapshot;
  for (const std::string& name : fed) snapshot.winners.push_back(SkillWinner(name, ""));
  std::string want;
  for (const std::string& name : expected) want += (want.empty() ? "" : "\n") + ("- " + name);
  EXPECT_EQ(RenderAvailableSkillsCatalog(snapshot, SkillRenderOptions{}), want);
}

TEST(SkillsCatalogTest, DescriptionsAreWhitespaceNormalized) {
  agent_modules::skills::Snapshot snapshot;
  snapshot.winners = {SkillWinner("Beta", "two\n  words"), SkillWinner("alpha", "one")};
  const std::string body = RenderAvailableSkillsCatalog(snapshot, SkillRenderOptions{});
  EXPECT_EQ(body, "- alpha: one\n- Beta: two words");
}

TEST(SkillsCatalogTest, ProtectedSkillsFirstAndNameOnlyWhenOverBudget) {
  agent_modules::skills::Snapshot snapshot;
  auto add = [&snapshot](const std::string& name, const std::string& description) {
    snapshot.winners.push_back(SkillWinner(name, description));
  };
  add("zeta", "last alphabetically");
  add("minimax-code-product", "protected description");
  add("alpha", "first alphabetically");

  const std::string catalog = RenderAvailableSkillsCatalog(snapshot, SkillRenderOptions{});
  EXPECT_LT(catalog.find("- minimax-code-product: protected description"),
            catalog.find("- alpha: first alphabetically"));
  EXPECT_LT(catalog.find("- alpha: first alphabetically"), catalog.find("- zeta:"));

  SkillRenderOptions tight;
  tight.context_window_tokens = 40;  // 0.8 tokens of budget: every non-protected drops.
  const std::string dropped = RenderAvailableSkillsCatalog(snapshot, tight);
  EXPECT_NE(dropped.find("listed by name only"), std::string::npos);
  EXPECT_NE(dropped.find("- alpha\n"), std::string::npos);
  EXPECT_NE(dropped.find("- minimax-code-product: protected description"), std::string::npos);
}

TEST(SkillsCatalogTest, RendererEmitsOnlyTheBody) {
  agent_modules::skills::Snapshot snapshot;
  agent_modules::skills::Entry entry;
  entry.name = "pdf";
  entry.description = "reads pdfs";
  entry.first_description_line = "reads pdfs";
  snapshot.winners.push_back(agent_modules::skills::Winner{entry, {}});
  const std::string body = RenderAvailableSkillsCatalog(snapshot, SkillRenderOptions{});
  EXPECT_EQ(body, "- pdf: reads pdfs");
}

TEST(SourceReferenceTest, AdaptersNameFilesUrlsAndMcpServers) {
  ToolSourceAdapterInput read_input;
  read_input.tool_name = "read";
  read_input.args = nlohmann::json{{"path", "/work/a.cc"}};
  const std::vector<ToolSourceReference> files = FileSourceAdapter()(read_input);
  ASSERT_EQ(files.size(), 1u);
  EXPECT_EQ(files[0].type, "file");
  EXPECT_EQ(files[0].name, "a.cc");
  EXPECT_EQ(files[0].path, "/work/a.cc");

  ToolSourceAdapterInput temp_input;
  temp_input.tool_name = "read";
  temp_input.args = nlohmann::json{{"path", "/tmp/scratch.txt"}};
  EXPECT_TRUE(FileSourceAdapter()(temp_input).empty());

  ToolSourceAdapterInput web_input;
  web_input.tool_name = "web_fetch";
  web_input.args = nlohmann::json{{"url", "https://example.com/x"}};
  web_input.result_text = "see https://example.com/y ok";
  const std::vector<ToolSourceReference> web = WebSourceAdapter()(web_input);
  ASSERT_EQ(web.size(), 2u);
  EXPECT_EQ(web[0].url, "https://example.com/x");
  EXPECT_EQ(web[1].url, "https://example.com/y");

  ToolSourceAdapterInput mcp_input;
  mcp_input.tool_name = "mcp__files__read";
  const std::vector<ToolSourceReference> mcp = McpSourceAdapter()(mcp_input);
  ASSERT_EQ(mcp.size(), 1u);
  EXPECT_EQ(mcp[0].type, "mcp");
  EXPECT_EQ(mcp[0].name, "files");
  EXPECT_EQ(mcp[0].tool_name, "read");
}

TEST(SourceReferenceTest, ExtensionReportsReferencesAndNeverChangesTheText) {
  std::vector<ToolSourceReference> seen;
  SourceReferenceExtensionOptions options;
  options.on_references = [&seen](const std::vector<ToolSourceReference>& references) {
    seen = references;
  };
  ExtensionSet set;
  set.Add(SourceReferenceExtension(options));
  nlohmann::json args{{"path", "/work/a.cc"}};
  ToolCallCtx ctx;
  ctx.tool_name = "read";
  ctx.args = &args;
  EXPECT_FALSE(set.AfterToolCall(ctx, "text", false).has_value());
  ASSERT_EQ(seen.size(), 1u);
  EXPECT_EQ(seen[0].tool_call_id, "");
}

TEST(PermissionExtensionTest, DenyBlocksAndAllowPasses) {
  PermissionExtensionOptions options;
  options.decide = [](const PermissionToolCallSummary& summary) {
    permission::Decision decision;
    decision.behavior = summary.tool_name == "bash" ? permission::Behavior::kDeny
                                                    : permission::Behavior::kAllow;
    decision.reason = "rule";
    return decision;
  };
  ExtensionSet set;
  set.Add(PermissionExtension(options));
  nlohmann::json args = nlohmann::json::object();
  ToolCallCtx bash;
  bash.tool_name = "bash";
  bash.args = &args;
  const ToolDecision denied = set.BeforeToolCall(bash);
  EXPECT_TRUE(denied.block);
  EXPECT_TRUE(denied.permission_blocked);
  EXPECT_EQ(denied.reason, "rule");

  ToolCallCtx read;
  read.tool_name = "read";
  read.args = &args;
  EXPECT_FALSE(set.BeforeToolCall(read).block);
}

TEST(PermissionExtensionTest, AskResolvedByTheHostIsRemapped) {
  PermissionExtensionOptions options;
  options.decide = [](const PermissionToolCallSummary&) {
    permission::Decision decision;
    decision.behavior = permission::Behavior::kAsk;
    return decision;
  };
  options.on_ask = [](const permission::Decision&, const PermissionToolCallSummary&)
      -> std::optional<permission::Decision> {
    permission::Decision approved;
    approved.behavior = permission::Behavior::kAllow;
    return approved;
  };
  ExtensionSet set;
  set.Add(PermissionExtension(options));
  nlohmann::json args = nlohmann::json::object();
  ToolCallCtx ctx;
  ctx.tool_name = "write";
  ctx.args = &args;
  EXPECT_FALSE(set.BeforeToolCall(ctx).block);
}

TEST(RunawayGuardExtensionTest, ThirdIdenticalStepSteersOnce) {
  RunawayGuardExtensionOptions options;
  options.remind_after_occurrences = 3;
  ExtensionSet set;
  set.Add(RunawayGuardExtension(options));
  const TurnCtx turn = Turn("turn-guard");
  auto step = [&](const std::string& id) {
    return set.StepEnd(StepEndEvent{turn, {Result("bash", "same output")},
                                    {nlohmann::json{{"command", "ls"}}}, false});
  };
  EXPECT_TRUE(step("1").empty());
  EXPECT_TRUE(step("2").empty());
  const std::vector<std::string> steering = step("3");
  ASSERT_EQ(steering.size(), 1u);
  EXPECT_NE(steering[0].find("[runaway guard]"), std::string::npos);
  EXPECT_TRUE(step("4").empty());  // one steering reminder per Turn
}

TEST(RunawayGuardExtensionTest, ErrorFamiliesUseStructuredCodesAndActionIdentity) {
  RunawayGuardExtensionOptions options;
  options.remind_after_occurrences = 3;

  ExtensionSet probing;
  probing.Add(RunawayGuardExtension(options));
  const TurnCtx turn = Turn("guard-error-probe");
  for (int index = 1; index <= 3; ++index) {
    auto result = Result("bash", "Permission denied for path " + std::to_string(index), true);
    result.tool_call_id = "probe-" + std::to_string(index);
    EXPECT_TRUE(probing.StepEnd(StepEndEvent{
        turn, {result}, {nlohmann::json{{"command", "cat file-" + std::to_string(index)}}},
        false, {}, {"EACCES"}}).empty());
  }

  ExtensionSet repeated;
  repeated.Add(RunawayGuardExtension(options));
  const TurnCtx repeated_turn = Turn("guard-error-code");
  std::vector<std::string> steering;
  for (int index = 1; index <= 3; ++index) {
    auto result = Result("bash", "Permission denied at attempt " + std::to_string(index), true);
    result.tool_call_id = "same-" + std::to_string(index);
    steering = repeated.StepEnd(StepEndEvent{
        repeated_turn, {result}, {nlohmann::json{{"command", "cat protected.txt"}}}, false,
        {}, {"EACCES"}});
  }
  ASSERT_EQ(steering.size(), 1u);
  EXPECT_NE(steering[0].find("same tool error family"), std::string::npos);

  ExtensionSet changed_code;
  changed_code.Add(RunawayGuardExtension(options));
  const TurnCtx changed_code_turn = Turn("guard-error-code-change");
  for (int index = 1; index <= 3; ++index) {
    auto result = Result("bash", "failure", true);
    result.tool_call_id = "code-" + std::to_string(index);
    steering = changed_code.StepEnd(StepEndEvent{
        changed_code_turn, {result}, {nlohmann::json{{"command", "cat protected.txt"}}}, false,
        {}, {index == 3 ? "ENOENT" : "EACCES"}});
  }
  ASSERT_EQ(steering.size(), 1u);
  EXPECT_NE(steering[0].find("immediately repeated tool action"), std::string::npos);
}

TEST(RunawayGuardExtensionTest, ExpectedShellSearchNoMatchDoesNotStartErrorFamilyStreak) {
  RunawayGuardExtensionOptions options;
  options.remind_after_occurrences = 3;
  ExtensionSet set;
  set.Add(RunawayGuardExtension(options));
  const TurnCtx turn = Turn("guard-expected-error");

  for (int index = 1; index <= 3; ++index) {
    auto result = Result("bash", "Command exited with code 1", true);
    result.tool_call_id = "search-" + std::to_string(index);
    const std::vector<std::string> steering = set.StepEnd(StepEndEvent{
        turn, {result}, {nlohmann::json{{"command", "rg missing-pattern ."}}}, false,
        {}, {"EXIT_1"}});
    if (index < 3) {
      EXPECT_TRUE(steering.empty());
    } else {
      ASSERT_EQ(steering.size(), 1u);
      EXPECT_NE(steering[0].find("immediately repeated tool action"), std::string::npos);
    }
  }
}

TEST(RunawayGuardExtensionTest, DoesNotAssumeCompoundShellSearchErrorsAreExpected) {
  RunawayGuardExtensionOptions options;
  options.remind_after_occurrences = 3;
  ExtensionSet set;
  set.Add(RunawayGuardExtension(options));
  const TurnCtx turn = Turn("guard-compound-search-error");
  std::vector<std::string> steering;
  for (int index = 1; index <= 3; ++index) {
    auto result = Result("bash", "Command exited with code 1", true);
    result.tool_call_id = "compound-" + std::to_string(index);
    steering = set.StepEnd(StepEndEvent{
        turn, {result}, {nlohmann::json{{"command", "rg missing-pattern . | head"}}}, false,
        {}, {"EXIT_1"}});
  }
  ASSERT_EQ(steering.size(), 1u);
  EXPECT_NE(steering[0].find("same tool error family"), std::string::npos);
}

TEST(RunawayGuardExtensionTest, PermissionBlockedCallsDoNotEnterGuardStreaks) {
  RunawayGuardExtensionOptions options;
  options.remind_after_occurrences = 3;
  ExtensionSet set;
  set.Add(RunawayGuardExtension(options));
  const TurnCtx turn = Turn("guard-permission-blocked");
  auto step = [&](const std::string& id, bool blocked) {
    auto result = Result("bash", blocked ? "Permission denied" : "same error", true);
    result.tool_call_id = id;
    StepEndEvent event{turn, {result}, {nlohmann::json{{"command", "same command"}}}, false};
    event.tool_error_codes = {blocked ? "" : "EACCES"};
    if (blocked) event.permission_blocked_tool_call_ids.push_back(id);
    return set.StepEnd(event);
  };
  EXPECT_TRUE(step("before-1", false).empty());
  EXPECT_TRUE(step("before-2", false).empty());
  EXPECT_TRUE(step("denied", true).empty());
  EXPECT_TRUE(step("after-1", false).empty());
  EXPECT_TRUE(step("after-2", false).empty());
  const std::vector<std::string> steering = step("after-3", false);
  ASSERT_EQ(steering.size(), 1u);
  EXPECT_NE(steering[0].find("same tool error family"), std::string::npos);
}

TEST(RunawayGuardExtensionTest, FiltersOnlyPermissionBlockedCallsFromMixedSteps) {
  RunawayGuardExtensionOptions options;
  options.remind_after_occurrences = 3;
  ExtensionSet set;
  set.Add(RunawayGuardExtension(options));
  const TurnCtx turn = Turn("guard-mixed-permission");

  for (int index = 1; index <= 3; ++index) {
    auto blocked = Result("bash", "Permission denied", true);
    blocked.tool_call_id = "blocked-" + std::to_string(index);
    auto executed = Result("bash", "same error", true);
    executed.tool_call_id = "executed-" + std::to_string(index);
    const nlohmann::json arguments{{"command", "same command"}};
    StepEndEvent event{turn, {blocked, executed}, {arguments, arguments}, false};
    event.permission_blocked_tool_call_ids = {blocked.tool_call_id};
    event.tool_error_codes = {"EACCES", "EACCES"};
    const std::vector<std::string> steering = set.StepEnd(event);
    if (index < 3) {
      EXPECT_TRUE(steering.empty());
    } else {
      ASSERT_EQ(steering.size(), 1u);
      EXPECT_NE(steering[0].find("same tool error family"), std::string::npos);
    }
  }
}

TEST(RunawayGuardExtensionTest, InterleavedSessionsAndTurnEndStayIsolated) {
  RunawayGuardExtensionOptions options;
  options.remind_after_occurrences = 3;
  ExtensionSet set;
  set.Add(RunawayGuardExtension(options));
  TurnCtx first = Turn("shared-turn-id");
  TurnCtx second = first;
  second.session_id = "session-2";
  auto step = [&](const TurnCtx& turn, const std::string& id) {
    agent_runtime::ToolResultMessage result = Result("bash", "same output");
    result.tool_call_id = id;
    return set.StepEnd(StepEndEvent{turn, {result},
                                    {nlohmann::json{{"command", "ls"}}}, false});
  };

  EXPECT_TRUE(step(first, "first-1").empty());
  EXPECT_TRUE(step(second, "second-1").empty());
  EXPECT_TRUE(step(first, "first-2").empty());
  EXPECT_TRUE(step(second, "second-2").empty());
  set.TurnEnd(first);  // clearing one session must not erase the other's streak
  EXPECT_TRUE(step(first, "first-after-clear").empty());
  const std::vector<std::string> second_reminder = step(second, "second-3");
  ASSERT_EQ(second_reminder.size(), 1u);
  EXPECT_NE(second_reminder[0].find("[runaway guard]"), std::string::npos);
  EXPECT_TRUE(step(first, "first-2").empty());
  EXPECT_EQ(step(first, "first-3").size(), 1u);
}

TEST(SystemReminderExtensionTest, ProviderEmitsTheServiceBlock) {
  agent_modules::system_reminder::Registry registry;
  registry.Append("workspace", agent_modules::system_reminder::WorkspaceProvider());
  agent_modules::system_reminder::Service service(std::move(registry));
  SystemReminderExtensionOptions options;
  options.service = &service;
  options.resolve_context = [](const TurnCtx&)
      -> std::optional<agent_modules::system_reminder::ReminderInput> {
    agent_modules::system_reminder::ReminderInput input;
    input.session.session_id = "session-1";
    input.session.workspace_dir = "/work";
    input.turn_index = 1;
    return input;
  };
  ExtensionSet set;
  set.Add(SystemReminderExtension(options));
  const std::vector<Reminder> reminders = set.Reminders(Turn());
  ASSERT_EQ(reminders.size(), 1u);
  EXPECT_EQ(reminders[0].content.rfind("<system-reminder>", 0), 0u);
  EXPECT_NE(reminders[0].content.find("Workspace: /work."), std::string::npos);
}

TEST(SessionReportExtensionTest, PreparedCallIsWrittenAsTheCurrentEnvelope) {
  const fs::path root = fs::temp_directory_path() / ("mcode-ext-report-" + std::to_string(getpid()));
  fs::remove_all(root);
  agent_modules::session_report::LlmCallReportStore store(root, root / "snapshots");
  ExtensionSet set;
  set.Add(SessionReportExtension(SessionReportExtensionOptions{&store}));
  LlmCallPrepared prepared;
  prepared.turn = Turn();
  prepared.system_prompt = "identity";
  prepared.model_id = "MiniMax-M3.1-Flash";
  prepared.provider_id = "minimax";
  prepared.api = "openai-completions";
  set.OnLlmCallPrepared(prepared);
  std::ifstream in(root / "llm-call.json");
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  EXPECT_NE(text.find("\"systemPrompt\": \"identity\""), std::string::npos);
  EXPECT_NE(text.find("\"model\": \"MiniMax-M3.1-Flash\""), std::string::npos);
  fs::remove_all(root);
}

TEST(SessionReportExtensionTest, FailedWriteIsReportedWithoutInterruptingPreparedCall) {
  const fs::path root =
      fs::temp_directory_path() / ("mcode-ext-report-failure-" + std::to_string(getpid()));
  fs::remove_all(root);
  agent_modules::session_report::LlmCallReportStore store(root, root / "snapshots", 1);
  std::vector<std::string> failures;
  SessionReportExtensionOptions options;
  options.reports = &store;
  options.report_failure = [&failures](const std::string& session_id,
                                       const std::string& message) {
    failures.push_back(session_id + ":" + message);
  };
  ExtensionSet set;
  set.Add(SessionReportExtension(std::move(options)));
  LlmCallPrepared prepared;
  prepared.turn = Turn();
  prepared.system_prompt = "identity";
  prepared.model_id = "MiniMax-M3.1-Flash";
  prepared.provider_id = "minimax";
  prepared.api = "openai-completions";
  EXPECT_NO_THROW(set.OnLlmCallPrepared(prepared));
  ASSERT_EQ(failures.size(), 1u);
  EXPECT_EQ(failures[0].rfind("session-1:session_llm_call_evidence_failed:", 0), 0u);
  EXPECT_FALSE(fs::exists(root / "llm-call.json"));
  fs::remove_all(root);
}

TEST(ContextManagerExtensionTest, FailureDecisionReachesTheTurn) {
  ContextManagerExtensionOptions options;
  options.before_llm_call = [](const BeforeLlmCallInput&) {
    return BeforeLlmCallDecision::Fail("CONTEXT_WINDOW_EXCEEDED");
  };
  ExtensionSet set;
  set.Add(ContextManagerExtension(options));
  agent_runtime::Context context;
  const BeforeLlmCallDecision decision = set.BeforeLlmCall(BeforeLlmCallInput{Turn(), &context});
  EXPECT_EQ(decision.kind, BeforeLlmCallKind::kFail);
  EXPECT_EQ(decision.reason, "CONTEXT_WINDOW_EXCEEDED");
}

TEST(RequestMediaTest, RejectionFailsVisiblyInsteadOfRepeating) {
  ExtensionSet set;
  set.Add(RequestMediaExtension());
  agent_runtime::AssistantMessage rejected =
      Message(agent_runtime::StopReason::kError, {});
  rejected.error_message = "Request too large for this model";
  EXPECT_EQ(AfterLlm(set, Turn(), rejected).kind, LlmDecisionKind::kFail);
  EXPECT_EQ(AfterLlm(set, Turn(), Message(agent_runtime::StopReason::kStop, {})).kind,
            LlmDecisionKind::kContinue);
}

TEST(ExtensionDefaultsTest, DefaultsFollowTheHostAndAHostWithADefaultIdIsDropped) {
  auto make = [](const std::string& id) { return AgentExtension{id, "", [](ExtensionApi&) {}}; };
  const std::vector<AgentExtension> merged = WithDefaultExtensions(
      {make("session-report"), make("request-media"), make("runaway-guard")},
      {make("output-limit-recovery"), make("request-media"), make("tool-output-budget")});
  std::vector<std::string> ids;
  for (const AgentExtension& extension : merged) ids.push_back(extension.id);
  EXPECT_EQ(ids, (std::vector<std::string>{"session-report", "runaway-guard",
                                           "output-limit-recovery", "request-media",
                                           "tool-output-budget"}));
}

TEST(ExtensionDefaultsTest, DefaultIdsMatchTheReferenceDefaultOrder) {
  // packages/harness default-extensions.ts: output-limit-recovery, request-media,
  // tool-output-budget. The turn service registers them in this order.
  EXPECT_EQ(OutputLimitRecoveryExtension(OutputLimitRecoveryExtensionOptions{}).id,
            "output-limit-recovery");
  EXPECT_EQ(RequestMediaExtension(RequestMediaExtensionOptions{}).id, "request-media");
  EXPECT_EQ(ToolOutputBudgetExtension(ToolOutputBudgetExtensionOptions{}).id,
            "tool-output-budget");
}

// A compaction decision: the built-in manager replaced the history with `messages`.
ContextManagerExtensionOptions CompactingOptions(std::vector<agent_runtime::Message> messages) {
  ContextManagerExtensionOptions options;
  options.before_llm_call = [messages](const BeforeLlmCallInput&) {
    BeforeLlmCallDecision replaced = BeforeLlmCallDecision::Replace(messages, "compaction");
    replaced.compacted = true;
    return replaced;
  };
  return options;
}

TEST(OutputLimitTest, CompactedContinuationGetsTheRequestOnlyHint) {
  ExtensionSet set;
  set.Add(ContextManagerExtension(
      CompactingOptions({agent_runtime::UserMessage{"<summary>", 1}})));
  set.Add(OutputLimitRecoveryExtension(OutputLimitRecoveryExtensionOptions{}));
  const TurnCtx turn = Turn();
  ASSERT_EQ(AfterLlm(set, turn,
                     Message(agent_runtime::StopReason::kLength,
                             {agent_runtime::ThinkingBlock{"reasoning"}}))
                .kind,
            LlmDecisionKind::kFollowUp);

  agent_runtime::Context context;
  context.messages.push_back(agent_runtime::UserMessage{"old history", 1});
  const BeforeLlmCallDecision decision = set.BeforeLlmCall(BeforeLlmCallInput{turn, &context});
  EXPECT_EQ(decision.kind, BeforeLlmCallKind::kReplaceMessages);
  // The transcript keeps only the summary; the hint is request-only.
  ASSERT_EQ(decision.messages.size(), 1U);
  ASSERT_TRUE(decision.request_messages.has_value());
  const std::vector<agent_runtime::Message>& request = *decision.request_messages;
  ASSERT_EQ(request.size(), 2U);
  const auto* hint = std::get_if<agent_runtime::UserMessage>(&request.back());
  ASSERT_NE(hint, nullptr);
  EXPECT_EQ(hint->text, OutputLimitCompactedPrompt());
  EXPECT_EQ(hint->text.rfind("<system-reminder>\n", 0), 0U);
  EXPECT_NE(hint->text.find("has been compacted into the summary above."), std::string::npos);
}

TEST(OutputLimitTest, NoCompactedHintWhenTheCutOffResponseSurvivedOrNothingContinued) {
  const TurnCtx turn = Turn();
  const agent_runtime::Message cut = Message(agent_runtime::StopReason::kLength,
                                             {agent_runtime::ThinkingBlock{"reasoning"}});

  // The cut-off response is still in the transcript: the continuation hint suffices.
  ExtensionSet kept;
  // The compaction keeps the cut-off response in the replacement.
  kept.Add(ContextManagerExtension(CompactingOptions(
      {agent_runtime::UserMessage{"s", 1}, cut})));
  kept.Add(OutputLimitRecoveryExtension(OutputLimitRecoveryExtensionOptions{}));
  ASSERT_EQ(AfterLlm(kept, turn, std::get<agent_runtime::AssistantMessage>(cut)).kind,
            LlmDecisionKind::kFollowUp);
  agent_runtime::Context context;
  context.messages.push_back(agent_runtime::UserMessage{"old history", 1});
  EXPECT_FALSE(kept.BeforeLlmCall(BeforeLlmCallInput{turn, &context}).request_messages.has_value());

  // A turn that never continued gets no hint.
  ExtensionSet fresh;
  fresh.Add(ContextManagerExtension(CompactingOptions({agent_runtime::UserMessage{"s", 1}})));
  fresh.Add(OutputLimitRecoveryExtension(OutputLimitRecoveryExtensionOptions{}));
  EXPECT_FALSE(fresh.BeforeLlmCall(BeforeLlmCallInput{turn, &context}).request_messages.has_value());
}

}  // namespace mcode::agent_extension
