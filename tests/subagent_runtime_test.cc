#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "agent-modules/subagent/runtime.h"
#include "agent-modules/subagent/types.h"

namespace mcode::agent_modules::subagent {
namespace {

using agent_runtime::AssistantMessage;
using agent_runtime::TextBlock;
using agent_runtime::UserMessage;

AssistantMessage Text(const std::string& text) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  return message;
}

// A host whose children run a scripted body: `body` gets the spec and the
// child's own cancellation flag.
class FakeHost {
 public:
  explicit FakeHost(std::function<ChildOutcome(const ChildSpec&, const std::atomic<bool>&)> body)
      : body_(std::move(body)) {}

  Runner Make() {
    Runner runner;
    runner.create_session = [this](const std::string&, const std::string& title,
                                   const std::string& agent_name, std::string&) {
      const std::string id = "child-" + std::to_string(++created_);
      if (create_error) {
        create_error = false;
        return std::string();
      }
      titles.push_back(title);
      agents.push_back(agent_name);
      return id;
    };
    runner.run = [this](const ChildSpec& spec) { return body_(spec, CancelFlag(spec.session_id)); };
    runner.cancel = [this](const std::string& session_id) {
      CancelFlag(session_id).store(true);
      return true;
    };
    runner.live_status = [](const std::string&) { return std::nullopt; };
    return runner;
  }

  std::atomic<bool>& CancelFlag(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mutex);
    return flags[session_id];
  }

  int created() const { return created_; }
  bool create_error = false;
  std::vector<std::string> titles;
  std::vector<std::string> agents;
  std::mutex mutex;
  std::map<std::string, std::atomic<bool>> flags;

 private:
  std::function<ChildOutcome(const ChildSpec&, const std::atomic<bool>&)> body_;
  int created_ = 0;
};

ChildOutcome Completed(const std::string& text) {
  ChildOutcome outcome;
  outcome.status = AgentStatus::kCompleted;
  outcome.final_text = text;
  return outcome;
}

// Blocks until the child is cancelled, then settles as stopped.
ChildOutcome UntilCancelled(const std::atomic<bool>& cancel) {
  for (int i = 0; i < 400 && !cancel.load(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ChildOutcome outcome;
  outcome.status = cancel.load() ? AgentStatus::kStopped : AgentStatus::kFailed;
  if (!cancel.load()) outcome.error_message = "never cancelled";
  return outcome;
}

TEST(SubagentTypesTest, NormalizesTheRuntimeStatusVocabulary) {
  EXPECT_EQ(NormalizeStatus("idle"), AgentStatus::kCompleted);
  EXPECT_EQ(NormalizeStatus("started"), AgentStatus::kRunning);
  EXPECT_EQ(NormalizeStatus("in-progress"), AgentStatus::kRunning);
  EXPECT_EQ(NormalizeStatus(" QUEUED "), AgentStatus::kQueued);
  EXPECT_EQ(NormalizeStatus("succeeded"), AgentStatus::kCompleted);
  EXPECT_EQ(NormalizeStatus("error"), AgentStatus::kFailed);
  EXPECT_EQ(NormalizeStatus("canceled"), AgentStatus::kStopped);
  EXPECT_EQ(NormalizeStatus(""), AgentStatus::kUnknown);
  EXPECT_EQ(NormalizeStatus("something else"), AgentStatus::kUnknown);
  EXPECT_EQ(std::string(StatusName(AgentStatus::kWaiting)), "waiting");
  EXPECT_EQ(std::string(WaitingReasonName(WaitingReason::kPermission)), "permission");
  EXPECT_TRUE(IsActiveStatus(AgentStatus::kQueued));
  EXPECT_TRUE(IsActiveStatus(AgentStatus::kWaiting));
  EXPECT_FALSE(IsActiveStatus(AgentStatus::kCompleted));
}

TEST(SubagentTypesTest, SnapshotMembersCarryTheWaitingReasonOnlyWhenWaiting) {
  Member member;
  member.session_id = "s1";
  member.parent_session_id = "root";
  member.task = "look";
  member.status = AgentStatus::kWaiting;
  member.waiting_reason = WaitingReason::kPermission;
  member.created_at_ms = 5;
  member.error_message = "";
  const nlohmann::json json = MemberJson(member);
  EXPECT_EQ(json["sessionId"], "s1");
  EXPECT_EQ(json["status"], "waiting");
  EXPECT_EQ(json["waitingReason"], "permission");
  EXPECT_EQ(json["createdAtMs"], 5);
  EXPECT_FALSE(json.contains("errorMessage"));
  EXPECT_FALSE(json.contains("agentName"));

  member.status = AgentStatus::kCompleted;
  EXPECT_FALSE(MemberJson(member).contains("waitingReason"));
}

TEST(SubagentTypesTest, TranscriptPagesFromTheNewestMessageBackwards) {
  std::vector<agent_runtime::Message> history;
  for (int i = 0; i < 5; ++i) {
    history.push_back(UserMessage{"u" + std::to_string(i), i});
    history.push_back(Text("a" + std::to_string(i)));
  }
  const Page newest = SliceMessages(history, 3, "");
  ASSERT_EQ(newest.messages.size(), 3u);
  EXPECT_EQ(agent_runtime::TextOf(std::get<AssistantMessage>(newest.messages.front())), "a3");
  EXPECT_EQ(std::get<UserMessage>(newest.messages[1]).text, "u4");
  EXPECT_EQ(agent_runtime::TextOf(std::get<AssistantMessage>(newest.messages.back())), "a4");
  EXPECT_TRUE(newest.has_more);
  EXPECT_EQ(newest.next_cursor, "m7");

  const Page earlier = SliceMessages(history, 3, "m7");
  ASSERT_EQ(earlier.messages.size(), 3u);
  EXPECT_EQ(std::get<UserMessage>(earlier.messages.front()).text, "u2");
  EXPECT_TRUE(earlier.has_more);
  EXPECT_EQ(earlier.next_cursor, "m4");

  const Page first = SliceMessages(history, 3, "m4");
  ASSERT_EQ(first.messages.size(), 3u);
  EXPECT_EQ(agent_runtime::TextOf(std::get<AssistantMessage>(first.messages.front())), "a0");
  EXPECT_EQ(std::get<UserMessage>(first.messages[1]).text, "u1");
  EXPECT_EQ(agent_runtime::TextOf(std::get<AssistantMessage>(first.messages.back())), "a1");
  EXPECT_TRUE(first.has_more);
  EXPECT_EQ(first.next_cursor, "m1");

  // The oldest page has nothing left behind it.
  const Page oldest = SliceMessages(history, 3, "m1");
  ASSERT_EQ(oldest.messages.size(), 1u);
  EXPECT_EQ(std::get<UserMessage>(oldest.messages.front()).text, "u0");
  EXPECT_FALSE(oldest.has_more);
  EXPECT_TRUE(oldest.next_cursor.empty());

  // A whole page, a cursor that names nothing, and a zero limit.
  const Page whole = SliceMessages(history, 50, "");
  EXPECT_EQ(whole.messages.size(), history.size());
  EXPECT_FALSE(whole.has_more);
  EXPECT_TRUE(SliceMessages(history, 3, "nope").messages.empty());
  EXPECT_TRUE(SliceMessages(history, 0, "").messages.empty());
}

TEST(SubagentRuntimeTest, SpawnRunsTheChildAndReportsCompletion) {
  FakeHost host([](const ChildSpec& spec, const std::atomic<bool>&) {
    EXPECT_EQ(spec.prompt, "do the thing");
    return Completed("child answer");
  });
  DelegationRuntime runtime(host.Make());

  std::string error;
  const std::string session_id = runtime.Spawn("root", "look around", "do the thing", "worker", error);
  ASSERT_EQ(session_id, "child-1") << error;
  EXPECT_TRUE(runtime.WaitFor(session_id, 5000));

  const std::optional<Member> member = runtime.Find(session_id);
  ASSERT_TRUE(member.has_value());
  EXPECT_EQ(member->parent_session_id, "root");
  EXPECT_EQ(member->task, "look around");
  EXPECT_EQ(member->status, AgentStatus::kCompleted);
  EXPECT_EQ(runtime.FinalText(session_id), "child answer");
  EXPECT_EQ(runtime.Status(session_id), AgentStatus::kCompleted);
  EXPECT_EQ(host.titles, std::vector<std::string>{"look around"});
  EXPECT_EQ(host.agents, std::vector<std::string>{"worker"});
  ASSERT_EQ(runtime.MembersUnder("root").size(), 1u);
}

TEST(SubagentRuntimeTest, SpawnFailsWhenTheChildSessionCannotBeCreated) {
  FakeHost host([](const ChildSpec&, const std::atomic<bool>&) { return Completed("x"); });
  host.create_error = true;
  DelegationRuntime runtime(host.Make());
  std::string error;
  EXPECT_TRUE(runtime.Spawn("root", "look", "go", "worker", error).empty());
  EXPECT_FALSE(error.empty());
}

TEST(SubagentRuntimeTest, ARuntimeWithoutAHostRefusesToSpawn) {
  DelegationRuntime runtime(Runner{});
  std::string error;
  EXPECT_TRUE(runtime.Spawn("root", "look", "go", "worker", error).empty());
  EXPECT_EQ(error, "this host cannot run a delegated agent.");
}

TEST(SubagentRuntimeTest, StopCascadesToTheTargetsDescendants) {
  FakeHost host([](const ChildSpec&, const std::atomic<bool>& cancel) {
    return UntilCancelled(cancel);
  });
  DelegationRuntime runtime(host.Make());

  std::string error;
  const std::string first = runtime.Spawn("root", "first", "go", "worker", error);
  ASSERT_FALSE(first.empty()) << error;
  const std::string nested = runtime.Spawn(first, "nested", "go", "worker", error);
  ASSERT_FALSE(nested.empty()) << error;
  const std::string sibling = runtime.Spawn("root", "sibling", "go", "worker", error);
  ASSERT_FALSE(sibling.empty()) << error;
  // Both children are inside root's tree; `nested` sits below `first`.
  EXPECT_EQ(runtime.MembersUnder("root").size(), 3u);

  const StopReceipt receipt = runtime.Stop("root", first);
  EXPECT_EQ(receipt.root_session_id, "root");
  ASSERT_TRUE(receipt.target_session_id.has_value());
  EXPECT_EQ(*receipt.target_session_id, first);
  EXPECT_FALSE(receipt.root_stopped);
  std::vector<std::string> expected_stopped{first, nested};
  EXPECT_EQ(receipt.stopped_session_ids, expected_stopped);
  EXPECT_TRUE(receipt.active_session_ids.empty());
  EXPECT_TRUE(receipt.failed_session_ids.empty());
  ASSERT_TRUE(runtime.WaitFor(first, 5000));
  ASSERT_TRUE(runtime.WaitFor(nested, 5000));
  EXPECT_EQ(runtime.Status(first), AgentStatus::kStopped);
  EXPECT_EQ(runtime.Status(nested), AgentStatus::kStopped);
  // The sibling was outside the subtree and keeps running.
  EXPECT_EQ(runtime.Status(sibling), AgentStatus::kRunning);
  runtime.Stop("root", std::nullopt);
}

TEST(SubagentRuntimeTest, StopReportsAFailedMemberInsteadOfStoppingIt) {
  FakeHost host([](const ChildSpec&, const std::atomic<bool>&) {
    ChildOutcome outcome;
    outcome.status = AgentStatus::kFailed;
    outcome.error_message = "the model rejected the request";
    return outcome;
  });
  DelegationRuntime runtime(host.Make());
  std::string error;
  const std::string child = runtime.Spawn("root", "look", "go", "worker", error);
  ASSERT_FALSE(child.empty()) << error;
  ASSERT_TRUE(runtime.WaitFor(child, 5000));

  const nlohmann::json receipt = ReceiptJson(runtime.Stop("root", std::nullopt));
  EXPECT_EQ(receipt["failedSessionIds"], nlohmann::json::array({child}));
  EXPECT_TRUE(receipt["stoppedSessionIds"].empty());
  EXPECT_TRUE(receipt["activeSessionIds"].empty());
  EXPECT_EQ(receipt["schemaVersion"], 1);
  EXPECT_EQ(receipt["rootSessionId"], "root");
  EXPECT_FALSE(receipt.contains("targetSessionId"));
  const std::optional<Member> member = runtime.Find(child);
  ASSERT_TRUE(member.has_value());
  EXPECT_EQ(member->error_message, "the model rejected the request");
}

TEST(SubagentRuntimeTest, StopOfTheWholeTreeStopsEveryMember) {
  FakeHost host([](const ChildSpec&, const std::atomic<bool>& cancel) {
    return UntilCancelled(cancel);
  });
  DelegationRuntime runtime(host.Make());
  std::string error;
  const std::string first = runtime.Spawn("root", "first", "go", "worker", error);
  const std::string second = runtime.Spawn(first, "second", "go", "worker", error);
  ASSERT_FALSE(second.empty()) << error;

  const StopReceipt receipt = runtime.Stop("root", std::nullopt);
  std::vector<std::string> expected{first, second};
  EXPECT_EQ(receipt.stopped_session_ids, expected);
  EXPECT_TRUE(receipt.active_session_ids.empty());
  EXPECT_EQ(runtime.MembersUnder("root").size(), 2u);
}

TEST(SubagentRuntimeTest, TheObserverHearsEveryStatusChange) {
  FakeHost host([](const ChildSpec&, const std::atomic<bool>& cancel) {
    for (int i = 0; i < 100 && !cancel.load(); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ChildOutcome outcome;
    outcome.status = AgentStatus::kCompleted;
    return outcome;
  });
  DelegationRuntime runtime(host.Make());
  std::atomic<int> notifications{0};
  std::string observed_root;
  std::mutex observed_mutex;
  runtime.SetObserver([&](const std::string& root) {
    notifications.fetch_add(1);
    std::lock_guard<std::mutex> lock(observed_mutex);
    observed_root = root;
  });

  std::string error;
  const std::string child = runtime.Spawn("root", "look", "go", "worker", error);
  ASSERT_FALSE(child.empty()) << error;
  ASSERT_TRUE(runtime.WaitFor(child, 5000));
  EXPECT_GE(notifications.load(), 2);  // queued, then completed
  std::lock_guard<std::mutex> lock(observed_mutex);
  EXPECT_EQ(observed_root, "root");
}


TEST(SubagentRuntimeTest, ASecondChildPastTheLimitIsRefused) {
  FakeHost host([](const ChildSpec&, const std::atomic<bool>& cancel) {
    return UntilCancelled(cancel);
  });
  DelegationRuntime runtime(host.Make());
  runtime.SetConcurrencyLimit(2);
  EXPECT_EQ(runtime.ConcurrencyLimit(), 2);
  std::string error;
  std::string code;
  const std::string first = runtime.Spawn("root", "one", "go", "worker", error);
  ASSERT_FALSE(first.empty()) << error;
  const std::string second = runtime.Spawn("root", "two", "go", "worker", error);
  ASSERT_FALSE(second.empty()) << error;
  EXPECT_EQ(runtime.ActiveChildrenOf("root"), 2);

  const std::string third = runtime.Spawn("root", "three", "go", "worker", error, &code);
  EXPECT_TRUE(third.empty());
  EXPECT_EQ(code, std::string(kConcurrencyLimitCode));
  EXPECT_EQ(error, "the parent Session has reached its child-Agent concurrency limit.");
  // A parent of its own keeps its own occupancy.
  EXPECT_EQ(runtime.ActiveChildrenOf("other"), 0);

  runtime.Stop("root", std::nullopt);
}

TEST(SubagentRuntimeTest, TheDefaultConcurrencyLimitIsTheReferenceFour) {
  FakeHost host([](const ChildSpec&, const std::atomic<bool>& cancel) {
    return UntilCancelled(cancel);
  });
  DelegationRuntime runtime(host.Make());
  EXPECT_EQ(runtime.ConcurrencyLimit(), kDefaultConcurrencyLimit);
  EXPECT_EQ(runtime.ConcurrencyLimit(), 4);
}

TEST(DelegationModelTest, TheTaskModelWinsThenTheWorkerSubagentModelThenTheParent) {
  const std::string parent = "minimax/MiniMax-M4";
  const std::string flash = "minimax/MiniMax-M3.1-Flash";
  const std::string other = "minimax/MiniMax-M3";

  // No task model, a configured subagentModel: the worker child runs it.
  ChildModelChoice choice = ChooseChildModel("worker", "", flash, parent);
  EXPECT_EQ(choice.model, flash);
  EXPECT_EQ(choice.source, ModelSource::kSubagentModel);

  // The task names a model: it wins over the configuration.
  choice = ChooseChildModel("worker", other, flash, parent);
  EXPECT_EQ(choice.model, other);
  EXPECT_EQ(choice.source, ModelSource::kTask);

  // Neither: the parent's model.
  choice = ChooseChildModel("worker", "", "", parent);
  EXPECT_EQ(choice.model, parent);
  EXPECT_EQ(choice.source, ModelSource::kParent);

  // subagentModel applies to the worker role only; explore and verifier keep the parent.
  EXPECT_EQ(ChooseChildModel("explore", "", flash, parent).model, parent);
  EXPECT_EQ(ChooseChildModel("verifier", "", flash, parent).model, parent);
  EXPECT_EQ(ChooseChildModel("explore", "", flash, parent).source, ModelSource::kParent);
  // An explicit task model still applies to any role.
  EXPECT_EQ(ChooseChildModel("explore", other, flash, parent).model, other);
}

TEST(DelegationModelTest, RoleFollowsTheAgentNameTheTaskNamed) {
  EXPECT_EQ(RoleOf("worker"), "worker");
  EXPECT_EQ(RoleOf("explore"), "explore");
  EXPECT_EQ(RoleOf("verifier"), "verifier");
  EXPECT_EQ(RoleOf("main"), "other");
  EXPECT_EQ(RoleOf("mavis"), "other");
  EXPECT_STREQ(ModelSourceName(ModelSource::kSubagentModel), "subagentModel");
}

TEST(DelegationUsageTest, CoordinatorAndWorkerTokensAndTheWorkerShare) {
  // Parent 100 tokens, child 300 tokens: the worker carries 0.75 of the tree.
  const DelegationTokens tokens = SummarizeDelegationTokens(
      {{"coordinator", 100}, {"worker", 300}});
  EXPECT_EQ(tokens.coordinator_tokens, 100);
  EXPECT_EQ(tokens.worker_tokens, 300);
  EXPECT_NEAR(tokens.worker_share, 0.75, 0.005);

  // Several Turns add up; a tree with no tokens has no share.
  const DelegationTokens summed = SummarizeDelegationTokens(
      {{"coordinator", 40}, {"coordinator", 60}, {"worker", 100}, {"worker", 200}});
  EXPECT_EQ(summed.coordinator_tokens, 100);
  EXPECT_EQ(summed.worker_tokens, 300);
  EXPECT_NEAR(summed.worker_share, 0.75, 0.005);
  EXPECT_DOUBLE_EQ(SummarizeDelegationTokens({}).worker_share, 0.0);
}

}  // namespace
}  // namespace mcode::agent_modules::subagent
