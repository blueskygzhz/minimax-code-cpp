#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "agent-extension/plan_mode.h"

namespace mcode::agent_extension {

namespace {

TurnCtx Turn(bool plan) {
  TurnCtx turn;
  turn.session_id = "session";
  turn.turn_id = plan ? "turn-plan" : "turn-default";
  turn.plan = plan;
  return turn;
}

PlanModeExtensionOptions Options() {
  PlanModeExtensionOptions options;
  options.agent_entry_enabled = [] { return true; };
  options.plan_path = [](const TurnCtx&) { return std::string("/work/PLAN.md"); };
  options.enter = [](const PlanModeActionInput&) { return std::string("req-enter"); };
  options.exit = [](const PlanModeActionInput&) {
    return PlanModeExitResult{"req-exit", "/work/PLAN.md"};
  };
  return options;
}

}  // namespace

TEST(PlanModeTest, GuidanceOnlyOutsidePlanMode) {
  ExtensionSet set;
  set.Add(PlanModeExtension(Options()));
  // Guidance is Default-turn material; Plan turns get the reminder instead.
  EXPECT_TRUE(set.SystemPrompt(Turn(true)).empty());
  EXPECT_EQ(set.SystemPrompt(Turn(false)).find("<plan-mode-guidance>"), 0u);
}

TEST(PlanModeTest, ReminderCarriesTheCanonicalPath) {
  ExtensionSet set;
  set.Add(PlanModeExtension(Options()));
  const std::vector<Reminder> reminders = set.Reminders(Turn(true));
  ASSERT_EQ(reminders.size(), 1u);
  EXPECT_EQ(reminders[0].content.rfind("<system-reminder>", 0), 0u);
  EXPECT_NE(reminders[0].content.find("/work/PLAN.md"), std::string::npos);
  EXPECT_TRUE(set.Reminders(Turn(false)).empty());
}

TEST(PlanModeTest, EnterToolExistsOnlyWhenEntryIsPossible) {
  ExtensionSet set;
  set.Add(PlanModeExtension(Options()));
  auto default_tools = set.Tools(Turn(false));
  ASSERT_EQ(default_tools.size(), 1u);
  EXPECT_EQ(default_tools[0]->Definition().name, "EnterPlanMode");

  auto plan_tools = set.Tools(Turn(true));
  ASSERT_EQ(plan_tools.size(), 1u);
  EXPECT_EQ(plan_tools[0]->Definition().name, "ExitPlanMode");

  PlanModeExtensionOptions disabled = Options();
  disabled.agent_entry_enabled = [] { return false; };
  ExtensionSet none;
  none.Add(PlanModeExtension(disabled));
  EXPECT_TRUE(none.Tools(Turn(false)).empty());
}

TEST(PlanModeTest, LifecycleToolEndsTheTurn) {
  ExtensionSet set;
  set.Add(PlanModeExtension(Options()));
  auto tools = set.Tools(Turn(true));
  ASSERT_EQ(tools.size(), 1u);
  const agent_core::ToolResult result = tools[0]->Execute(nlohmann::json::object());
  EXPECT_FALSE(result.is_error);
  EXPECT_TRUE(result.terminate);
  EXPECT_NE(result.text.find("awaiting the local user's decision"), std::string::npos);
}

TEST(PlanModeTest, ReviewFallbackFiresOnlyForAPlanEditClosedInText) {
  bool fired = false;
  std::string reported_path;
  PlanModeExtensionOptions options = Options();
  options.on_review_fallback = [&fired, &reported_path](const TurnCtx&, const std::string& path) {
    fired = true;
    reported_path = path;
  };
  ExtensionSet set;
  set.Add(PlanModeExtension(options));
  const TurnCtx turn = Turn(true);

  ToolCallCtx call;
  call.turn = turn;
  call.tool_name = "write";
  set.AfterToolCall(call, "ok", false);

  agent_runtime::AssistantMessage closing;
  closing.stop_reason = agent_runtime::StopReason::kStop;
  closing.content.push_back(agent_runtime::TextBlock{"plan ready"});
  set.AfterLlmCall(AfterLlmCallEvent{turn, &closing, 1});
  set.TurnEnd(turn);

  EXPECT_TRUE(fired);
  EXPECT_EQ(reported_path, "/work/PLAN.md");
}

TEST(PlanModeTest, NoFallbackWhenTheTurnEndsWithAToolCall) {
  bool fired = false;
  PlanModeExtensionOptions options = Options();
  options.on_review_fallback = [&fired](const TurnCtx&, const std::string&) { fired = true; };
  ExtensionSet set;
  set.Add(PlanModeExtension(options));
  const TurnCtx turn = Turn(true);

  ToolCallCtx call;
  call.turn = turn;
  call.tool_name = "edit";
  set.AfterToolCall(call, "ok", false);

  agent_runtime::AssistantMessage closing;
  closing.content.push_back(
      agent_runtime::ToolCallBlock{"c", "ExitPlanMode", nlohmann::json::object()});
  set.AfterLlmCall(AfterLlmCallEvent{turn, &closing, 1});
  set.TurnEnd(turn);
  EXPECT_FALSE(fired);
}

}  // namespace mcode::agent_extension
