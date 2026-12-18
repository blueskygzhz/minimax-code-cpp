#include <deque>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <unistd.h>

#include "agent-modules/goal/store.h"
#include "config/config.h"
#include "config/data_dir.h"
#include "local-runtime-v2/goal_turn.h"
#include "local-runtime-v2/session_store.h"
#include "local-runtime-v2/turn_service.h"

namespace mcode::app {
namespace fs = std::filesystem;
namespace goal = mcode::agent_modules::goal;
namespace {

using agent_runtime::AssistantMessage;
using agent_runtime::ModelConfig;
using agent_runtime::StopReason;
using agent_runtime::TextBlock;
using agent_runtime::ToolCallBlock;
using json = nlohmann::json;

// The model replies of one Run, in order, and what the provider was sent for each call.
struct ModelCalls {
  std::deque<AssistantMessage> script;
  std::vector<agent_runtime::Context> contexts;
};

class GoalProvider : public agent_runtime::Provider {
 public:
  explicit GoalProvider(std::shared_ptr<ModelCalls> calls) : calls_(std::move(calls)) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context& context,
                          const agent_runtime::StreamCallbacks&) override {
    calls_->contexts.push_back(context);
    // An unscripted call is visible in the counts; it never reads past the script.
    if (calls_->script.empty()) {
      AssistantMessage message;
      message.content.push_back(TextBlock{"unexpected model call"});
      message.stop_reason = StopReason::kStop;
      return message;
    }
    AssistantMessage message = calls_->script.front();
    calls_->script.pop_front();
    return message;
  }

 private:
  std::shared_ptr<ModelCalls> calls_;
};

AssistantMessage Reply(const std::string& text, std::int64_t tokens = 0) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  message.stop_reason = StopReason::kStop;
  message.usage.total_tokens = tokens;
  return message;
}

AssistantMessage Call(const std::string& id, const std::string& name, const json& arguments,
                      std::int64_t tokens = 0) {
  AssistantMessage message;
  message.content.push_back(ToolCallBlock{id, name, arguments});
  message.stop_reason = StopReason::kToolUse;
  message.usage.total_tokens = tokens;
  return message;
}

// The user messages of a provider call whose text holds `needle`.
int CountUserMessages(const agent_runtime::Context& context, const std::string& needle) {
  int count = 0;
  for (const agent_runtime::Message& message : context.messages) {
    const auto* user = std::get_if<agent_runtime::UserMessage>(&message);
    if (user != nullptr && user->text.find(needle) != std::string::npos) ++count;
  }
  return count;
}

bool HasTool(const agent_runtime::Context& context, const std::string& name) {
  for (const agent_runtime::ToolSpec& tool : context.tools) {
    if (tool.name == name) return true;
  }
  return false;
}

// The text of the last tool result named `tool_name` in a provider call, or "" when absent.
std::string LastToolResult(const agent_runtime::Context& context, const std::string& tool_name) {
  std::string text;
  for (const agent_runtime::Message& message : context.messages) {
    const auto* result = std::get_if<agent_runtime::ToolResultMessage>(&message);
    if (result != nullptr && result->tool_name == tool_name) text = result->text;
  }
  return text;
}

class GoalTurnTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-goal-turn-" + std::to_string(getpid()));
    workspace_ = root_ / "workspace";
    fs::create_directories(workspace_);
    config::RuntimePaths paths = config::ResolveRuntimePaths(root_ / "data");
    store_ = std::make_unique<SessionStore>(paths);
    config_ = config::DefaultConfig();
    config_.providers["minimax"].api_key = "test-key";
    calls_ = std::make_shared<ModelCalls>();
  }
  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  // The goals.json of this Session store, shared by every Turn and tool of the test.
  fs::path GoalFile() const { return store_->paths().root.parent_path() / "goals.json"; }

  // A Session that exists before its first Run, so a goal can be attached to it.
  std::string CreateSession(const std::string& id) {
    protocol::SessionMetadata metadata;
    metadata.session_id = id;
    metadata.workspace_dir = workspace_.string();
    metadata.created_at_ms = agent_runtime::NowMillis();
    metadata.updated_at_ms = metadata.created_at_ms;
    std::string error;
    EXPECT_TRUE(store_->Create(metadata, error)) << error;
    return id;
  }

  goal::Goal CreateGoal(const std::string& session_id, const std::string& objective,
                        std::int64_t token_budget = 0) {
    goal::Store store(GoalFile());
    goal::Goal created;
    std::string code;
    std::string error;
    EXPECT_TRUE(store.Create(session_id, objective, token_budget, created, code, error))
        << code << ": " << error;
    return created;
  }

  goal::Goal StoredGoal(const std::string& session_id) const {
    goal::Store store(GoalFile());
    goal::Goal current;
    std::string error;
    EXPECT_TRUE(store.Get(session_id, current, error)) << error;
    return current;
  }

  TurnRequest Request(const std::string& prompt, const std::string& session_id = "") {
    TurnRequest request;
    request.prompt = prompt;
    if (!session_id.empty()) request.session_id = session_id;
    request.model = agent_runtime::ModelReference{"minimax", "MiniMax-M3.1-Flash", ""};
    request.workspace = workspace_;
    return request;
  }

  RunOutcome Run(TurnService& service, const TurnRequest& request,
                 const agent_core::TurnEvents& events = agent_core::TurnEvents{}) {
    return service.Run(request, events, nullptr);
  }

  void UseScriptedModel(TurnService& service) {
    std::shared_ptr<ModelCalls> calls = calls_;
    service.SetProviderFactory([calls](agent_runtime::Api) {
      return std::unique_ptr<agent_runtime::Provider>(new GoalProvider(calls));
    });
  }

  fs::path root_;
  fs::path workspace_;
  config::Config config_;
  std::unique_ptr<SessionStore> store_;
  std::shared_ptr<ModelCalls> calls_;
};

TEST_F(GoalTurnTest, ToolsAreOfferedWhileTheSessionHasAGoalOrTheSwitchIsOn) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);
  const std::vector<std::string> goal_tools = {"create_goal", "get_goal", "update_goal"};

  // A Session with a goal: the goal tools are declared.
  const std::string with_goal = CreateSession("with-goal");
  CreateGoal(with_goal, "ship the parser");
  // The last reply is the hidden final reply Turn that the accepted completion opens (与上游对齐).
  calls_->script = {Reply("working"), Call("c1", "update_goal", {{"status", "complete"}}),
                    Reply("final reply")};
  ASSERT_EQ(Run(service, Request("hello", with_goal)).status, protocol::ExecStatus::kSucceeded);
  ASSERT_FALSE(calls_->contexts.empty());
  for (const std::string& name : goal_tools) {
    EXPECT_TRUE(HasTool(calls_->contexts.front(), name)) << name;
  }

  // No goal and the switch off: none of them is declared.
  calls_->contexts.clear();
  calls_->script = {Reply("plain")};
  const RunOutcome plain = Run(service, Request("hello"));
  ASSERT_EQ(plain.status, protocol::ExecStatus::kSucceeded) << plain.error.message;
  ASSERT_EQ(calls_->contexts.size(), 1u);
  for (const std::string& name : goal_tools) {
    EXPECT_FALSE(HasTool(calls_->contexts.front(), name)) << name;
  }
  EXPECT_FALSE(plain.goal.has_value());

  // No goal but the threadGoal switch on: the tools are declared so the model can create one.
  calls_->contexts.clear();
  calls_->script = {Reply("plain")};
  TurnRequest switched = Request("hello");
  switched.thread_goal = true;
  ASSERT_EQ(Run(service, switched).status, protocol::ExecStatus::kSucceeded);
  ASSERT_EQ(calls_->contexts.size(), 1u);
  for (const std::string& name : goal_tools) {
    EXPECT_TRUE(HasTool(calls_->contexts.front(), name)) << name;
  }
}

TEST_F(GoalTurnTest, ModelCreatesReadsAndCompletesTheGoalThroughTheTools) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);
  calls_->script = {
      Call("c1", "create_goal", {{"objective", "  ship the parser  "}, {"token_budget", 1000}}),
      Call("c2", "get_goal", json::object()),
      Call("c3", "update_goal", {{"status", "complete"}, {"reason", "tests pass"}}),
      Reply("final reply"),
  };

  TurnRequest request = Request("build it");
  request.thread_goal = true;
  const RunOutcome outcome = Run(service, request);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  // 与上游对齐: the accepted completion is followed by one hidden final reply Turn, so the model is
  // called a fourth time (it was three before the final reply Turn existed).
  ASSERT_EQ(calls_->contexts.size(), 4u);
  EXPECT_EQ(CountUserMessages(calls_->contexts[3], "write one final reply to the user"), 1);

  const std::string created = LastToolResult(calls_->contexts[1], "create_goal");
  EXPECT_NE(created.find("\"objective\":\"ship the parser\""), std::string::npos) << created;
  EXPECT_NE(created.find("\"status\":\"active\""), std::string::npos) << created;

  const std::string read = LastToolResult(calls_->contexts[2], "get_goal");
  const json read_body = json::parse(read);
  ASSERT_TRUE(read_body["goal"].is_object()) << read;
  EXPECT_EQ(read_body["goal"]["objective"], "ship the parser");
  EXPECT_EQ(read_body["goal"]["tokenBudget"], 1000);

  const goal::Goal stored = StoredGoal(outcome.ids.session_id);
  EXPECT_EQ(stored.status, goal::Status::kComplete);
  EXPECT_EQ(stored.objective, "ship the parser");

  // The completing Turn ends at its accepted proposal, so its result stays paired with the call;
  // the hidden final reply Turn follows it, and its reply closes the history (与上游对齐).
  std::string error;
  const std::vector<agent_runtime::Message> ledger = store_->LoadLedger(outcome.session, error);
  ASSERT_GE(ledger.size(), 3u);
  const auto* final_reply = std::get_if<AssistantMessage>(&ledger.back());
  ASSERT_NE(final_reply, nullptr);
  ASSERT_FALSE(final_reply->content.empty());
  EXPECT_EQ(std::get<TextBlock>(final_reply->content.front()).text, "final reply");
  const auto* completed = std::get_if<agent_runtime::ToolResultMessage>(&ledger[ledger.size() - 3]);
  ASSERT_NE(completed, nullptr);
  EXPECT_EQ(completed->tool_name, "update_goal");
  EXPECT_FALSE(completed->is_error);
}

TEST_F(GoalTurnTest, EveryTurnSettlesItsTokensToTheGoal) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);
  const std::string session = CreateSession("settle");
  CreateGoal(session, "ship the parser");
  calls_->script = {
      Reply("step one", 150),
      Call("c1", "update_goal", {{"status", "complete"}}, 70),
      Reply("final reply", 30),
  };

  const RunOutcome outcome = Run(service, Request("go", session));
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  // 与上游对齐: the hidden final reply Turn after the completion is a model call too, and its tokens
  // settle to the goal like any other Turn's (it was two calls and 220 tokens before).
  EXPECT_EQ(calls_->contexts.size(), 3u);
  const goal::Goal stored = StoredGoal(session);
  EXPECT_EQ(stored.tokens_used, 250);
  EXPECT_EQ(stored.status, goal::Status::kComplete);
  EXPECT_EQ(outcome.usage.total_tokens, 250);
}

// 与上游对齐: the Turn that reaches the budget is followed by one hidden budget summary Turn, then
// the Run stops. Before the summary Turn existed the Run was one model call.
TEST_F(GoalTurnTest, BudgetLimitRunsOneSummaryTurnThenStops) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);
  const std::string session = CreateSession("budget");
  CreateGoal(session, "ship the parser", 100);
  // The summary Turn's reply is the second call; the third scripted reply must never be requested.
  calls_->script = {Reply("step one", 150), Reply("summary", 40), Reply("should not run", 0)};

  std::vector<std::string> warnings;
  agent_core::TurnEvents events;
  events.on_warning = [&warnings](const std::string& message) { warnings.push_back(message); };
  const RunOutcome outcome = Run(service, Request("go", session), events);

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_EQ(calls_->contexts.size(), 2u);
  EXPECT_EQ(calls_->script.size(), 1u);
  // The summary Turn's hidden message: upstream budget-limit text with the goal's values filled in.
  const std::string summary_context_text = "The active thread goal has reached its token budget.";
  EXPECT_EQ(CountUserMessages(calls_->contexts[0], summary_context_text), 0);
  EXPECT_EQ(CountUserMessages(calls_->contexts[1], summary_context_text), 1);
  EXPECT_EQ(CountUserMessages(calls_->contexts[1], "<objective>\nship the parser\n</objective>"),
            1);
  EXPECT_EQ(CountUserMessages(calls_->contexts[1], "Tokens used: 150\n"), 1);
  EXPECT_EQ(CountUserMessages(calls_->contexts[1], "Token budget: 100\n"), 1);
  const goal::Goal stored = StoredGoal(session);
  EXPECT_EQ(stored.status, goal::Status::kBudgetLimited);
  EXPECT_EQ(stored.tokens_used, 190);
  EXPECT_EQ(outcome.answer, "summary");
  EXPECT_EQ(outcome.usage.total_tokens, 190);
  ASSERT_TRUE(outcome.goal.has_value());
  EXPECT_EQ(outcome.goal->stop, "budget_limited");
  EXPECT_EQ(outcome.goal->status, "budget_limited");
  EXPECT_EQ(outcome.goal->turns, 2);
  ASSERT_EQ(warnings.size(), 1u);
  EXPECT_NE(warnings[0].find("budget_limited"), std::string::npos);
}

TEST_F(GoalTurnTest, AnActiveGoalStartsAnotherTurnUntilTheModelCompletesIt) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);
  const std::string session = CreateSession("continue");
  CreateGoal(session, "ship the parser");
  calls_->script = {
      Reply("step one"),
      Call("c1", "update_goal", {{"status", "complete"}, {"reason", "all checks pass"}}),
      Reply("final reply"),
  };
  int turn_ends = 0;
  agent_core::TurnEvents events;
  events.on_turn_end = [&turn_ends](const AssistantMessage&) { ++turn_ends; };

  const RunOutcome outcome = Run(service, Request("go", session), events);

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  // 与上游对齐: the completing Turn is followed by the hidden final reply Turn, and nothing after it
  // (it was two calls before the final reply Turn existed).
  ASSERT_EQ(calls_->contexts.size(), 3u);
  EXPECT_EQ(turn_ends, 3);  // the later Turns' events are emitted like the first one's
  const std::string hint = "Continue working toward the active thread goal";
  EXPECT_EQ(CountUserMessages(calls_->contexts[0], hint), 0);
  EXPECT_EQ(CountUserMessages(calls_->contexts[1], hint), 1);
  EXPECT_EQ(CountUserMessages(calls_->contexts[1], "<objective>\nship the parser\n</objective>"),
            1);
  EXPECT_EQ(CountUserMessages(calls_->contexts[1], "write one final reply to the user"), 0);
  EXPECT_EQ(CountUserMessages(calls_->contexts[2], "write one final reply to the user"), 1);
  EXPECT_EQ(StoredGoal(session).status, goal::Status::kComplete);
  ASSERT_TRUE(outcome.goal.has_value());
  EXPECT_EQ(outcome.goal->turns, 3);
  EXPECT_EQ(outcome.goal->stop, "complete");
  // The final reply Turn's text is the Run's answer; the completing Turn had no text of its own.
  EXPECT_EQ(outcome.answer, "final reply");
}

// 与上游对齐: an accepted completion ends the Run with one hidden final reply Turn, and the Turn
// after it never runs. The final reply's own tokens settle to the goal.
TEST_F(GoalTurnTest, CompleteRunsOneFinalReplyTurnThenStops) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);
  const std::string session = CreateSession("final-reply");
  CreateGoal(session, "ship the parser");
  // The completing Turn is the first call; the third scripted reply must never be requested.
  calls_->script = {
      Call("c1", "update_goal", {{"status", "complete"}, {"reason", "all checks pass"}}, 70),
      Reply("final reply", 30),
      Reply("should not run"),
  };

  const RunOutcome outcome = Run(service, Request("go", session));

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_EQ(calls_->contexts.size(), 2u);
  EXPECT_EQ(calls_->script.size(), 1u);
  EXPECT_EQ(CountUserMessages(calls_->contexts[0], "write one final reply to the user"), 0);
  EXPECT_EQ(CountUserMessages(calls_->contexts[1], "The completion proposal was accepted."), 1);
  EXPECT_EQ(CountUserMessages(calls_->contexts[1], "write one final reply to the user"), 1);
  EXPECT_EQ(CountUserMessages(calls_->contexts[1],
                              "Continue working toward the active thread goal"),
            0);
  EXPECT_EQ(StoredGoal(session).status, goal::Status::kComplete);
  EXPECT_EQ(StoredGoal(session).tokens_used, 100);
  EXPECT_EQ(outcome.usage.total_tokens, 100);
  EXPECT_EQ(outcome.answer, "final reply");
  ASSERT_TRUE(outcome.goal.has_value());
  EXPECT_EQ(outcome.goal->turns, 2);
  EXPECT_EQ(outcome.goal->stop, "complete");
}

// 与上游对齐: the hidden final reply Turn is refused every tool call, as upstream refuses tool calls
// after an accepted completion.
TEST_F(GoalTurnTest, FinalReplyTurnRefusesToolCalls) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);
  const std::string session = CreateSession("final-refusal");
  CreateGoal(session, "ship the parser");
  calls_->script = {
      Call("c1", "update_goal", {{"status", "complete"}}),
      Call("c2", "get_goal", json::object()),
      Reply("final reply"),
  };

  const RunOutcome outcome = Run(service, Request("go", session));

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_EQ(calls_->contexts.size(), 3u);
  const std::string refused = LastToolResult(calls_->contexts[2], "get_goal");
  EXPECT_NE(refused.find("GOAL_COMPLETION_PROPOSED"), std::string::npos) << refused;
  EXPECT_EQ(outcome.answer, "final reply");
  EXPECT_EQ(StoredGoal(session).status, goal::Status::kComplete);
}

// The budget summary Turn is refused every tool call too (upstream budget-limit.md: no tools in the
// wrap-up turn).
TEST_F(GoalTurnTest, BudgetSummaryTurnRefusesToolCalls) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);
  const std::string session = CreateSession("summary-refusal");
  CreateGoal(session, "ship the parser", 100);
  calls_->script = {
      Reply("step one", 150),
      Call("c1", "get_goal", json::object()),
      Reply("summary"),
  };

  const RunOutcome outcome = Run(service, Request("go", session));

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_EQ(calls_->contexts.size(), 3u);
  const std::string refused = LastToolResult(calls_->contexts[2], "get_goal");
  EXPECT_NE(refused.find("GOAL_BUDGET_LIMITED"), std::string::npos) << refused;
  EXPECT_EQ(outcome.answer, "summary");
  EXPECT_EQ(StoredGoal(session).status, goal::Status::kBudgetLimited);
}

// The summary is sent for the Turn that reaches the budget only: a Run on a goal already at its
// budget makes one call and no summary (upstream sends the budget prompt on the transition).
TEST_F(GoalTurnTest, AGoalAlreadyAtItsBudgetGetsNoSecondSummary) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);
  const std::string session = CreateSession("already-limited");
  CreateGoal(session, "ship the parser", 100);
  goal::Store store(GoalFile());
  goal::Goal limited;
  std::string code;
  std::string error;
  ASSERT_TRUE(store.Apply(session, goal::Action::kAccount, 150, limited, code, error)) << error;
  ASSERT_EQ(StoredGoal(session).status, goal::Status::kBudgetLimited);
  calls_->script = {Reply("one", 0), Reply("should not run")};

  const RunOutcome outcome = Run(service, Request("go", session));

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  EXPECT_EQ(calls_->contexts.size(), 1u);
  EXPECT_EQ(CountUserMessages(calls_->contexts[0], "The active thread goal has reached"), 0);
  ASSERT_TRUE(outcome.goal.has_value());
  EXPECT_EQ(outcome.goal->stop, "budget_limited");
}

TEST_F(GoalTurnTest, BlockedAndPausedGoalsStopTheContinuation) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);

  const std::string blocked = CreateSession("blocked");
  CreateGoal(blocked, "ship the parser");
  calls_->script = {
      Reply("cannot reach the registry"),
      Call("c1", "update_goal", {{"status", "blocked"}, {"reason", "needs credentials"}}),
  };
  const RunOutcome blocked_outcome = Run(service, Request("go", blocked));
  EXPECT_EQ(calls_->contexts.size(), 2u);
  EXPECT_EQ(StoredGoal(blocked).status, goal::Status::kBlocked);
  ASSERT_TRUE(blocked_outcome.goal.has_value());
  EXPECT_EQ(blocked_outcome.goal->stop, "blocked");

  calls_->contexts.clear();
  const std::string paused = CreateSession("paused");
  CreateGoal(paused, "ship the parser");
  goal::Store store(GoalFile());
  goal::Goal updated;
  std::string code;
  std::string error;
  ASSERT_TRUE(store.Apply(paused, goal::Action::kPause, 0, updated, code, error)) << error;
  // The second scripted reply must never be requested: a paused goal does not continue.
  calls_->script = {Reply("paused reply"), Reply("should not run")};
  const RunOutcome paused_outcome = Run(service, Request("go", paused));
  EXPECT_EQ(calls_->contexts.size(), 1u);
  ASSERT_TRUE(paused_outcome.goal.has_value());
  EXPECT_EQ(paused_outcome.goal->stop, "paused");
  EXPECT_EQ(paused_outcome.goal->status, "paused");
}

TEST_F(GoalTurnTest, ContinuationStopsAtTheTurnLimitAndSaysSo) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);
  const std::string session = CreateSession("limit");
  CreateGoal(session, "ship the parser");
  // Twelve replies that never complete the goal; the default limit allows ten Turns.
  for (int i = 0; i < 12; ++i) {
    calls_->script.push_back(Reply("still working " + std::to_string(i)));
  }

  std::vector<std::string> warnings;
  agent_core::TurnEvents events;
  events.on_warning = [&warnings](const std::string& message) { warnings.push_back(message); };
  const RunOutcome outcome = Run(service, Request("go", session), events);

  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  EXPECT_EQ(calls_->contexts.size(), 10u);
  EXPECT_EQ(CountUserMessages(calls_->contexts.back(),
                              "Continue working toward the active thread goal"),
            9);
  EXPECT_EQ(StoredGoal(session).status, goal::Status::kActive);
  ASSERT_TRUE(outcome.goal.has_value());
  EXPECT_EQ(outcome.goal->stop, "turn_limit");
  EXPECT_EQ(outcome.goal->status, "active");
  EXPECT_EQ(outcome.goal->turns, 10);
  ASSERT_EQ(warnings.size(), 1u);
  EXPECT_NE(warnings[0].find("continuation limit of 10"), std::string::npos);
}

TEST_F(GoalTurnTest, TheTurnLimitIsConfigurable) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);
  const std::string session = CreateSession("small-limit");
  CreateGoal(session, "ship the parser");
  for (int i = 0; i < 5; ++i) calls_->script.push_back(Reply("still working"));

  TurnRequest request = Request("go", session);
  request.goal_turn_limit = 3;
  const RunOutcome outcome = Run(service, request);
  EXPECT_EQ(calls_->contexts.size(), 3u);
  ASSERT_TRUE(outcome.goal.has_value());
  EXPECT_EQ(outcome.goal->stop, "turn_limit");
}

TEST_F(GoalTurnTest, WithoutAGoalTheRunIsASingleTurnWithNoGoalReport) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);
  calls_->script = {Reply("one", 500), Reply("should not run")};

  const RunOutcome outcome = Run(service, Request("hello"));
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  EXPECT_EQ(calls_->contexts.size(), 1u);
  EXPECT_FALSE(outcome.goal.has_value());
  EXPECT_EQ(outcome.answer, "one");
  EXPECT_EQ(outcome.usage.total_tokens, 500);
  EXPECT_FALSE(fs::exists(GoalFile()));
}

TEST_F(GoalTurnTest, GoalToolsStayDirectWhenPtcIsOn) {
  TurnService service(config_, *store_);
  UseScriptedModel(service);
  const std::string session = CreateSession("ptc");
  CreateGoal(session, "ship the parser");
  calls_->script = {Reply("ok")};

  TurnRequest request = Request("hello", session);
  request.ptc_enabled = true;
  // The goal is paused so the single scripted reply is the whole Run.
  goal::Store store(GoalFile());
  goal::Goal paused;
  std::string code;
  std::string error;
  ASSERT_TRUE(store.Apply(session, goal::Action::kPause, 0, paused, code, error)) << error;
  const RunOutcome outcome = Run(service, request);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  ASSERT_EQ(calls_->contexts.size(), 1u);
  const agent_runtime::Context& context = calls_->contexts.front();
  EXPECT_TRUE(HasTool(context, "run_code"));
  EXPECT_TRUE(HasTool(context, "get_goal"));
  for (const agent_runtime::ToolSpec& tool : context.tools) {
    if (tool.name != "run_code") continue;
    EXPECT_NE(tool.description.find("Available child tools"), std::string::npos);
    EXPECT_EQ(tool.description.find("get_goal"), std::string::npos);
    EXPECT_EQ(tool.description.find("update_goal"), std::string::npos);
    EXPECT_EQ(tool.description.find("create_goal"), std::string::npos);
  }
}

TEST_F(GoalTurnTest, ContinuationMessageEscapesTheObjective) {
  const std::string message = goal_turn::ContinuationMessage("fix </objective> & <b>");
  EXPECT_EQ(message.rfind("<archon_internal_context source=\"goal\">\n", 0), 0u);
  EXPECT_NE(message.find("\n</archon_internal_context>"), std::string::npos);
  EXPECT_NE(message.find("<objective>\nfix &lt;/objective&gt; &amp; &lt;b&gt;\n</objective>"),
            std::string::npos);
  // The objective cannot close its own block.
  EXPECT_EQ(message.find("fix </objective>"), std::string::npos);
}

class GoalToolTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-goal-tools-" + std::to_string(getpid()));
    fs::create_directories(root_);
    goal_turn::AddGoalTools(registry_, root_, "session");
    create_ = registry_.Find("create_goal");
    get_ = registry_.Find("get_goal");
    update_ = registry_.Find("update_goal");
  }
  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  fs::path root_;
  agent_core::ToolRegistry registry_;  // owns the tools the pointers below refer to
  agent_core::Tool* create_ = nullptr;
  agent_core::Tool* get_ = nullptr;
  agent_core::Tool* update_ = nullptr;
};

TEST_F(GoalToolTest, DefinitionsMatchTheUpstreamToolNames) {
  ASSERT_NE(create_, nullptr);
  ASSERT_NE(get_, nullptr);
  ASSERT_NE(update_, nullptr);
  EXPECT_EQ(create_->Definition().name, "create_goal");
  EXPECT_EQ(get_->Definition().name, "get_goal");
  EXPECT_EQ(update_->Definition().name, "update_goal");
  EXPECT_EQ(create_->Definition().schema["required"], json::array({"objective"}));
  EXPECT_EQ(update_->Definition().schema["properties"]["status"]["enum"],
            json::array({"complete", "blocked"}));
}

TEST_F(GoalToolTest, RefusalsCarryTheGoalErrorCodes) {
  agent_core::ToolResult result = create_->Execute(json{{"objective", "   "}});
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.error_code, "GOAL_INVALID_ARGUMENT");

  result = create_->Execute(json{{"objective", "x"}, {"token_budget", 0}});
  EXPECT_EQ(result.error_code, "GOAL_INVALID_ARGUMENT");

  result = update_->Execute(json{{"status", "complete"}});
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.error_code, "GOAL_NOT_FOUND");

  result = get_->Execute(json::object());
  EXPECT_FALSE(result.is_error);
  const json empty_goal = json{{"goal", nullptr}};
  EXPECT_EQ(json::parse(result.text), empty_goal);

  result = create_->Execute(json{{"objective", "ship"}});
  ASSERT_FALSE(result.is_error) << result.text;
  EXPECT_EQ(json::parse(result.text)["goal"]["status"], "active");

  result = create_->Execute(json{{"objective", "again"}});
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.error_code, "GOAL_UNFINISHED");

  result = update_->Execute(json{{"status", "paused"}});
  EXPECT_EQ(result.error_code, "GOAL_INVALID_ARGUMENT");

  result = update_->Execute(json{{"status", "blocked"}, {"reason", "waiting"}});
  ASSERT_FALSE(result.is_error) << result.text;
  EXPECT_TRUE(result.terminate);
  EXPECT_EQ(json::parse(result.text)["goal"]["status"], "blocked");

  // A blocked goal is not active, so a second terminal proposal is refused.
  result = update_->Execute(json{{"status", "complete"}});
  EXPECT_EQ(result.error_code, "GOAL_NOT_ACTIVE");
}

TEST_F(GoalToolTest, CompleteGoalCanBeReplacedByANewOne) {
  agent_core::ToolResult result = create_->Execute(json{{"objective", "first"}});
  ASSERT_FALSE(result.is_error);
  result = update_->Execute(json{{"status", "complete"}});
  ASSERT_FALSE(result.is_error) << result.text;
  EXPECT_EQ(json::parse(result.text)["goal"]["status"], "complete");

  result = create_->Execute(json{{"objective", "second"}, {"token_budget", 50}});
  ASSERT_FALSE(result.is_error) << result.text;
  EXPECT_EQ(json::parse(result.text)["goal"]["objective"], "second");
  EXPECT_EQ(json::parse(result.text)["goal"]["tokenBudget"], 50);
}

}  // namespace
}  // namespace mcode::app
