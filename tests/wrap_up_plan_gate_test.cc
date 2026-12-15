#include <string>

#include <gtest/gtest.h>

#include "agent-extension/plan_mode.h"
#include "agent-extension/wrap_up.h"

namespace mcode::agent_extension {

namespace {

TurnCtx Turn(bool plan) {
  TurnCtx turn;
  turn.session_id = "s";
  turn.turn_id = "t";
  turn.plan = plan;
  return turn;
}

agent_runtime::AssistantMessage Reply(const std::string& text, bool with_tool_call) {
  agent_runtime::AssistantMessage message;
  message.stop_reason = agent_runtime::StopReason::kStop;
  if (!text.empty()) message.content.push_back(agent_runtime::TextBlock{text});
  if (with_tool_call) {
    message.content.push_back(
        agent_runtime::ToolCallBlock{"c", "wrap_up", nlohmann::json::object()});
  }
  return message;
}

}  // namespace

TEST(PlanModeGateTest, GuidanceRequiresAgentEntry) {
  PlanModeExtensionOptions options;
  options.agent_entry_enabled = [] { return false; };
  ExtensionSet set;
  set.Add(PlanModeExtension(options));
  EXPECT_TRUE(set.SystemPrompt(Turn(false)).empty());

  PlanModeExtensionOptions enabled;
  enabled.agent_entry_enabled = [] { return true; };
  ExtensionSet on;
  on.Add(PlanModeExtension(enabled));
  EXPECT_NE(on.SystemPrompt(Turn(false)).find("<plan-mode-guidance>"), std::string::npos);
}

TEST(WrapUpTest, PrepareNormalizesTheCard) {
  nlohmann::json raw{{"recap", std::string(120, 'r')},
                     {"decision", "unresolved_choice"},
                     {"ask", "Which one?"},
                     {"actions",
                      nlohmann::json::array({{{"kind", "reply"}, {"label", "A"}, {"recommended", true}},
                                             {{"kind", "reply"}, {"label", "B"}, {"recommended", true}},
                                             {{"kind", "reply"}, {"label", "C"}},
                                             {{"kind", "reply"}, {"label", "D"}},
                                             {{"kind", "reply"}, {"label", "E"}}})}};
  const WrapUpInput input = PrepareWrapUpArguments(raw);
  EXPECT_EQ(input.decision, "unresolved_choice");
  EXPECT_EQ(input.actions.size(), kNextStepMaxActions);
  EXPECT_TRUE(input.actions[0].recommended);
  EXPECT_FALSE(input.actions[1].recommended);  // only the first recommendation stays
  EXPECT_FALSE(ShownRecap(input.recap).has_value());  // over 96 characters: not shown
}

TEST(WrapUpTest, UnknownDecisionIsDropped) {
  const WrapUpInput input = PrepareWrapUpArguments({{"decision", "bogus"}, {"ask", "Q?"}});
  EXPECT_TRUE(input.decision.empty());
}

TEST(WrapUpTest, CallWithoutAnswerTextIsRefusedAndOtherwiseEndsTheTurn) {
  WrapUpExtensionOptions options;
  options.enabled = [] { return true; };
  options.eligible = [](const TurnCtx&) { return true; };
  ExtensionSet set;
  set.Add(WrapUpExtension(options));
  const TurnCtx turn = Turn(false);
  auto tools = set.Tools(turn);
  ASSERT_EQ(tools.size(), 1u);
  EXPECT_EQ(tools[0]->Definition().name, "wrap_up");

  nlohmann::json args{{"recap", "done"}};
  ToolCallCtx refused;
  refused.turn = turn;
  refused.tool_name = "wrap_up";
  refused.args = &args;
  const agent_runtime::AssistantMessage no_text = Reply("", true);
  refused.assistant_message = &no_text;
  EXPECT_TRUE(set.BeforeToolCall(refused).block);

  const agent_runtime::AssistantMessage with_text = Reply("the answer", true);
  refused.assistant_message = &with_text;
  EXPECT_FALSE(set.BeforeToolCall(refused).block);

  const agent_core::ToolResult result = tools[0]->Execute(args);
  EXPECT_TRUE(result.terminate);
}

TEST(WrapUpTest, IneligibleSessionGetsNoToolAndNoGuidance) {
  WrapUpExtensionOptions options;
  options.enabled = [] { return true; };
  options.eligible = [](const TurnCtx&) { return false; };
  ExtensionSet set;
  set.Add(WrapUpExtension(options));
  EXPECT_TRUE(set.Tools(Turn(false)).empty());
  EXPECT_TRUE(set.SystemPrompt(Turn(false)).empty());
}

}  // namespace mcode::agent_extension
