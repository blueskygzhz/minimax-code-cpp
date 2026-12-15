#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include "code-sdk/args.h"
#include "code-sdk/client.h"
#include "code-sdk/errors.h"
#include "code-sdk/exec_process.h"
#include "code-sdk/protocol.h"
#include "code-sdk/thread.h"

namespace mcode::sdk {
namespace fs = std::filesystem;

namespace {

using Clock = std::chrono::steady_clock;

// Restores the shared process timings after a test shortened them.
class ScopedTimings {
 public:
  ScopedTimings() : saved_(process_timings) {}
  ~ScopedTimings() { process_timings = saved_; }

 private:
  ProcessTimings saved_;
};

// Changes the host working directory for resolve_from_cwd tests.
class ScopedCwd {
 public:
  explicit ScopedCwd(const fs::path& directory) : saved_(fs::current_path()) {
    fs::current_path(directory);
  }
  ~ScopedCwd() {
    std::error_code ec;
    fs::current_path(saved_, ec);
  }

 private:
  fs::path saved_;
};

class ScopedEnvironmentVariable {
 public:
  ScopedEnvironmentVariable(const std::string& name, const std::string& value) : name_(name) {
    if (const char* previous = std::getenv(name_.c_str())) previous_ = previous;
    setenv(name_.c_str(), value.c_str(), 1);
  }
  ~ScopedEnvironmentVariable() {
    if (previous_) {
      setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
  }

 private:
  std::string name_;
  std::optional<std::string> previous_;
};

double SecondsSince(Clock::time_point start) {
  return std::chrono::duration<double>(Clock::now() - start).count();
}

// Waits until a stand-in CLI has written its ready marker (bounded, so a broken stub fails).
void WaitForFile(const fs::path& path) {
  const Clock::time_point deadline = Clock::now() + std::chrono::seconds(20);
  while (!fs::exists(path) && Clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

const char* kStartedLine =
    R"({"schemaVersion":1,"sequence":1,"timestampMs":1,"runId":"exec_1","sessionId":"sess_1",)"
    R"("turnId":"turn_1","type":"exec.started"})";

const char* kSucceededResult =
    R"({"schemaVersion":1,"type":"exec.result","runId":"exec_1","sessionId":"sess_1",)"
    R"("turnId":"turn_1","status":"succeeded","durationMs":12,"output":"hello"})";

std::string CompletedLine(const std::string& result) {
  return R"({"schemaVersion":1,"sequence":2,"timestampMs":2,"runId":"exec_1","sessionId":"sess_1",)"
         R"("turnId":"turn_1","type":"exec.completed","result":)" +
         result + "}";
}

class CodeSdkTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-sdk-" + std::to_string(getpid()));
    fs::remove_all(root_);
    fs::create_directories(root_ / "workspace");
    fs::create_directories(root_ / "empty");
    unsetenv("MINIMAX_DATA_DIR");
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  // Writes an executable script at `path` with the given body.
  std::string WriteScript(const fs::path& path, const std::string& body) {
    fs::create_directories(path.parent_path());
    {
      std::ofstream out(path);
      out << body << "\n";
    }
    chmod(path.c_str(), 0755);
    return path.string();
  }

  // A stand-in that answers the SDK's version probe like the real CLI, then runs `body`.
  std::string WriteStub(const std::string& name, const std::string& body) {
    return WriteScript(root_ / name,
                       "#!/bin/sh\nif [ \"$1\" = \"--version\" ]; then echo 'mcode 0.8.5'; "
                       "exit 0; fi\n" +
                           body);
  }

  void WriteText(const fs::path& path, const std::string& content) {
    std::ofstream out(path);
    out << content;
  }

  std::string ReadFile(const fs::path& path) const {
    std::ifstream in(path);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
  }

  // Shell fragment that prints `lines` (each a complete JSON line) on stdout.
  static std::string Emit(const std::string& lines) {
    return "cat <<'EOF'\n" + lines + "\nEOF\n";
  }

  // Shell fragment for a Run that prints exec.started and then exec.completed with `result`.
  static std::string SuccessStdout(const std::string& result = kSucceededResult) {
    return Emit(std::string(kStartedLine) + "\n" + CompletedLine(result) + "\n");
  }

  // A CLI stand-in that records argv and stdin, then emits one successful Run.
  std::string RecordingStub() {
    return WriteStub("stub.sh",
                     "printf '%s\\n' \"$@\" > \"" + (root_ / "args.txt").string() + "\"\n"
                     "cat > \"" + (root_ / "stdin.txt").string() + "\"\n"
                     "cat <<'EOF'\n"
                     "{\"schemaVersion\":1,\"sequence\":1,\"timestampMs\":1,\"runId\":\"exec_1\","
                     "\"sessionId\":\"sess_1\",\"turnId\":\"turn_1\",\"type\":\"exec.started\"}\n"
                     "{\"schemaVersion\":1,\"sequence\":2,\"timestampMs\":2,\"runId\":\"exec_1\","
                     "\"sessionId\":\"sess_1\",\"turnId\":\"turn_1\",\"type\":\"item.started\","
                     "\"item\":{\"id\":\"m1\",\"type\":\"agent_message\",\"contentDelta\":\"hel\"}}\n"
                     "{\"schemaVersion\":1,\"sequence\":3,\"timestampMs\":3,\"runId\":\"exec_1\","
                     "\"sessionId\":\"sess_1\",\"turnId\":\"turn_1\",\"type\":\"item.updated\","
                     "\"item\":{\"id\":\"m1\",\"type\":\"agent_message\",\"contentDelta\":\"lo\"}}\n"
                     "{\"schemaVersion\":1,\"sequence\":4,\"timestampMs\":4,\"runId\":\"exec_1\","
                     "\"sessionId\":\"sess_1\",\"turnId\":\"turn_1\",\"type\":\"item.completed\","
                     "\"item\":{\"id\":\"m1\",\"type\":\"agent_message\",\"content\":\"hello\"}}\n"
                     "{\"schemaVersion\":1,\"sequence\":5,\"timestampMs\":5,\"runId\":\"exec_1\","
                     "\"sessionId\":\"sess_1\",\"turnId\":\"turn_1\",\"type\":\"item.completed\","
                     "\"item\":{\"id\":\"t1\",\"type\":\"tool_call\",\"toolCall\":{\"name\":\"bash\"}}}\n"
                     "{\"schemaVersion\":1,\"sequence\":6,\"timestampMs\":6,\"runId\":\"exec_1\","
                     "\"sessionId\":\"sess_1\",\"turnId\":\"turn_1\",\"type\":\"turn.completed\","
                     "\"durationMs\":12,\"usage\":{\"inputTokens\":3,\"outputTokens\":2,"
                     "\"totalTokens\":5}}\n"
                     "{\"schemaVersion\":1,\"sequence\":7,\"timestampMs\":7,\"runId\":\"exec_1\","
                     "\"sessionId\":\"sess_1\",\"turnId\":\"turn_1\",\"type\":\"exec.completed\","
                     "\"result\":{\"schemaVersion\":1,\"type\":\"exec.result\",\"runId\":\"exec_1\","
                     "\"sessionId\":\"sess_1\",\"turnId\":\"turn_1\",\"status\":\"succeeded\","
                     "\"durationMs\":12,\"output\":\"hello\","
                     "\"usage\":{\"inputTokens\":3,\"outputTokens\":2,\"totalTokens\":5}}}\n"
                     "EOF\n"
                     "exit 0");
  }

  fs::path root_;
};

TEST_F(CodeSdkTest, ArgsMirrorTheExecContract) {
  ThreadOptions thread;
  thread.cwd = "/tmp/work";
  thread.model = "minimax/MiniMax-M3";
  thread.effort = "high";
  thread.permission = PermissionPolicy::kFull;
  thread.prompt_mode = PromptMode::kCoding;

  ExecArgsInput input;
  input.thread = thread;
  input.run.files = {"a.txt"};
  input.run.timeout_ms = 2000;
  input.run.max_steps = 3;

  const std::vector<std::string> args = BuildExecArgs(input);
  ASSERT_GE(args.size(), 6u);
  EXPECT_EQ(args[0], "exec");
  EXPECT_EQ(args[1], "--output-format=stream-json");
  EXPECT_EQ(args[2], "--input=-");
  EXPECT_EQ(args[3], "--input-format=json");
  EXPECT_EQ(args[4], "--cwd=/tmp/work");
  EXPECT_NE(std::find(args.begin(), args.end(), "--model=minimax/MiniMax-M3"), args.end());
  EXPECT_NE(std::find(args.begin(), args.end(), "--permission=full"), args.end());
  EXPECT_NE(std::find(args.begin(), args.end(), "--prompt-mode=coding"), args.end());
  EXPECT_NE(std::find(args.begin(), args.end(), "--file=a.txt"), args.end());
  EXPECT_NE(std::find(args.begin(), args.end(), "--timeout=2000ms"), args.end());
  EXPECT_NE(std::find(args.begin(), args.end(), "--max-steps=3"), args.end());
  // A new Thread without a mode passes neither --mode nor --session.
  EXPECT_EQ(std::find(args.begin(), args.end(), "--session="), args.end());
  EXPECT_EQ(std::find(args.begin(), args.end(), "--mode=standard"), args.end());

  input.session_id = "sess_1";
  input.thread.mode = ContextMode::kStandard;
  const std::vector<std::string> resumed = BuildExecArgs(input);
  EXPECT_EQ(std::find(resumed.begin(), resumed.end(), "--mode=standard"), resumed.end());
  EXPECT_NE(std::find(resumed.begin(), resumed.end(), "--session=sess_1"), resumed.end());
}

TEST_F(CodeSdkTest, LightweightCannotBeResumed) {
  ThreadOptions thread;
  thread.mode = ContextMode::kLightweight;
  EXPECT_NO_THROW(ValidateThreadOptions(thread, false));
  EXPECT_THROW(ValidateThreadOptions(thread, true), Error);
}

TEST_F(CodeSdkTest, TimeoutLimitLeavesRoomForTheBackstop) {
  // The SDK backstop (timeoutMs + backstopExtraMs) must fit a signed 32-bit timer.
  EXPECT_EQ(kMaxTimeoutMs, 2147483647 - kBackstopExtraMs);
  EXPECT_EQ(process_timings.backstop_extra_ms, 90000);
  RunOptions run;
  run.timeout_ms = kMaxTimeoutMs;
  EXPECT_NO_THROW(ValidateRunOptions(run));
  run.timeout_ms = kMaxTimeoutMs + 1;
  EXPECT_THROW(ValidateRunOptions(run), Error);
}

TEST_F(CodeSdkTest, EventLinesAreValidated) {
  nlohmann::json event;
  bool blank = false;
  EXPECT_FALSE(ParseEventLine("   ", event, blank));
  EXPECT_TRUE(blank);
  EXPECT_THROW(ParseEventLine("not json", event, blank), Error);
  EXPECT_THROW(ParseEventLine(R"({"schemaVersion":2,"type":"exec.started","sessionId":"s"})",
                              event, blank),
               Error);
  EXPECT_THROW(ParseEventLine(R"({"schemaVersion":1,"type":"exec.started"})", event, blank),
               Error);
  EXPECT_TRUE(ParseEventLine(
      R"({"schemaVersion":1,"type":"exec.started","sessionId":"s","turnId":"t"})", event, blank));
  EXPECT_EQ(event["type"], "exec.started");
}

TEST_F(CodeSdkTest, ThreadRunsATurnAndMergesItems) {
  ClientOptions client;
  client.bin = RecordingStub();
  MCode sdk(client);

  ThreadOptions thread;
  thread.cwd = (root_ / "workspace").string();
  Thread client_thread = sdk.NewThread(thread);

  std::vector<std::string> types;
  const Turn turn = client_thread.Run("say hello", {},
                                      [&](const nlohmann::json& event) {
                                        types.push_back(event.value("type", std::string()));
                                      });
  EXPECT_EQ(turn.status, "succeeded");
  EXPECT_EQ(turn.final_response, "hello");
  EXPECT_EQ(turn.session_id, "sess_1");
  EXPECT_EQ(turn.turn_id, "turn_1");
  ASSERT_TRUE(turn.usage.has_value());
  EXPECT_EQ(turn.usage->total_tokens, 5);
  ASSERT_EQ(turn.items.size(), 2u);
  EXPECT_EQ(turn.items[0].id, "m1");
  EXPECT_EQ(turn.items[0].text, "hello");
  EXPECT_EQ(turn.items[1].kind, ThreadItem::Kind::kToolCall);
  EXPECT_EQ(turn.items[1].tool_call["name"], "bash");
  EXPECT_EQ(client_thread.session_id(), "sess_1");
  EXPECT_EQ(types.size(), 7u);
  EXPECT_EQ(types.front(), "exec.started");
  EXPECT_EQ(types.back(), "exec.completed");

  // The prompt travels as JSON on stdin; --input-format=json is on argv.
  const std::string stdin_text = ReadFile(root_ / "stdin.txt");
  const nlohmann::json payload = nlohmann::json::parse(stdin_text, nullptr, false);
  ASSERT_FALSE(payload.is_discarded());
  EXPECT_EQ(payload["prompt"], "say hello");
  const std::string args = ReadFile(root_ / "args.txt");
  EXPECT_NE(args.find("--input-format=json"), std::string::npos);
  EXPECT_NE(args.find("--output-format=stream-json"), std::string::npos);
}

TEST_F(CodeSdkTest, ThreadDeduplicatesSnapshotsAndIgnoresUnknownItemTypes) {
  const std::string item_events =
      std::string(kStartedLine) + "\n" +
      R"({"schemaVersion":1,"sequence":2,"timestampMs":2,"runId":"exec_1","sessionId":"sess_1","turnId":"turn_1","type":"item.started","item":{"id":"m1","type":"agent_message","content":"snapshot"}})" +
      "\n" +
      R"({"schemaVersion":1,"sequence":3,"timestampMs":3,"runId":"exec_1","sessionId":"sess_1","turnId":"turn_1","type":"item.updated","item":{"id":"m1","type":"agent_message","content":"snapshot"}})" +
      "\n" +
      R"({"schemaVersion":1,"sequence":4,"timestampMs":4,"runId":"exec_1","sessionId":"sess_1","turnId":"turn_1","type":"item.started","item":{"id":"m2","type":"agent_message","contentDelta":"ha"}})" +
      "\n" +
      R"({"schemaVersion":1,"sequence":5,"timestampMs":5,"runId":"exec_1","sessionId":"sess_1","turnId":"turn_1","type":"item.updated","item":{"id":"m2","type":"agent_message","contentDelta":"ha"}})" +
      "\n" +
      R"({"schemaVersion":1,"sequence":6,"timestampMs":6,"runId":"exec_1","sessionId":"sess_1","turnId":"turn_1","type":"item.started","item":{"id":"future","type":"future_item","content":"ignored"}})" +
      "\n" +
      R"({"schemaVersion":1,"sequence":7,"timestampMs":7,"runId":"exec_1","sessionId":"sess_1","turnId":"turn_1","type":"item.completed","item":{"id":"m1","type":"agent_message","content":"snapshot"}})" +
      "\n" +
      R"({"schemaVersion":1,"sequence":8,"timestampMs":8,"runId":"exec_1","sessionId":"sess_1","turnId":"turn_1","type":"exec.completed","result":{"schemaVersion":1,"type":"exec.result","runId":"exec_1","sessionId":"sess_1","turnId":"turn_1","status":"succeeded","durationMs":12,"output":"hello"}})" +
      "\n";
  const std::string stub = WriteStub("items.sh", Emit(item_events) + "exit 0");
  ClientOptions client;
  client.bin = stub;
  MCode sdk(client);

  std::vector<int> sequences;
  const Turn turn = sdk.NewThread(ThreadOptions{}).Run(
      "hi", {}, [&](const nlohmann::json& event) {
        sequences.push_back(event.value("sequence", 0));
      });

  EXPECT_EQ(sequences, (std::vector<int>{1, 2, 4, 5, 6, 7, 8}));
  ASSERT_EQ(turn.items.size(), 2u);
  EXPECT_EQ(turn.items[0].id, "m1");
  EXPECT_EQ(turn.items[0].text, "snapshot");
  EXPECT_EQ(turn.items[1].id, "m2");
  EXPECT_EQ(turn.items[1].text, "haha");
}

TEST_F(CodeSdkTest, ThreadRunsAreExclusiveAndBusyClearsAfterSuccess) {
  const fs::path ready = root_ / "busy.ready";
  const fs::path gate = root_ / "busy.gate";
  ClientOptions client;
  client.bin = WriteStub("busy.sh", "cat > /dev/null\n: > \"" + ready.string() + "\"\n"
                                           "while [ ! -f \"" + gate.string() + "\" ]; do sleep 0.01; done\n" +
                                           SuccessStdout() + "exit 0");
  MCode sdk(client);
  Thread thread = sdk.ResumeThread("sess_1", ThreadOptions{});
  std::atomic<bool> first_succeeded{false};
  std::atomic<bool> competitor_finished_before_release{false};
  std::atomic<bool> competitor_was_busy{false};
  std::thread first([&]() {
    try {
      first_succeeded.store(thread.Run("first").status == "succeeded");
    } catch (...) {
    }
  });
  WaitForFile(ready);

  std::thread competitor([&]() {
    try {
      thread.Run("second");
    } catch (const Error& error) {
      competitor_was_busy.store(error.kind() == ErrorKind::kInvocation &&
                                std::string(error.what()).find("already has a Turn") !=
                                    std::string::npos);
    } catch (...) {
    }
    competitor_finished_before_release.store(true);
  });
  const Clock::time_point deadline = Clock::now() + std::chrono::seconds(2);
  while (!competitor_finished_before_release.load() && Clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const bool rejected_while_busy = competitor_finished_before_release.load();
  WriteText(gate, "go");
  first.join();
  competitor.join();

  EXPECT_TRUE(rejected_while_busy);
  EXPECT_TRUE(competitor_was_busy.load());
  EXPECT_TRUE(first_succeeded.load());
  EXPECT_EQ(thread.Run("after success").status, "succeeded");
}

TEST_F(CodeSdkTest, RunFailureReleasesThreadForTheNextRun) {
  const fs::path count_file = root_ / "run-count.txt";
  const std::string failed_result =
      R"({"schemaVersion":1,"type":"exec.result","runId":"exec_1","sessionId":"sess_1","turnId":"turn_1","status":"failed","durationMs":1,"error":{"category":"runtime","code":"FAILED","message":"failed"}})";
  const std::string script =
      "cat > /dev/null\ncount=0\nif [ -f \"" + count_file.string() + "\" ]; then count=$(cat \"" +
      count_file.string() + "\"); fi\ncount=$((count + 1))\nprintf '%s\\n' \"$count\" > \"" +
      count_file.string() + "\"\nif [ \"$count\" -eq 1 ]; then\n" +
      Emit(std::string(kStartedLine) + "\n" + CompletedLine(failed_result) + "\n") +
      "exit 4\nfi\n" + SuccessStdout() + "exit 0";
  ClientOptions client;
  client.bin = WriteStub("failure-then-success.sh", script);
  MCode sdk(client);
  Thread thread = sdk.NewThread(ThreadOptions{});

  try {
    thread.Run("fail first");
    FAIL() << "expected the first Run to fail";
  } catch (const Error& error) {
    EXPECT_EQ(error.kind(), ErrorKind::kRun);
  }
  EXPECT_EQ(thread.Run("retry").status, "succeeded");
}

TEST_F(CodeSdkTest, TurnFieldsComeOnlyFromTheExecResult) {
  // turn.completed carries a duration and usage, but the Turn reports what exec.completed says,
  // as packages/code-sdk/src/thread.ts does.
  const std::string stub = WriteStub(
      "fields.sh",
      Emit(std::string(kStartedLine) + "\n" +
           R"({"schemaVersion":1,"sequence":2,"timestampMs":2,"runId":"exec_1","sessionId":"sess_1",)"
           R"("turnId":"turn_1","type":"item.completed","item":{"id":"m1","type":"agent_message",)"
           R"("content":"partial"}})" +
           "\n" +
           R"({"schemaVersion":1,"sequence":3,"timestampMs":3,"runId":"exec_1","sessionId":"sess_1",)"
           R"("turnId":"turn_1","type":"turn.completed","durationMs":12,"usage":{"inputTokens":3,)"
           R"("outputTokens":2,"totalTokens":5}})" +
           "\n" +
           CompletedLine(
               R"({"schemaVersion":1,"type":"exec.result","runId":"exec_1","sessionId":"sess_1",)"
               R"("turnId":"turn_1","status":"succeeded","durationMs":99,"output":"final answer",)"
               R"("usageSource":"completed_responses","usageIncomplete":true,)"
               R"("requestedModel":{"providerId":"minimax","modelId":"MiniMax-M3"},)"
               R"("model":{"providerId":"minimax","modelId":"MiniMax-M3-Flash"}})") +
           "\n") +
          "exit 0");
  ClientOptions client;
  client.bin = stub;
  MCode sdk(client);
  const Turn turn = sdk.NewThread(ThreadOptions{}).Run("hi");

  EXPECT_EQ(turn.duration_ms, 99);
  EXPECT_FALSE(turn.usage.has_value());
  ASSERT_TRUE(turn.model.has_value());
  EXPECT_EQ(turn.model->model_id, "MiniMax-M3-Flash");
  // The final response is the Run's output, not the last agent message item.
  EXPECT_EQ(turn.final_response, "final answer");
  ASSERT_EQ(turn.items.size(), 1u);
  EXPECT_EQ(turn.items[0].text, "partial");

  ASSERT_TRUE(turn.result.usage_source.has_value());
  EXPECT_EQ(*turn.result.usage_source, "completed_responses");
  ASSERT_TRUE(turn.result.usage_incomplete.has_value());
  EXPECT_TRUE(*turn.result.usage_incomplete);
  ASSERT_TRUE(turn.result.requested_model.has_value());
  EXPECT_EQ(turn.result.requested_model->provider_id, "minimax");
  EXPECT_EQ(turn.result.requested_model->model_id, "MiniMax-M3");
}

TEST_F(CodeSdkTest, StructuredOutputBecomesTheFinalResponseText) {
  const std::string stub = WriteStub(
      "structured.sh",
      Emit(std::string(kStartedLine) + "\n" +
           CompletedLine(R"({"schemaVersion":1,"type":"exec.result","runId":"exec_1",)"
                         R"("sessionId":"sess_1","turnId":"turn_1","status":"succeeded",)"
                         R"("durationMs":1,"output":{"answer":1}})") +
           "\n") +
          "exit 0");
  ClientOptions client;
  client.bin = stub;
  MCode sdk(client);
  const Turn turn = sdk.NewThread(ThreadOptions{}).Run("hi");
  EXPECT_EQ(turn.final_response, R"({"answer":1})");
}

TEST_F(CodeSdkTest, RunFailuresSurfaceTheResult) {
  const std::string stub = WriteStub(
      "fail.sh",
      "cat > /dev/null\n"
      "cat <<'EOF'\n"
      "{\"schemaVersion\":1,\"sequence\":1,\"timestampMs\":1,\"runId\":\"exec_2\","
      "\"sessionId\":\"sess_2\",\"turnId\":\"turn_2\",\"type\":\"turn.failed\","
      "\"status\":\"failed\",\"durationMs\":3,\"error\":{\"category\":\"runtime\","
      "\"code\":\"NO_API_KEY\",\"message\":\"no API key\"}}\n"
      "{\"schemaVersion\":1,\"sequence\":2,\"timestampMs\":2,\"runId\":\"exec_2\","
      "\"sessionId\":\"sess_2\",\"turnId\":\"turn_2\",\"type\":\"exec.completed\","
      "\"result\":{\"schemaVersion\":1,\"type\":\"exec.result\",\"runId\":\"exec_2\","
      "\"sessionId\":\"sess_2\",\"turnId\":\"turn_2\",\"status\":\"failed\","
      "\"durationMs\":3,\"error\":{\"category\":\"config\",\"code\":\"NO_API_KEY\","
      "\"message\":\"no API key\"}}}\n"
      "EOF\n"
      "exit 3\n");
  ClientOptions client;
  client.bin = stub;
  MCode sdk(client);
  Thread thread = sdk.NewThread(ThreadOptions{});
  try {
    thread.Run("hi");
    FAIL() << "expected a run error";
  } catch (const Error& error) {
    EXPECT_EQ(error.kind(), ErrorKind::kRun);
    EXPECT_EQ(error.status(), "failed");
    EXPECT_EQ(error.session_id(), "sess_2");
    ASSERT_TRUE(error.result().has_value());
    EXPECT_EQ(error.result()->error_code, "NO_API_KEY");
    EXPECT_EQ(error.exit_code(), 3);
  }
}

TEST_F(CodeSdkTest, CliTimeoutIsAnExecResultWithStatusTimeout) {
  // The CLI enforces --timeout itself and reports it through exec.completed; the SDK must not
  // kill it at timeoutMs (the stub runs past that) and must not turn the result into a generic
  // failure.
  const std::string stub = WriteStub(
      "timeout.sh",
      "cat > /dev/null\n"
      "printf '%s\\n' \"$@\" > \"" + (root_ / "timeout_args.txt").string() + "\"\n"
      "sleep 0.5\n" +
          Emit(std::string(kStartedLine) + "\n" +
               CompletedLine(R"({"schemaVersion":1,"type":"exec.result","runId":"exec_1",)"
                             R"("sessionId":"sess_1","turnId":"turn_1","status":"timeout",)"
                             R"("durationMs":200})") +
               "\n") +
          "exit 6");
  ClientOptions client;
  client.bin = stub;
  MCode sdk(client);
  Thread thread = sdk.NewThread(ThreadOptions{});
  RunOptions run;
  run.timeout_ms = 200;
  const Clock::time_point started = Clock::now();
  try {
    thread.Run("slow", run);
    FAIL() << "expected a run error";
  } catch (const Error& error) {
    EXPECT_EQ(error.kind(), ErrorKind::kRun);
    EXPECT_EQ(error.status(), "timeout");
    EXPECT_EQ(error.exit_code(), 6);
    EXPECT_EQ(error.session_id(), "sess_1");
    ASSERT_TRUE(error.result().has_value());
    EXPECT_EQ(error.result()->status, "timeout");
    EXPECT_EQ(error.result()->duration_ms, 200);
    EXPECT_EQ(std::string(error.what()), "The MCode run ended with timeout: status timeout");
  }
  EXPECT_GE(SecondsSince(started), 0.4);
  EXPECT_LT(SecondsSince(started), 10.0);
  EXPECT_NE(ReadFile(root_ / "timeout_args.txt").find("--timeout=200ms"), std::string::npos);
}

TEST_F(CodeSdkTest, SdkBackstopForceStopsACliThatOutlivesItsTimeout) {
  ScopedTimings timings;
  process_timings.backstop_extra_ms = 200;
  ClientOptions client;
  client.bin = WriteStub("hang.sh", "exec sleep 30");
  MCode sdk(client);
  Thread thread = sdk.NewThread(ThreadOptions{});
  RunOptions run;
  run.timeout_ms = 100;
  const Clock::time_point started = Clock::now();
  try {
    thread.Run("hang", run);
    FAIL() << "expected a timeout";
  } catch (const Error& error) {
    EXPECT_EQ(error.kind(), ErrorKind::kRun);
    EXPECT_EQ(error.status(), "timeout");
    EXPECT_FALSE(error.result().has_value());
    EXPECT_NE(std::string(error.what()).find("force-stopped"), std::string::npos);
  }
  EXPECT_LT(SecondsSince(started), 10.0);
}

TEST_F(CodeSdkTest, BackstopDoesNotApplyWithoutATimeout) {
  ScopedTimings timings;
  process_timings.backstop_extra_ms = 50;
  // Without timeoutMs there is no backstop: a slow CLI that finishes is not killed.
  ClientOptions client;
  client.bin = WriteStub("slow.sh", "sleep 0.4\n" + SuccessStdout() + "exit 0");
  MCode sdk(client);
  const Turn turn = sdk.NewThread(ThreadOptions{}).Run("slow");
  EXPECT_EQ(turn.status, "succeeded");
}

TEST_F(CodeSdkTest, CancelSendsSigtermAndKeepsTheCancelledResult) {
  // The CLI treats SIGTERM as a graceful cancel and reports status cancelled before exiting.
  WriteText(root_ / "cancelled.jsonl", CompletedLine(R"({"schemaVersion":1,"type":"exec.result",)"
                                                    R"("runId":"exec_1","sessionId":"sess_1",)"
                                                    R"("turnId":"turn_1","status":"cancelled",)"
                                                    R"("durationMs":5})") +
                                           "\n");
  const fs::path ready = root_ / "cancel.ready";
  ClientOptions client;
  client.bin = WriteStub("cancel.sh",
                         "cat > /dev/null\n" + Emit(std::string(kStartedLine)) +
                             "trap 'cat \"" + (root_ / "cancelled.jsonl").string() +
                             "\"; exit 130' TERM\n"
                             ": > \"" + ready.string() + "\"\n"
                             "while :; do sleep 0.05; done");
  MCode sdk(client);
  Thread thread = sdk.NewThread(ThreadOptions{});
  std::atomic<bool> abort{false};
  std::thread canceller([&]() {
    WaitForFile(ready);  // SIGTERM must arrive after the CLI installed its handler
    abort.store(true);
  });
  std::optional<Error> failure;
  try {
    thread.RunWithAbort("cancel me", {}, nullptr, &abort);
  } catch (const Error& error) {
    failure = error;
  }
  canceller.join();
  ASSERT_TRUE(failure.has_value()) << "expected a cancellation";
  EXPECT_EQ(failure->kind(), ErrorKind::kAbort);
  ASSERT_TRUE(failure->result().has_value());
  EXPECT_EQ(failure->result()->status, "cancelled");
  EXPECT_EQ(failure->session_id(), "sess_1");

  try {
    thread.RunWithAbort("already cancelled", {}, nullptr, &abort);
    FAIL() << "expected the pre-start cancellation to be reported";
  } catch (const Error& error) {
    EXPECT_EQ(error.kind(), ErrorKind::kAbort);
  }
}

TEST_F(CodeSdkTest, CancelEscalatesToSigkillWhenTheCliIgnoresSigterm) {
  ScopedTimings timings;
  process_timings.cancel_grace_ms = 200;
  const fs::path ready = root_ / "stubborn.ready";
  ClientOptions client;
  client.bin = WriteStub("stubborn.sh",
                         "trap '' TERM\n" + Emit(std::string(kStartedLine)) +
                             ": > \"" + ready.string() + "\"\n"
                             "while :; do sleep 0.05; done");
  MCode sdk(client);
  Thread thread = sdk.NewThread(ThreadOptions{});
  std::atomic<bool> abort{false};
  std::thread canceller([&]() {
    WaitForFile(ready);
    abort.store(true);
  });
  const Clock::time_point started = Clock::now();
  std::optional<Error> failure;
  try {
    thread.RunWithAbort("cancel me", {}, nullptr, &abort);
  } catch (const Error& error) {
    failure = error;
  }
  canceller.join();
  ASSERT_TRUE(failure.has_value()) << "expected a cancellation";
  EXPECT_EQ(failure->kind(), ErrorKind::kAbort);
  EXPECT_FALSE(failure->result().has_value());
  EXPECT_LT(SecondsSince(started), 10.0);
}

TEST_F(CodeSdkTest, CancelledBeforeStartSpawnsNothing) {
  ClientOptions client;
  client.bin = RecordingStub();
  MCode sdk(client);
  Thread thread = sdk.NewThread(ThreadOptions{});
  std::atomic<bool> abort{true};
  EXPECT_THROW(thread.RunWithAbort("hi", {}, nullptr, &abort), Error);
  EXPECT_FALSE(fs::exists(root_ / "args.txt"));

  abort.store(false);
  EXPECT_EQ(thread.RunWithAbort("retry", {}, nullptr, &abort).status, "succeeded");
  EXPECT_TRUE(fs::exists(root_ / "args.txt"));
}

TEST_F(CodeSdkTest, LingeringCliAfterExecCompletedIsKilled) {
  ScopedTimings timings;
  process_timings.terminate_grace_ms = 100;
  ClientOptions client;
  client.bin = WriteStub("linger.sh", SuccessStdout() + "exec sleep 30");
  MCode sdk(client);
  const Clock::time_point started = Clock::now();
  const Turn turn = sdk.NewThread(ThreadOptions{}).Run("hi");
  EXPECT_EQ(turn.status, "succeeded");
  EXPECT_EQ(turn.final_response, "hello");
  EXPECT_LT(SecondsSince(started), 10.0);
}

TEST_F(CodeSdkTest, ExitDoesNotWaitForAGrandchildHoldingThePipes) {
  ScopedTimings timings;
  process_timings.exit_drain_ms = 200;
  const fs::path pid_file = root_ / "grandchild.pid";
  ClientOptions client;
  client.bin = WriteStub("grandchild.sh",
                         SuccessStdout() + "sleep 30 &\necho $! > \"" + pid_file.string() +
                             "\"\nexit 0");
  MCode sdk(client);
  const Clock::time_point started = Clock::now();
  const Turn turn = sdk.NewThread(ThreadOptions{}).Run("hi");
  EXPECT_EQ(turn.status, "succeeded");
  EXPECT_LT(SecondsSince(started), 10.0);
  if (fs::exists(pid_file)) {
    const pid_t grandchild = static_cast<pid_t>(std::stol(ReadFile(pid_file)));
    kill(grandchild, SIGKILL);
  }
}

TEST_F(CodeSdkTest, MalformedStdoutStopsTheCliAndReportsTheLine) {
  ClientOptions client;
  client.bin = WriteStub("garbage.sh", "echo 'not json'\nexec sleep 30");
  MCode sdk(client);
  Thread thread = sdk.NewThread(ThreadOptions{});
  const Clock::time_point started = Clock::now();
  try {
    thread.Run("hi");
    FAIL() << "expected a protocol error";
  } catch (const Error& error) {
    EXPECT_EQ(error.kind(), ErrorKind::kProtocol);
    EXPECT_NE(std::string(error.what()).find("(stdout line 1)"), std::string::npos);
  }
  EXPECT_LT(SecondsSince(started), 10.0);
}

TEST_F(CodeSdkTest, ExitCodesWithoutAResultMapToTheReferenceErrors) {
  struct Case {
    int exit_code;
    ErrorKind kind;
    std::string status;  // empty when the kind carries no status
  };
  const std::vector<Case> cases = {
      {2, ErrorKind::kInvocation, ""},
      {3, ErrorKind::kRun, "failed"},
      {4, ErrorKind::kRun, "failed"},
      {6, ErrorKind::kRun, "timeout"},
      {7, ErrorKind::kRun, "limit_exceeded"},
      {70, ErrorKind::kRun, "failed"},
      {1, ErrorKind::kRun, "failed"},
      {130, ErrorKind::kAbort, ""},
      {141, ErrorKind::kProtocol, ""},
      {0, ErrorKind::kProtocol, ""},
  };
  for (const Case& test : cases) {
    ClientOptions client;
    client.bin = WriteStub("exit_" + std::to_string(test.exit_code) + ".sh",
                           "cat > /dev/null\necho 'mcode failure detail' >&2\nexit " +
                               std::to_string(test.exit_code));
    MCode sdk(client);
    try {
      sdk.NewThread(ThreadOptions{}).Run("hi");
      FAIL() << "exit " << test.exit_code << " should fail";
    } catch (const Error& error) {
      EXPECT_EQ(error.kind(), test.kind) << "exit " << test.exit_code;
      EXPECT_EQ(error.exit_code(), test.exit_code);
      EXPECT_FALSE(error.result().has_value()) << "exit " << test.exit_code;
      if (!test.status.empty()) {
        EXPECT_EQ(error.status(), test.status);
      }
      EXPECT_NE(error.stderr_tail().find("mcode failure detail"), std::string::npos);
    }
  }
}

TEST_F(CodeSdkTest, InvocationAndProtocolFailuresAreDistinguished) {
  ClientOptions client;
  client.bin = WriteStub("invoke.sh", "cat > /dev/null\necho 'bad flag' >&2\nexit 2");
  MCode sdk(client);
  Thread thread = sdk.NewThread(ThreadOptions{});
  try {
    thread.Run("hi");
    FAIL() << "expected an invocation error";
  } catch (const Error& error) {
    EXPECT_EQ(error.kind(), ErrorKind::kInvocation);
    EXPECT_EQ(error.exit_code(), 2);
    EXPECT_NE(error.what(), std::string(""));
  }

  client.bin = WriteStub("silent.sh", "cat > /dev/null\nexit 0");
  MCode silent(client);
  Thread second = silent.NewThread(ThreadOptions{});
  try {
    second.Run("hi");
    FAIL() << "expected a protocol error";
  } catch (const Error& error) {
    EXPECT_EQ(error.kind(), ErrorKind::kProtocol);
    EXPECT_EQ(error.exit_code(), 0);
  }
}

TEST_F(CodeSdkTest, MissingCliIsNotFoundOnTheFirstRun) {
  // Construction does no I/O; the CLI is looked up by the first Run.
  ClientOptions client;
  client.bin = (root_ / "missing").string();
  MCode sdk(client);
  Thread thread = sdk.NewThread(ThreadOptions{});
  try {
    thread.Run("hi");
    FAIL() << "expected a not-found error";
  } catch (const Error& error) {
    EXPECT_EQ(error.kind(), ErrorKind::kNotFound);
  }
}

TEST_F(CodeSdkTest, OldCliIsRejectedByTheVersionCheckOnFirstRun) {
  ClientOptions client;
  client.bin = (root_ / "old.sh").string();
  WriteScript(root_ / "old.sh", "#!/bin/sh\necho 'mcode 0.5.0'");
  MCode sdk(client);  // no version check yet
  Thread thread = sdk.NewThread(ThreadOptions{});
  try {
    thread.Run("hi");
    FAIL() << "expected the version check to reject 0.5.0";
  } catch (const Error& error) {
    EXPECT_EQ(error.kind(), ErrorKind::kVersion);
  }
}

TEST_F(CodeSdkTest, VersionCheckFailureIsNotCachedAndSucceedsAfterUpgrade) {
  ClientOptions client;
  client.bin = WriteScript(root_ / "upgrade.sh", "#!/bin/sh\necho 'mcode 0.5.0'");
  MCode sdk(client);
  Thread thread = sdk.NewThread(ThreadOptions{});
  EXPECT_THROW(thread.Run("first"), Error);

  // The user upgrades the CLI in place; the next Run checks again and succeeds.
  WriteStub("upgrade.sh", SuccessStdout() + "exit 0");
  const Turn turn = thread.Run("second");
  EXPECT_EQ(turn.status, "succeeded");
}

TEST_F(CodeSdkTest, SuccessfulVersionCheckRunsOnceForTheClient) {
  const fs::path probes = root_ / "probes.txt";
  ClientOptions client;
  client.bin = WriteScript(
      root_ / "counted.sh",
      "#!/bin/sh\nif [ \"$1\" = \"--version\" ]; then echo x >> \"" + probes.string() +
          "\"; echo 'mcode 0.6.3'; exit 0; fi\n" + SuccessStdout() + "exit 0");
  MCode sdk(client);
  Thread first = sdk.NewThread(ThreadOptions{});
  Thread second = sdk.NewThread(ThreadOptions{});
  first.Run("a");
  first.Run("b");
  second.Run("c");
  const std::string recorded = ReadFile(probes);
  EXPECT_EQ(std::count(recorded.begin(), recorded.end(), 'x'), 1);
}

TEST_F(CodeSdkTest, CliResolutionFollowsBinThenMcodeBinThenPath) {
  const std::string good = WriteStub("good.sh", SuccessStdout() + "exit 0");
  // An explicit bin wins over MCODE_BIN, which wins over PATH.
  ClientOptions explicit_bin;
  explicit_bin.bin = good;
  explicit_bin.env = EnvironmentMap{{"MCODE_BIN", (root_ / "missing").string()}};
  EXPECT_EQ(MCode(explicit_bin).NewThread(ThreadOptions{}).Run("hi").status, "succeeded");

  // PATH is searched in the child's environment; the stub itself needs /usr/bin for `cat`.
  const std::string empty_path = (root_ / "empty").string() + ":/usr/bin:/bin";
  ClientOptions from_env;
  from_env.env = EnvironmentMap{{"MCODE_BIN", good}, {"PATH", empty_path}};
  EXPECT_EQ(MCode(from_env).NewThread(ThreadOptions{}).Run("hi").status, "succeeded");

  WriteStub("bin/mcode", SuccessStdout() + "exit 0");
  ClientOptions from_path;
  from_path.env = EnvironmentMap{{"PATH", (root_ / "bin").string() + ":/usr/bin:/bin"}};
  EXPECT_EQ(MCode(from_path).NewThread(ThreadOptions{}).Run("hi").status, "succeeded");

  // A bad MCODE_BIN is an error, not a fallthrough to PATH.
  ClientOptions bad_env;
  bad_env.env = EnvironmentMap{
      {"MCODE_BIN", (root_ / "missing").string()},
      {"PATH", (root_ / "bin").string() + ":/usr/bin:/bin"}};
  try {
    MCode(bad_env).NewThread(ThreadOptions{}).Run("hi");
    FAIL() << "expected MCODE_BIN to be rejected";
  } catch (const Error& error) {
    EXPECT_EQ(error.kind(), ErrorKind::kNotFound);
  }
}

TEST_F(CodeSdkTest, ProjectBinIsSearchedOnlyWhenResolveFromCwdIsSet) {
  const fs::path project = root_ / "project";
  fs::create_directories(project / "sub" / "deeper");
  WriteStub("project/node_modules/.bin/mcode", SuccessStdout() + "exit 0");
  ScopedCwd cwd(project / "sub" / "deeper");

  ClientOptions client;
  client.env = EnvironmentMap{{"PATH", (root_ / "empty").string() + ":/usr/bin:/bin"}};
  try {
    MCode(client).NewThread(ThreadOptions{}).Run("hi");
    FAIL() << "expected the project bin to be ignored by default";
  } catch (const Error& error) {
    EXPECT_EQ(error.kind(), ErrorKind::kNotFound);
  }

  client.resolve_from_cwd = true;
  EXPECT_EQ(MCode(client).NewThread(ThreadOptions{}).Run("hi").status, "succeeded");
}

TEST_F(CodeSdkTest, EnvironmentUnsetInheritsAndProvidedMapReplacesCompletely) {
  constexpr char kParentSentinel[] = "MCODE_SDK_ENV_PARENT_SENTINEL_79";
  ScopedEnvironmentVariable sentinel(kParentSentinel, "parent-only");

  auto child_environment = [](const Environment& env) {
    std::string output;
    const ProcessResult process = ExecStream(
        "/usr/bin/env", {}, "", "", env, 5000,
        [&output](const std::string& line) {
          output += line + "\n";
          return LineAction::kContinue;
        },
        nullptr);
    EXPECT_EQ(process.exit_code, 0);
    return output;
  };

  const std::string inherited = child_environment(std::nullopt);
  EXPECT_NE(inherited.find(std::string(kParentSentinel) + "=parent-only"),
            std::string::npos);

  const Environment specified = EnvironmentMap{{"MCODE_SDK_CHILD_ONLY", "child"}};
  const std::string replaced = child_environment(specified);
  EXPECT_EQ(replaced, "MCODE_SDK_CHILD_ONLY=child\n");
  EXPECT_EQ(replaced.find(kParentSentinel), std::string::npos);
  EXPECT_EQ(replaced.find("PATH="), std::string::npos);

  const Environment empty = EnvironmentMap{};
  EXPECT_TRUE(child_environment(empty).empty());
}

TEST_F(CodeSdkTest, EnvironmentOverridesReachTheChild) {
  const std::string stub = WriteStub(
      "env.sh", "cat > /dev/null\necho \"data=$MINIMAX_DATA_DIR\" > \"" +
                    (root_ / "env.txt").string() + "\"\nexit 1");
  ClientOptions client;
  client.bin = stub;
  client.data_dir = (root_ / "data").string();
  MCode sdk(client);
  Thread thread = sdk.NewThread(ThreadOptions{});
  EXPECT_THROW(thread.Run("hi"), Error);
  EXPECT_EQ(ReadFile(root_ / "env.txt"), "data=" + (root_ / "data").string() + "\n");
}

}  // namespace
}  // namespace mcode::sdk
