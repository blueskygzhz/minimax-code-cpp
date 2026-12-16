#include <atomic>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "agent-modules/context-manager/compaction.h"
#include "agent-modules/segment-compaction/coordinator.h"
#include "config/config.h"
#include "config/data_dir.h"
#include "agent-modules/session-report/llm_call_report_store.h"
#include "local-runtime-v2/session_store.h"
#include "local-runtime-v2/turn_service.h"

namespace mcode::app {
namespace fs = std::filesystem;

namespace {

using agent_runtime::AssistantMessage;
using agent_runtime::ModelConfig;
using agent_runtime::StopReason;
using agent_runtime::TextBlock;

// A checkpoint answer the segment protocol accepts.
std::string ValidAnswer() {
  return "## 目标与当前话题\n测试目标\n\n## 进行中的事与下一步\n（无）\n\n## 刚完成的事\n（无）\n\n"
         "## 等待中的事\n（无）\n\n## 检索线索\n（无）\n\n<ledger_delta>\n</ledger_delta>\n"
         "<media_descriptions>\n</media_descriptions>";
}

class ReplayProvider : public agent_runtime::Provider {
 public:
  explicit ReplayProvider(std::shared_ptr<std::deque<AssistantMessage>> script)
      : script_(std::move(script)) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context&,
                          const agent_runtime::StreamCallbacks& callbacks) override {
    AssistantMessage message = script_->front();
    script_->pop_front();
    if (!message.error_message && callbacks.on_text_delta) {
      const std::string text = agent_runtime::TextOf(message);
      if (!text.empty()) callbacks.on_text_delta(text);
    }
    return message;
  }

 private:
  std::shared_ptr<std::deque<AssistantMessage>> script_;
};

AssistantMessage Text(const std::string& text) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  message.stop_reason = StopReason::kStop;
  return message;
}

// The Session commands of `mcode exec` (see app::SessionCommand) run no Turn: a context reset, a
// manual compaction and the idle trace the host polls.
class SessionCommandTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-session-command-" + std::to_string(getpid()));
    workspace_ = root_ / "workspace";
    fs::create_directories(workspace_);
    config::RuntimePaths paths = config::ResolveRuntimePaths(root_ / "data");
    store_ = std::make_unique<SessionStore>(paths);
    config_ = config::DefaultConfig();
    config_.providers["minimax"].api_key = "test-key";
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  TurnRequest Request(const std::string& prompt) {
    TurnRequest request;
    request.prompt = prompt;
    request.model = agent_runtime::ModelReference{"minimax", "MiniMax-M3.1-Flash", ""};
    request.workspace = workspace_;
    request.segment_profile = true;
    return request;
  }

  // A Session with answered Turns on the segment profile. The answers are long enough that a
  // rebuilt history is smaller than the ledger it replaces, which a manual compaction requires.
  std::string SeedSession(TurnService& service, std::shared_ptr<std::deque<AssistantMessage>> script,
                          int turns = 4) {
    service.SetProviderFactory([script](agent_runtime::Api) {
      return std::unique_ptr<agent_runtime::Provider>(new ReplayProvider(script));
    });
    std::string session_id;
    for (int index = 0; index < turns; ++index) {
      script->push_back(Text("answer " + std::to_string(index) + " " + LongAnswer()));
      TurnRequest request = Request("question " + std::to_string(index));
      if (!session_id.empty()) request.session_id = session_id;
      const RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);
      EXPECT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
      session_id = outcome.ids.session_id;
    }
    return session_id;
  }

  // About 12 000 tokens of history: more than the retained-recent share (22% of the rebuild
  // budget), so a rebuilt segment is smaller than the ledger it replaces.
  static std::string HugeAnswer() {
    std::string text;
    for (int index = 0; index < 130; ++index) text += "lorem ipsum dolor sit amet ";
    return text;
  }

  static std::string LongAnswer() {
    std::string text;
    for (int index = 0; index < 60; ++index) text += "lorem ipsum dolor sit amet ";
    return text;
  }

  fs::path root_;
  fs::path workspace_;
  config::Config config_;
  std::unique_ptr<SessionStore> store_;
};

TEST_F(SessionCommandTest, AContextResetReplacesTheHistoryWithOneHeader) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::deque<AssistantMessage>>();
  const std::string session_id = SeedSession(service, script);

  std::vector<agent_modules::segment_compaction::SegmentTraceEvent> traces;
  TurnRequest reset = Request("");
  reset.prompt.clear();
  reset.session_id = session_id;
  reset.command = SessionCommand::kResetContext;
  reset.on_segment_trace = [&traces](const agent_modules::segment_compaction::SegmentTraceEvent& e) {
    traces.push_back(e);
  };
  const RunOutcome outcome =
      service.RunSessionCommand(reset, agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;

  protocol::SessionMetadata loaded;
  std::string error;
  ASSERT_TRUE(store_->Load(session_id, loaded, error)) << error;
  const std::vector<agent_runtime::Message> ledger = store_->LoadLedger(loaded, error);
  // The reset history is one handoff header (context reset spec 4).
  ASSERT_EQ(ledger.size(), 1u);
  EXPECT_TRUE(agent_modules::context_manager::IsCompactionSummaryMessage(ledger.front()));
  EXPECT_NE(std::get<agent_runtime::UserMessage>(ledger.front()).text.find("bunny-handoff"),
            std::string::npos);
  // The reset is traced as the profile's own step.
  bool traced = false;
  for (const agent_modules::segment_compaction::SegmentTraceEvent& event : traces) {
    if (event.trigger == "user_reset" && event.outcome == "completed") traced = true;
  }
  EXPECT_TRUE(traced);
}

TEST_F(SessionCommandTest, AManualCompactionRebuildsAHistoryItCanShrink) {
  // A history larger than the rebuilt segment keeps: the retained recent turns fit their share, so
  // the replacement is smaller than the ledger it replaces (spec 12, prepareCommit).
  protocol::SessionMetadata metadata;
  metadata.session_id = "session-for-manual-compaction";
  metadata.workspace_dir = workspace_.string();
  metadata.kind = protocol::SessionKind::kConversation;
  metadata.type = protocol::SessionTypeView::kRoot;
  metadata.created_at_ms = 1;
  metadata.updated_at_ms = 1;
  metadata.title = "manual";
  std::string error;
  ASSERT_TRUE(store_->Create(metadata, error)) << error;
  std::vector<agent_runtime::Message> history;
  const std::string long_text = HugeAnswer();
  for (int index = 0; index < 12; ++index) {
    history.push_back(agent_runtime::UserMessage{"question " + std::to_string(index), 1});
    AssistantMessage answer;
    answer.content.push_back(TextBlock{long_text});
    answer.stop_reason = StopReason::kStop;
    history.push_back(answer);
  }
  ASSERT_TRUE(store_->AppendLedger(metadata, history, error)) << error;

  TurnService service(config_, *store_);
  auto script = std::make_shared<std::deque<AssistantMessage>>();
  // The checkpoint call of the manual compaction.
  script->push_back(Text(ValidAnswer()));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ReplayProvider(script));
  });

  const SessionPaths report_paths = store_->PathsFor(metadata);
  agent_modules::session_report::LlmCallReportStore reports(
      report_paths.dir, report_paths.dir / "snapshots");
  agent_modules::session_report::LlmCallEnvelope envelope;
  envelope.system_prompt = "prepared call";
  ASSERT_TRUE(reports.WriteCurrent(envelope, error)) << error;
  {
    // A non-directory snapshot path makes report freezing fail after the ledger commits.
    std::ofstream snapshots_path(report_paths.dir / "snapshots");
    ASSERT_TRUE(snapshots_path);
    snapshots_path << "not a directory";
  }

  TurnRequest compact = Request("");
  compact.prompt.clear();
  compact.session_id = metadata.session_id;
  compact.command = SessionCommand::kCompact;
  std::vector<agent_modules::segment_compaction::SegmentTraceEvent> traces;
  compact.on_segment_trace = [&traces](
                                 const agent_modules::segment_compaction::SegmentTraceEvent& e) {
    traces.push_back(e);
  };
  std::vector<std::string> warnings;
  agent_core::TurnEvents events;
  events.on_warning = [&warnings](const std::string& warning) { warnings.push_back(warning); };
  const RunOutcome outcome = service.RunSessionCommand(compact, events, nullptr);
  std::string diagnostics;
  for (const agent_modules::segment_compaction::SegmentTraceEvent& event : traces) {
    diagnostics += event.trigger + "/" + event.outcome + ":" + event.reason + " ";
  }
  ASSERT_EQ(outcome.status, protocol::ExecStatus::kSucceeded)
      << outcome.error.message << " traces: " << diagnostics;
  ASSERT_EQ(warnings.size(), 1u);
  EXPECT_NE(warnings.front().find("session_llm_call_evidence_failed:"), std::string::npos);
  EXPECT_TRUE(fs::exists(report_paths.dir / "llm-call.json"));

  protocol::SessionMetadata loaded;
  ASSERT_TRUE(store_->Load(metadata.session_id, loaded, error)) << error;
  const std::vector<agent_runtime::Message> ledger = store_->LoadLedger(loaded, error);
  ASSERT_FALSE(ledger.empty());
  // The rebuilt segment's header leads it, and the history is smaller than it was.
  EXPECT_TRUE(agent_modules::context_manager::IsCompactionSummaryMessage(ledger.front()));
  EXPECT_LT(ledger.size(), history.size());
  // The manual commit is traced once (spec 17.1).
  bool committed = false;
  for (const agent_modules::segment_compaction::SegmentTraceEvent& event : traces) {
    if (event.trigger == "manual" && event.outcome == "committed") committed = true;
  }
  EXPECT_TRUE(committed);
}

TEST_F(SessionCommandTest, AManualCompactionRefusesAHistoryItCannotShrink) {
  // Every turn of a short history fits the retained-recent share: the rebuild would not be smaller,
  // so the commit refuses it and the reference reports nothing to compact.
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::deque<AssistantMessage>>();
  const std::string session_id = SeedSession(service, script, /*turns=*/2);
  script->push_back(Text(ValidAnswer()));

  TurnRequest compact = Request("");
  compact.prompt.clear();
  compact.session_id = session_id;
  compact.command = SessionCommand::kCompact;
  std::vector<agent_modules::segment_compaction::SegmentTraceEvent> traces;
  compact.on_segment_trace = [&traces](
                                 const agent_modules::segment_compaction::SegmentTraceEvent& e) {
    traces.push_back(e);
  };
  const RunOutcome outcome =
      service.RunSessionCommand(compact, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kFailed);
  EXPECT_EQ(outcome.error.code, "NOTHING_TO_COMPACT");
  ASSERT_FALSE(traces.empty());
  EXPECT_EQ(traces.back().trigger, "manual");
  EXPECT_EQ(traces.back().outcome, "failed");
}

TEST_F(SessionCommandTest, AManualCompactionWithoutAProfileIsRefused) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::deque<AssistantMessage>>();
  const std::string session_id = SeedSession(service, script);
  TurnRequest compact = Request("");
  compact.prompt.clear();
  compact.session_id = session_id;
  compact.segment_profile = false;
  compact.command = SessionCommand::kCompact;
  const RunOutcome outcome =
      service.RunSessionCommand(compact, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kFailed);
  EXPECT_EQ(outcome.error.code, "NOTHING_TO_COMPACT");
}

TEST_F(SessionCommandTest, ACommandWithoutASessionFailsWithNotFound) {
  TurnService service(config_, *store_);
  TurnRequest reset = Request("");
  reset.prompt.clear();
  reset.command = SessionCommand::kResetContext;
  const RunOutcome outcome =
      service.RunSessionCommand(reset, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kFailed);
  EXPECT_EQ(outcome.error.code, "NOT_FOUND");
}

TEST_F(SessionCommandTest, TheIdleTraceIsDeliveredWhenTheHostPollsIt) {
  TurnService service(config_, *store_);
  auto script = std::make_shared<std::deque<AssistantMessage>>();
  std::vector<agent_modules::segment_compaction::SegmentIdleEvent> idle;
  // The reference schedules its idle trace with a timer; this port polls, and the threshold is the
  // profile's (idle_trace_ms). Zero makes the trace immediate.
  agent_modules::segment_compaction::CoordinatorOptions options;
  options.idle_trace_ms = 0;

  script->push_back(Text("first answer"));
  service.SetProviderFactory([script](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new ReplayProvider(script));
  });
  TurnRequest turn = Request("hello");
  turn.segment_options = options;
  turn.on_segment_idle = [&idle](const agent_modules::segment_compaction::SegmentIdleEvent& e) {
    idle.push_back(e);
  };
  const RunOutcome first = service.Run(turn, agent_core::TurnEvents{}, nullptr);
  ASSERT_EQ(first.status, protocol::ExecStatus::kSucceeded);
  EXPECT_TRUE(idle.empty());

  TurnRequest check = Request("");
  check.prompt.clear();
  check.session_id = first.ids.session_id;
  check.command = SessionCommand::kCheckIdle;
  check.segment_profile = false;
  check.idle_timeout_ms = 100;
  const RunOutcome polled =
      service.RunSessionCommand(check, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(polled.status, protocol::ExecStatus::kSucceeded);
  ASSERT_EQ(idle.size(), 1u);
  EXPECT_EQ(idle.front().phase, "idle");
  EXPECT_FALSE(idle.front().continued);
}

}  // namespace
}  // namespace mcode::app
