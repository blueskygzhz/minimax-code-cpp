// The PTC program clock shared by one reply's run_code calls: batch start and raise, admission
// pauses, the foreground bash extension, and a running program following the batch deadline.
//
// Time is injected everywhere (PtcBatchClock takes the reading; run_code takes a PtcClockMs), so
// the deadline arithmetic is exact. The worker is a shell script that logs what it was started
// with and what the host sent it, which keeps the run_code tests independent of node and QuickJS.
// Real time only enters in the two short sleeps of the running-program tests (300 ms each).

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include <unistd.h>

#include <gtest/gtest.h>

#include "agent-core/tools.h"
#include "agent-core/turn_runner.h"
#include "agent-runtime/provider.h"
#include "agent-tools/ptc_batch_clock.h"
#include "agent-tools/ptc_tool.h"

namespace mcode::agent_tools {
namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;
using agent_runtime::AssistantMessage;
using agent_runtime::ContentBlock;
using agent_runtime::ModelConfig;
using agent_runtime::StopReason;
using agent_runtime::TextBlock;
using agent_runtime::ToolCallBlock;

// ---------------------------------------------------------------------------------------------
// PtcBatchClock alone: the arithmetic of upstream BatchClock.
// ---------------------------------------------------------------------------------------------

TEST(PtcBatchClock, DeadlineIsStartPlusWallClockPlusAdmissionPauses) {
  PtcBatchClock clock(1000, 5000);
  EXPECT_EQ(clock.DeadlineAtMs(1000), 6000);

  ASSERT_TRUE(clock.BeginPause(2000));
  EXPECT_TRUE(clock.Paused());
  // While the pause is open the deadline moves with the clock: the time left stays the same.
  EXPECT_EQ(clock.DeadlineAtMs(3000), 7000);
  EXPECT_EQ(clock.DeadlineAtMs(3000) - 3000, 6000 - 2000);

  clock.EndPause(3000);
  EXPECT_FALSE(clock.Paused());
  EXPECT_EQ(clock.PausedMs(9000), 1000);
  EXPECT_EQ(clock.DeadlineAtMs(9000), 7000);
}

// Check A at the clock: a later run_code raises the wall clock and never restarts it.
TEST(PtcBatchClock, RaiseKeepsTheStartAndTakesTheLargerWallClock) {
  PtcBatchClock clock(0, 60000);
  clock.Raise(30000);  // smaller: ignored
  EXPECT_EQ(clock.DeadlineAtMs(10000), 60000);
  clock.Raise(300000);
  EXPECT_EQ(clock.DeadlineAtMs(10000), 300000);
  EXPECT_EQ(clock.DeadlineAtMs(10000) - 10000, 290000);
}

// Check C at the clock: a 1000 ms pause moves the deadline by exactly 1000 ms, and the program's
// own time (wall clock minus time spent running) is not reduced by it.
TEST(PtcBatchClock, AdmissionPauseMovesTheDeadlineWithoutCostingProgramTime) {
  PtcBatchClock clock(0, 5000);
  ASSERT_TRUE(clock.BeginPause(1000));
  clock.EndPause(2000);
  EXPECT_EQ(clock.DeadlineAtMs(2000), 6000);
  EXPECT_EQ(clock.PausedMs(2000), 1000);
  // Program time used so far is 1000 ms (0..1000); 4000 ms of the 5000 remain.
  EXPECT_EQ(clock.DeadlineAtMs(2000) - 2000, 4000);
}

TEST(PtcBatchClock, OverlappingAdmissionsHoldTheClockUntilTheLastEnds) {
  PtcBatchClock clock(0, 5000);
  ASSERT_TRUE(clock.BeginPause(1000));
  ASSERT_TRUE(clock.BeginPause(1500));
  clock.EndPause(2000);
  EXPECT_TRUE(clock.Paused());
  clock.EndPause(3000);
  EXPECT_FALSE(clock.Paused());
  // Paused from 1000 until 3000, once.
  EXPECT_EQ(clock.PausedMs(4000), 2000);
  EXPECT_EQ(clock.DeadlineAtMs(4000), 7000);
}

TEST(PtcBatchClock, ExpiredBatchIsNotPausedAndNotRevived) {
  PtcBatchClock clock(0, 1000);
  EXPECT_FALSE(clock.BeginPause(1000));
  EXPECT_FALSE(clock.Paused());
  EXPECT_EQ(clock.DeadlineAtMs(1000), 1000);
}

// Check D at the clock: a foreground bash asking 90 s with 10 s left extends the deadline to now +
// timeout + 5 s margin.
TEST(PtcBatchClock, BashTimeoutLongerThanTheRemainderExtendsToItPlusTheMargin) {
  PtcBatchClock clock(0, 10000);
  const auto extension = clock.ExtendForChildTimeout(0, 90000);
  ASSERT_TRUE(extension.has_value());
  EXPECT_EQ(extension->remaining_ms, 10000);
  EXPECT_EQ(extension->extended_remaining_ms, 95000);
  EXPECT_FALSE(extension->capped);
  EXPECT_EQ(clock.DeadlineAtMs(0), 95000);
  EXPECT_EQ(kPtcChildTimeoutMarginMs, 5000);
}

TEST(PtcBatchClock, BashExtensionIsCappedAtOneHourOfProgramTime) {
  PtcBatchClock clock(0, 10000);
  const auto extension = clock.ExtendForChildTimeout(0, 7200000);
  ASSERT_TRUE(extension.has_value());
  EXPECT_TRUE(extension->capped);
  EXPECT_EQ(clock.DeadlineAtMs(0), kPtcMaxWallClockMs);
}

// The one-hour cap counts program time only: a pause moves it too.
TEST(PtcBatchClock, BashExtensionCapIgnoresAdmissionPauses) {
  PtcBatchClock clock(0, 10000);
  ASSERT_TRUE(clock.BeginPause(100));
  clock.EndPause(1100);
  ASSERT_TRUE(clock.ExtendForChildTimeout(2000, 7200000).has_value());
  EXPECT_EQ(clock.DeadlineAtMs(2000), kPtcMaxWallClockMs + 1000);
}

TEST(PtcBatchClock, BashTimeoutThatFitsTheRemainderDoesNotExtend) {
  PtcBatchClock clock(0, 10000);
  EXPECT_FALSE(clock.ExtendForChildTimeout(0, 5000).has_value());
  EXPECT_FALSE(clock.ExtendForChildTimeout(0, 0).has_value());
  EXPECT_EQ(clock.DeadlineAtMs(0), 10000);
  // An expired program is not revived by a bash timeout.
  EXPECT_FALSE(clock.ExtendForChildTimeout(10000, 90000).has_value());
  EXPECT_EQ(clock.DeadlineAtMs(10000), 10000);
}

// ---------------------------------------------------------------------------------------------
// run_code with a shell worker and an injected clock.
// ---------------------------------------------------------------------------------------------

class ScopedEnv {
 public:
  explicit ScopedEnv(std::string name) : name_(std::move(name)) {
    if (const char* value = std::getenv(name_.c_str()); value != nullptr) {
      had_previous_ = true;
      previous_ = value;
    }
  }
  ~ScopedEnv() {
    if (had_previous_) {
      setenv(name_.c_str(), previous_.c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
  }
  void Set(const std::string& value) { setenv(name_.c_str(), value.c_str(), 1); }

 private:
  std::string name_;
  std::string previous_;
  bool had_previous_ = false;
};

// Returns one `printf` line that emits `message` to the host.
std::string Emit(const json& message) {
  return "printf '%s\\n' '" + message.dump() + "'\n";
}

// Reads the JSON lines of a file the worker appended to.
std::vector<json> ReadLines(const fs::path& path) {
  std::vector<json> lines;
  std::ifstream in(path);
  for (std::string line; std::getline(in, line);) {
    if (!line.empty()) lines.push_back(json::parse(line));
  }
  return lines;
}

// The worker a test runs as MINIMAX_PTC_WORKER_SCRIPT. It logs its start message, then, when
// `call` is set, emits that one tool call and waits for its result (logging the wall_clock
// messages the host sends meanwhile). `marker` limits the call to the first program that runs
// with it; without one, every program makes the call.
std::string WorkerScript(const fs::path& start_log, const fs::path& clock_log,
                         const std::optional<json>& call, const fs::path& marker) {
  std::string body;
  if (call) {
    const std::string wait =
        "while IFS= read -r line; do\n"
        "  case \"$line\" in\n"
        "    *'\"tool_result\"'*) break ;;\n"
        "    *'\"wall_clock\"'*) printf '%s\\n' \"$line\" >> '" + clock_log.string() + "' ;;\n"
        "  esac\n"
        "done\n";
    const std::string block = Emit(*call) + wait;
    if (marker.empty()) {
      body += block;
    } else {
      body += "if [ ! -f '" + marker.string() + "' ]; then\ntouch '" + marker.string() + "'\n" +
              block + "fi\n";
    }
  }
  body += Emit(json{{"type", "completed"}, {"valueJson", "1"}});
  return "#!/bin/sh\n"
         "IFS= read -r start\n"
         "printf '%s\\n' \"$start\" >> '" +
         start_log.string() +
         "'\n"
         "printf '%s\\n' '{\"type\":\"ready\"}'\n" +
         body;
}

// A child tool for the Turn-runner test: it succeeds at once.
class ProbeTool : public agent_core::Tool {
 public:
  ProbeTool() {
    definition_.name = "probe";
    definition_.description = "probe";
    definition_.schema = {{"type", "object"}};
  }
  const agent_core::ToolDefinition& Definition() const override { return definition_; }
  agent_core::ToolResult Execute(const json&) override {
    return {definition_.name, "ok", false};
  }

 private:
  agent_core::ToolDefinition definition_;
};

// A nested probe result the run_code worker receives as a settled child call.
json ProbeResult() {
  return json{{"status", "complete"}, {"isError", false}, {"output", "ok"}};
}

class PtcBatchClockToolTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static int counter = 0;
    root_ = fs::temp_directory_path() / ("mcode-ptc-clock-" + std::to_string(getpid()) + "-" +
                                         std::to_string(++counter));
    fs::create_directories(root_);
    start_log_ = root_ / "starts.log";
    clock_log_ = root_ / "clock.log";
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  // Points run_code at a shell worker with this script.
  void UseWorker(const std::optional<json>& call = std::nullopt, const fs::path& marker = {}) {
    const fs::path script = root_ / "worker.sh";
    std::ofstream out(script, std::ios::binary);
    out << WorkerScript(start_log_, clock_log_, call, marker);
    out.close();
    node_.Set("/bin/sh");
    script_.Set(script.string());
  }

  // The maxWallClockMs of every program the worker was started with, in order.
  std::vector<std::int64_t> StartedWallClocks() const {
    std::vector<std::int64_t> values;
    for (const json& start : ReadLines(start_log_)) {
      values.push_back(start["limits"]["maxWallClockMs"].get<std::int64_t>());
    }
    return values;
  }

  PtcClockMs Clock() {
    return [this] { return now_.load(); };
  }

  // Calls run_code with the given timeout_ms (omitted when nullopt).
  agent_core::ToolResult RunCode(agent_core::Tool& tool, std::optional<std::int64_t> timeout_ms) {
    json args{{"code", "return 1;"}, {"description", "batch clock"}};
    if (timeout_ms) args["timeout_ms"] = *timeout_ms;
    return tool.Execute(args);
  }

  fs::path root_;
  fs::path start_log_;
  fs::path clock_log_;
  ScopedEnv node_{"MINIMAX_NODE"};
  ScopedEnv script_{"MINIMAX_PTC_WORKER_SCRIPT"};
  std::atomic<std::int64_t> now_{0};
};

// Check A: run_code calls of one reply share one batch clock. The second call does not restart
// it (its 30 s is not a fresh 30 s, and the first 60 s is not reset), and a larger timeout_ms
// raises the shared wall clock.
TEST_F(PtcBatchClockToolTest, SameReplyRunCodeCallsShareTheBatchClock) {
  UseWorker();
  auto tool = MakeRunCodeTool(root_, {"probe"}, nullptr, nullptr, nullptr, Clock());
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  nested->SetNestedToolExecutor([](const std::string&, const json&) { return ProbeResult(); });
  nested->SetNestedToolReply(7);

  now_ = 0;
  EXPECT_FALSE(RunCode(*tool, 60000).is_error);
  now_ = 10000;
  EXPECT_FALSE(RunCode(*tool, 30000).is_error);  // deadline 60000 stays; 50000 left
  now_ = 20000;
  EXPECT_FALSE(RunCode(*tool, 300000).is_error);  // raised to 300000 from the same start

  EXPECT_EQ(StartedWallClocks(), (std::vector<std::int64_t>{60000, 50000, 280000}));
}

// Check B: a batch whose deadline has passed refuses run_code without starting the worker, and a
// larger timeout_ms does not revive it.
TEST_F(PtcBatchClockToolTest, ExpiredBatchRefusesRunCodeWithoutStartingAWorker) {
  UseWorker();
  auto tool = MakeRunCodeTool(root_, {"probe"}, nullptr, nullptr, nullptr, Clock());
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  nested->SetNestedToolExecutor([](const std::string&, const json&) { return ProbeResult(); });
  nested->SetNestedToolReply(8);

  now_ = 0;
  ASSERT_FALSE(RunCode(*tool, 1000).is_error);
  ASSERT_EQ(StartedWallClocks().size(), 1u);

  now_ = 1000;  // remaining 0
  const agent_core::ToolResult expired = RunCode(*tool, 1000);
  EXPECT_TRUE(expired.is_error);
  EXPECT_EQ(expired.error_code, "PTC_BATCH_EXPIRED");
  EXPECT_EQ(expired.text,
            "<ptc_error code=\"PTC_BATCH_EXPIRED\">PTC batch deadline has expired.</ptc_error>");
  const agent_core::ToolResult still_expired = RunCode(*tool, 600000);
  EXPECT_EQ(still_expired.error_code, "PTC_BATCH_EXPIRED");

  // Only the first program ever started: the refused calls logged no start.
  EXPECT_EQ(StartedWallClocks().size(), 1u);
}

// Check C through the tool: a child admission of 2000 ms (approval) holds the program clock. The
// next run_code of the reply starts with 4000 ms, not 2000, and the worker is told the clock is
// paused and then how much is left.
TEST_F(PtcBatchClockToolTest, ChildAdmissionHoldsTheProgramClock) {
  UseWorker(json{{"type", "tool_call"}, {"requestId", "ptc-1"}, {"name", "probe"},
                 {"argsJson", "{}"}},
            root_ / "probed");
  auto tool = MakeRunCodeTool(root_, {"probe"}, nullptr, nullptr, nullptr, Clock());
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  nested->SetNestedToolReply(9);
  nested->SetNestedToolExecutor([&](const std::string&, const json&) {
    now_ = 1000;
    nested->BeginNestedAdmission();  // an approval the user takes two seconds over
    now_ = 3000;
    nested->EndNestedAdmission();
    return ProbeResult();
  });

  now_ = 0;
  ASSERT_FALSE(RunCode(*tool, 5000).is_error);
  now_ = 3000;
  ASSERT_FALSE(RunCode(*tool, 1000).is_error);

  // Batch 5000 from 0, paused 2000: the deadline is 7000, so 4000 are left at 3000.
  EXPECT_EQ(StartedWallClocks(), (std::vector<std::int64_t>{5000, 4000}));
  const std::vector<json> sent = ReadLines(clock_log_);
  ASSERT_EQ(sent.size(), 2u);
  EXPECT_EQ(sent.front(), (json{{"type", "wall_clock"}, {"paused", true}}));
  EXPECT_EQ(sent.back(), (json{{"type", "wall_clock"}, {"remainingMs", 4000}}));
}

// Check D through the tool: a foreground bash child asking 90 s with 10 s left extends the batch,
// so a later run_code of the same reply starts with about 95 s, not 10 s.
TEST_F(PtcBatchClockToolTest, ForegroundBashTimeoutExtendsTheBatchClock) {
  UseWorker(json{{"type", "tool_call"}, {"requestId", "ptc-1"}, {"name", "bash"},
                 {"argsJson", json({{"command", "true"}, {"timeout_ms", 90000}}).dump()}},
            root_ / "bashed");
  auto tool = MakeRunCodeTool(root_, {"bash", "probe"}, nullptr, nullptr, nullptr, Clock());
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  nested->SetNestedToolReply(10);
  nested->SetNestedToolExecutor([&](const std::string& name, const json& args) {
    nested->ExtendNestedDeadline(name, args);
    return ProbeResult();
  });

  now_ = 0;
  ASSERT_FALSE(RunCode(*tool, 10000).is_error);
  // Same reply, same clock: the deadline is now 95000, so 95000 are left at 0.
  ASSERT_FALSE(RunCode(*tool, 10000).is_error);
  EXPECT_EQ(StartedWallClocks(), (std::vector<std::int64_t>{10000, 95000}));
}

// Check E: a running program follows an extended batch deadline. The child runs for 300 ms of
// real time while the injected clock moves past the original 1000 ms deadline; the program is
// not stopped there, and the worker is told the new time left.
TEST_F(PtcBatchClockToolTest, RunningProgramFollowsAnExtendedBatchDeadline) {
  UseWorker(json{{"type", "tool_call"}, {"requestId", "ptc-1"}, {"name", "bash"},
                 {"argsJson", json({{"command", "true"}, {"timeout_ms", 3000}}).dump()}},
            root_ / "bashed");
  auto tool = MakeRunCodeTool(root_, {"bash"}, nullptr, nullptr, nullptr, Clock());
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  nested->SetNestedToolReply(11);
  nested->SetNestedToolExecutor([&](const std::string& name, const json& args) {
    now_ = 900;  // the bash child is admitted with 100 ms of the 1000 ms left
    nested->ExtendNestedDeadline(name, args);  // deadline 900 + 3000 + 5000 = 8900
    agent_core::NestedCall call;
    call.execute = [this] {
      now_ = 2000;  // past the original deadline while the command runs
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
      return agent_core::ToolResult{"bash", "ok", false};
    };
    call.complete = [](const agent_core::ToolResult& result) {
      return json{{"status", "complete"}, {"isError", false}, {"output", result.text}};
    };
    return call;
  });

  now_ = 0;
  const agent_core::ToolResult result = RunCode(*tool, 1000);
  EXPECT_FALSE(result.is_error) << result.text;
  EXPECT_EQ(result.text, "1");
  EXPECT_EQ(result.error_code, "");
  // The extension reached the worker as the time left at 900: 8900 - 900.
  const std::vector<json> sent = ReadLines(clock_log_);
  ASSERT_FALSE(sent.empty());
  EXPECT_EQ(sent.back(), (json{{"type", "wall_clock"}, {"remainingMs", 8000}}));
}

// E on the real worker (scripts/ptc/worker.mjs). It runs only when MCODE_PTC_E2E_NODE names a
// Node.js 16+ binary with the worker's dependencies installed, from the repository root, as the
// existing end-to-end test does. The guest's own timer starts at 1000 ms of real time and the
// child runs 1200 ms, so the program finishes only if the worker re-armed its timer.
TEST_F(PtcBatchClockToolTest, RealWorkerFollowsAnExtendedBatchDeadline) {
  const char* node_path = std::getenv("MCODE_PTC_E2E_NODE");
  if (node_path == nullptr || *node_path == '\0') GTEST_SKIP() << "MCODE_PTC_E2E_NODE not set";
  if (!fs::exists("scripts/ptc/worker.mjs")) GTEST_SKIP() << "run from the repository root";
  node_.Set(node_path);
  auto tool = MakeRunCodeTool(root_, {"bash"}, nullptr, nullptr, nullptr, Clock());
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  nested->SetNestedToolReply(14);
  nested->SetNestedToolExecutor([&](const std::string& name, const json& args) {
    now_ = 900;
    nested->ExtendNestedDeadline(name, args);  // 900 + 3000 + 5000 = 8900
    agent_core::NestedCall call;
    call.execute = [this] {
      now_ = 2000;
      std::this_thread::sleep_for(std::chrono::milliseconds(1200));
      return agent_core::ToolResult{"bash", "ok", false};
    };
    call.complete = [](const agent_core::ToolResult& result) {
      return json{{"status", "complete"}, {"isError", false}, {"output", result.text}};
    };
    return call;
  });

  now_ = 0;
  const agent_core::ToolResult result = tool->Execute(json{
      {"code", "await tools.bash({ command: 'true', timeout_ms: 3000 }); return 1;"},
      {"description", "real worker"},
      {"timeout_ms", 1000}});
  EXPECT_FALSE(result.is_error) << result.text;
  EXPECT_EQ(result.text, "1");
}

// Control for E: the same program without the extension is stopped at the original deadline.
TEST_F(PtcBatchClockToolTest, RunningProgramStopsAtTheBatchDeadlineWithoutAnExtension) {
  UseWorker(json{{"type", "tool_call"}, {"requestId", "ptc-1"}, {"name", "bash"},
                 {"argsJson", json({{"command", "true"}, {"timeout_ms", 3000}}).dump()}},
            root_ / "bashed");
  auto tool = MakeRunCodeTool(root_, {"bash"}, nullptr, nullptr, nullptr, Clock());
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  nested->SetNestedToolReply(12);
  nested->SetNestedToolExecutor([&](const std::string&, const json&) {
    agent_core::NestedCall call;
    call.execute = [this] {
      now_ = 2000;
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
      return agent_core::ToolResult{"bash", "ok", false};
    };
    call.complete = [](const agent_core::ToolResult& result) {
      return json{{"status", "complete"}, {"isError", false}, {"output", result.text}};
    };
    return call;
  });

  now_ = 0;
  const agent_core::ToolResult result = RunCode(*tool, 1000);
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.error_code, "wall_clock_exceeded");
}

// ---------------------------------------------------------------------------------------------
// The turn runner: reply keys and admission pauses wired through RunTurn.
// ---------------------------------------------------------------------------------------------

class ScriptedProvider : public agent_runtime::Provider {
 public:
  explicit ScriptedProvider(std::vector<AssistantMessage> script)
      : script_(script.begin(), script.end()) {}

  AssistantMessage Stream(const ModelConfig&, const agent_runtime::Context&,
                          const agent_runtime::StreamCallbacks&) override {
    AssistantMessage next = script_.front();
    script_.pop_front();
    return next;
  }

 private:
  std::deque<AssistantMessage> script_;
};

AssistantMessage Reply(std::vector<ContentBlock> content, StopReason reason) {
  AssistantMessage message;
  message.content = std::move(content);
  message.stop_reason = reason;
  message.model = "test-model";
  return message;
}

// Two run_code calls in one assistant reply, each with a child probe. The authorizer of the probe
// takes 1000 ms, as an approval would. The second call asks 5000 ms and starts on the first one's
// batch: 10000 left at 1000 ms. Not 9000 (the approval would then have counted against it), and
// not 5000 (a fresh clock of its own).
TEST_F(PtcBatchClockToolTest, TurnRunnerRunsTwoRunCodeCallsOnOneBatchAndPausesForAuthorization) {
  UseWorker(json{{"type", "tool_call"}, {"requestId", "ptc-1"}, {"name", "probe"},
                 {"argsJson", "{}"}});
  agent_core::ToolRegistry tools;
  tools.Add(MakeRunCodeTool(root_, {"probe"}, nullptr, nullptr, nullptr, Clock()));
  tools.Add(std::make_unique<ProbeTool>());

  ScriptedProvider provider({
      Reply({ToolCallBlock{"c1", "run_code", json{{"code", "return 1;"},
                                                  {"description", "first"},
                                                  {"timeout_ms", 10000}}},
             ToolCallBlock{"c2", "run_code", json{{"code", "return 2;"},
                                                  {"description", "second"},
                                                  {"timeout_ms", 5000}}}},
            StopReason::kToolUse),
      Reply({TextBlock{"done"}}, StopReason::kStop),
  });
  agent_core::TurnOptions options;
  options.random_seed = 42;
  options.authorize = [this](const agent_core::ToolDefinition& definition, const json&,
                             std::string&) {
    if (definition.name == "probe") now_ = now_.load() + 1000;  // the approval takes 1000 ms
    return true;
  };
  agent_runtime::Context context;
  const agent_core::TurnResult result =
      agent_core::RunTurn(provider, ModelConfig{}, context, tools, agent_core::TurnEvents{},
                          options);

  EXPECT_EQ(result.status, agent_core::TurnStatus::kSucceeded);
  EXPECT_EQ(StartedWallClocks(), (std::vector<std::int64_t>{10000, 10000}));
}

}  // namespace
}  // namespace mcode::agent_tools
