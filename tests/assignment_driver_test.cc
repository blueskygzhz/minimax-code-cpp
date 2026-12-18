#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <istream>
#include <memory>
#include <mutex>
#include <ostream>
#include <sstream>
#include <streambuf>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <unistd.h>

#include "acp/json_rpc.h"
#include "acp/server.h"
#include "agent-modules/bunny/assignment_queue.h"
#include "agent-modules/bunny/assignment_store.h"
#include "config/config.h"
#include "config/data_dir.h"
#include "local-runtime-v2/session_store.h"
#include "protocol/local.h"
#include "shared/uuid.h"

// The assignment driver: a dispatched task runs its Session's Turn on its own thread, the outcome
// is written back to the assignment, the slot is released, and the final answer is reported to the
// assigner. Every wait is a poll with a ten second limit.

namespace mcode::acp {
namespace fs = std::filesystem;
namespace {

using agent_runtime::AssistantMessage;
using agent_runtime::StopReason;
using agent_runtime::TextBlock;
using agent_runtime::UserMessage;
using agent_modules::bunny::AssignmentEvent;
using agent_modules::bunny::AssignmentEventType;
using agent_modules::bunny::AssignmentState;
using agent_modules::bunny::AssignmentStore;

AssistantMessage Reply(const std::string& text) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  message.stop_reason = StopReason::kStop;
  return message;
}

AssistantMessage FailedReply(const std::string& error) {
  AssistantMessage message;
  message.stop_reason = StopReason::kError;
  message.error_message = error;
  // A status the retry policy does not repeat, so the failure is immediate.
  message.http_status = 400;
  return message;
}

// The call for `blocked_text` takes its scripted reply and then waits in the model call until
// `release` is set, or for ten seconds, so a broken test cannot hang.
struct PromptGate {
  std::string blocked_text;
  std::atomic<bool> entered{false};
  std::atomic<bool> release{false};
};

// Replies from one shared script, in call order. Each call records the last user message it was
// given, so a test can tell the Turns apart.
class ScriptedDriverProvider : public agent_runtime::Provider {
 public:
  ScriptedDriverProvider(std::shared_ptr<std::deque<AssistantMessage>> script,
                         std::shared_ptr<std::vector<std::string>> user_texts,
                         std::shared_ptr<PromptGate> gate)
      : script_(std::move(script)), user_texts_(std::move(user_texts)), gate_(std::move(gate)) {}

  AssistantMessage Stream(const agent_runtime::ModelConfig&,
                          const agent_runtime::Context& context,
                          const agent_runtime::StreamCallbacks&) override {
    std::string last_user;
    for (const agent_runtime::Message& message : context.messages) {
      if (const auto* user = std::get_if<UserMessage>(&message)) last_user = user->text;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      user_texts_->push_back(last_user);
    }
    AssistantMessage reply;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      reply = script_->empty() ? Reply("") : script_->front();
      if (!script_->empty()) script_->pop_front();
    }
    if (gate_ && last_user == gate_->blocked_text) {
      gate_->entered = true;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      while (!gate_->release.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    return reply;
  }

 private:
  std::mutex mutex_;
  std::shared_ptr<std::deque<AssistantMessage>> script_;
  std::shared_ptr<std::vector<std::string>> user_texts_;
  std::shared_ptr<PromptGate> gate_;
};

// Request input the test feeds while Serve runs. A read blocks until a line is pushed or the input
// is closed.
class LiveRequests : public std::streambuf {
 public:
  void Push(const std::string& line) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      lines_.push_back(line + "\n");
    }
    ready_.notify_all();
  }

  void Close() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      closed_ = true;
    }
    ready_.notify_all();
  }

 protected:
  int_type underflow() override {
    std::unique_lock<std::mutex> lock(mutex_);
    ready_.wait(lock, [this] { return !lines_.empty() || closed_; });
    if (lines_.empty()) return traits_type::eof();
    current_ = std::move(lines_.front());
    lines_.pop_front();
    setg(&current_[0], &current_[0], &current_[0] + current_.size());
    return traits_type::to_int_type(*gptr());
  }

 private:
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<std::string> lines_;
  bool closed_ = false;
  std::string current_;
};

// Output the test reads while Serve is still writing to it.
class LiveOutput : public std::streambuf {
 public:
  std::string Text() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return text_;
  }

 protected:
  int_type overflow(int_type c) override {
    if (!traits_type::eq_int_type(c, traits_type::eof())) {
      std::lock_guard<std::mutex> lock(mutex_);
      text_.push_back(traits_type::to_char_type(c));
    }
    return traits_type::not_eof(c);
  }

  std::streamsize xsputn(const char* data, std::streamsize count) override {
    std::lock_guard<std::mutex> lock(mutex_);
    text_.append(data, static_cast<std::size_t>(count));
    return count;
  }

 private:
  mutable std::mutex mutex_;
  std::string text_;
};

// A Server driven over a live channel: requests are sent and responses read while Turns are in
// flight. Destroying it closes the input and lets Serve return, which joins the runs in flight.
class LiveServer {
 public:
  LiveServer(config::Config config, app::SessionStore& store, ServerOptions options)
      : server_(std::move(config), store, std::move(options)),
        serve_([this] { server_.Serve(in_, out_, nullptr); }) {}

  ~LiveServer() {
    requests_.Close();
    if (serve_.joinable()) serve_.join();
  }

  LiveServer(const LiveServer&) = delete;
  LiveServer& operator=(const LiveServer&) = delete;

  void Send(const std::string& request) { requests_.Push(request); }

  // The response to request `id`, or null JSON if none arrives within ten seconds.
  nlohmann::json WaitForResponse(int id) const {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
      std::istringstream lines(output_.Text());
      std::string line;
      while (std::getline(lines, line)) {
        if (line.empty()) continue;
        const nlohmann::json value = nlohmann::json::parse(line, nullptr, false);
        if (!value.is_discarded() && value.contains("id") && value["id"].is_number_integer() &&
            value["id"].get<int>() == id && !value.contains("method")) {
          return value;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return nlohmann::json();
  }

 private:
  Server server_;
  LiveRequests requests_;
  LiveOutput output_;
  std::istream in_{&requests_};
  std::ostream out_{&output_};
  // Declared last, so it is the first of these to be destroyed; the destructor body joins it.
  std::thread serve_;
};

std::string Request(int id, const std::string& method, const nlohmann::json& params) {
  return nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}}
      .dump();
}

// Polls `condition` every 5 ms for up to ten seconds.
bool WaitUntil(const std::function<bool()>& condition) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    if (condition()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return condition();
}

class AssignmentDriverTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-assignment-driver-" + std::to_string(getpid()) + "-" + shared::NewUuid());
    fs::create_directories(tmp_ / "workspace");
    config_ = config::DefaultConfig();
    // The providers are scripted, so the key only has to be present; it is never sent anywhere.
    config_.providers["minimax"].api_key = "test-key";
    config_.providers["minimax"].api_key_env = "MCODE_ASSIGNMENT_DRIVER_MISSING_KEY";
    store_ = std::make_unique<app::SessionStore>(config::ResolveRuntimePaths(tmp_ / "data"));
    script_ = std::make_shared<std::deque<AssistantMessage>>();
    user_texts_ = std::make_shared<std::vector<std::string>>();
    gate_ = std::make_shared<PromptGate>();
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(tmp_, ec);
  }

  // Server options whose Turns answer from script_, and block on gate_ for the text it names.
  ServerOptions Options() const {
    ServerOptions options;
    auto script = script_;
    auto texts = user_texts_;
    auto gate = gate_;
    options.provider_factory = [script, texts, gate](agent_runtime::Api) {
      return std::unique_ptr<agent_runtime::Provider>(
          new ScriptedDriverProvider(script, texts, gate));
    };
    return options;
  }

  // A conversation Session on disk, playing the coordinator that dispatches assignments.
  std::string CreateParentSession() {
    protocol::SessionMetadata metadata;
    metadata.session_id = shared::NewUuid();
    metadata.workspace_dir = (tmp_ / "workspace").string();
    metadata.kind = protocol::SessionKind::kConversation;
    metadata.status = protocol::SessionStatusView::kStarted;
    std::string error;
    EXPECT_TRUE(store_->Create(metadata, error)) << error;
    return metadata.session_id;
  }

  nlohmann::json Dispatch(LiveServer& live, int id, const std::string& parent,
                          const std::string& goal,
                          const nlohmann::json& done_when = nlohmann::json()) {
    nlohmann::json params{{"sessionId", parent}, {"goal", goal}};
    if (!done_when.is_null()) params["doneWhen"] = done_when;
    live.Send(Request(id, "mcode/assignment/dispatch", params));
    return live.WaitForResponse(id);
  }

  // The assigner's assignments as `mcode/assignment/list` reports them.
  nlohmann::json Listed(LiveServer& live, const std::string& assigner) {
    const int id = next_id_++;
    live.Send(Request(id, "mcode/assignment/list", {{"sessionId", assigner}}));
    return live.WaitForResponse(id)["result"]["assignments"];
  }

  // The listed state of one assignment, or "" when it is not listed.
  std::string StateOf(LiveServer& live, const std::string& assigner,
                      const std::string& assignment_id) {
    for (const nlohmann::json& item : Listed(live, assigner)) {
      if (item["assignmentId"] == assignment_id) return item["state"].get<std::string>();
    }
    return "";
  }

  // The user and assistant texts of a Session's ledger, in order: "user: ..." / "assistant: ...".
  std::vector<std::string> Ledger(const std::string& session_id) {
    protocol::SessionMetadata metadata;
    std::string error;
    EXPECT_TRUE(store_->Load(session_id, metadata, error)) << error;
    std::vector<std::string> lines;
    for (const agent_runtime::Message& message : store_->LoadLedger(metadata, error)) {
      if (const auto* user = std::get_if<UserMessage>(&message)) {
        lines.push_back("user: " + user->text);
      } else if (const auto* assistant = std::get_if<AssistantMessage>(&message)) {
        lines.push_back("assistant: " + agent_runtime::TextOf(*assistant));
      }
    }
    return lines;
  }

  // The user messages of a Session's ledger that carry a <task-report> block.
  std::vector<std::string> Reports(const std::string& session_id) {
    std::vector<std::string> reports;
    for (const std::string& line : Ledger(session_id)) {
      if (line.rfind("user: <task-report>", 0) == 0) reports.push_back(line);
    }
    return reports;
  }

  // The stamp of the transition of `events` into `to`, or -1 when there is none.
  static std::int64_t TransitionTo(const std::vector<AssignmentEvent>& events,
                                   AssignmentState to) {
    for (const AssignmentEvent& event : events) {
      if (event.type == AssignmentEventType::kTransition && event.to_state == to) {
        return event.at_ms;
      }
    }
    return -1;
  }

  // The events of an assignment as the store wrote them. Read with a fresh store, after the
  // Server that wrote them has gone.
  std::vector<AssignmentEvent> EventsOf(const std::string& assignment_id) {
    AssignmentStore disk(tmp_ / "data" / "bunny" / "assignments");
    std::vector<AssignmentEvent> events;
    shared::Error error;
    EXPECT_TRUE(disk.Events(assignment_id, events, error)) << error.message;
    return events;
  }

  fs::path tmp_;
  config::Config config_;
  std::unique_ptr<app::SessionStore> store_;
  std::shared_ptr<std::deque<AssistantMessage>> script_;
  std::shared_ptr<std::vector<std::string>> user_texts_;
  std::shared_ptr<PromptGate> gate_;
  int next_id_ = 1000;
};

TEST_F(AssignmentDriverTest, DispatchedTaskRunsItsTurnAndCompletes) {
  script_->push_back(Reply("done"));
  const std::string parent = CreateParentSession();
  ASSERT_FALSE(parent.empty());

  std::string assignment_id;
  std::string session_id;
  {
    LiveServer live(config_, *store_, Options());
    const nlohmann::json response =
        Dispatch(live, 2, parent, "write the parser", nlohmann::json::array({"tests pass"}));
    ASSERT_TRUE(response.contains("result")) << response.dump();
    // The RPC answers at once with the state the task had when it was dispatched.
    EXPECT_EQ(response["result"]["state"], "running") << response.dump();
    assignment_id = response["result"]["assignmentId"].get<std::string>();
    session_id = response["result"]["sessionId"].get<std::string>();

    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, assignment_id) == "completed"; }))
        << "the assignment never reached completed";
  }

  // The Turn ran on the task's own Session: the prompt is the goal and the criteria, and the
  // reply is the final answer.
  EXPECT_EQ(Ledger(session_id),
            (std::vector<std::string>{"user: write the parser\n\nDone when:\n- tests pass",
                                      "assistant: done"}));
}

TEST_F(AssignmentDriverTest, GoalWithoutCriteriaIsTheWholePrompt) {
  script_->push_back(Reply("done"));
  const std::string parent = CreateParentSession();
  std::string session_id;
  {
    LiveServer live(config_, *store_, Options());
    const nlohmann::json response = Dispatch(live, 2, parent, "write the parser");
    ASSERT_TRUE(response.contains("result")) << response.dump();
    session_id = response["result"]["sessionId"].get<std::string>();
    const std::string assignment_id = response["result"]["assignmentId"].get<std::string>();
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, assignment_id) == "completed"; }));
  }
  EXPECT_EQ(Ledger(session_id),
            (std::vector<std::string>{"user: write the parser", "assistant: done"}));
}

TEST_F(AssignmentDriverTest, FailedTurnFailsTheAssignmentAndReleasesItsSlot) {
  config_.assignment_concurrency = 1;
  script_->push_back(FailedReply("upstream refused the request"));
  // An empty reply would be retried by the runtime with back-off, so the second task gets a text.
  script_->push_back(Reply("after the failure"));
  const std::string parent = CreateParentSession();
  {
    LiveServer live(config_, *store_, Options());
    const nlohmann::json first = Dispatch(live, 2, parent, "will fail");
    ASSERT_TRUE(first.contains("result")) << first.dump();
    const std::string first_id = first["result"]["assignmentId"].get<std::string>();
    EXPECT_EQ(first["result"]["state"], "running");
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, first_id) == "failed"; }))
        << "the assignment whose Turn failed never reached failed";

    // The failed task gave up its only slot, so the next dispatch is not queued behind it.
    const nlohmann::json second = Dispatch(live, 3, parent, "after the failure");
    ASSERT_TRUE(second.contains("result")) << second.dump();
    EXPECT_EQ(second["result"]["state"], "running") << second.dump();
    EXPECT_FALSE(second["result"].contains("queuePosition")) << second.dump();

    // The failure is reported to the assigner too, with the state it ended in. The two reports may
    // arrive in either order, so the failed one is found by its assignment id.
    ASSERT_TRUE(WaitUntil([&] { return Reports(parent).size() == 2; }))
        << "the failed assignment and the second task were not both reported";
    bool reported_failure = false;
    for (const std::string& report : Reports(parent)) {
      if (report.find("assignment_id: " + first_id) == std::string::npos) continue;
      reported_failure = true;
      EXPECT_NE(report.find("state: failed"), std::string::npos) << report;
    }
    EXPECT_TRUE(reported_failure) << "no report names the failed assignment " << first_id;
  }
}

TEST_F(AssignmentDriverTest, SecondTaskQueuesBehindTheFirstAndRunsWhenItFinishes) {
  config_.assignment_concurrency = 1;
  gate_->blocked_text = "first task";
  script_->push_back(Reply("first reply"));
  script_->push_back(Reply("second reply"));
  const std::string parent = CreateParentSession();
  std::string first_id;
  std::string second_id;
  std::string second_session;
  {
    LiveServer live(config_, *store_, Options());
    const nlohmann::json first = Dispatch(live, 2, parent, "first task");
    ASSERT_TRUE(first.contains("result")) << first.dump();
    EXPECT_EQ(first["result"]["state"], "running");
    first_id = first["result"]["assignmentId"].get<std::string>();
    ASSERT_TRUE(WaitUntil([&] { return gate_->entered.load(); }))
        << "the first Turn never reached the model";

    // The first task holds the only slot while its Turn is in the model call.
    const nlohmann::json second = Dispatch(live, 3, parent, "second task");
    ASSERT_TRUE(second.contains("result")) << second.dump();
    EXPECT_EQ(second["result"]["state"], "queued") << second.dump();
    EXPECT_EQ(second["result"]["queuePosition"], 1) << second.dump();
    second_id = second["result"]["assignmentId"].get<std::string>();
    second_session = second["result"]["sessionId"].get<std::string>();

    gate_->release = true;
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, first_id) == "completed"; }));
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, second_id) == "completed"; }))
        << "the queued task never ran after the first one finished";
  }

  // The second task started only after the first one released the slot.
  const std::int64_t first_completed =
      TransitionTo(EventsOf(first_id), AssignmentState::kCompleted);
  const std::int64_t second_started = TransitionTo(EventsOf(second_id), AssignmentState::kRunning);
  ASSERT_GE(first_completed, 0);
  ASSERT_GE(second_started, 0);
  EXPECT_GT(second_started, first_completed);
  EXPECT_EQ(Ledger(second_session),
            (std::vector<std::string>{"user: second task", "assistant: second reply"}));
}

TEST_F(AssignmentDriverTest, FinishedTaskIsReportedOnceToItsAssigner) {
  script_->push_back(Reply("child answer"));
  const std::string parent = CreateParentSession();
  std::string assignment_id;
  {
    LiveServer live(config_, *store_, Options());
    const nlohmann::json response = Dispatch(live, 2, parent, "report me");
    ASSERT_TRUE(response.contains("result")) << response.dump();
    assignment_id = response["result"]["assignmentId"].get<std::string>();

    ASSERT_TRUE(WaitUntil([&] { return Reports(parent).size() == 1; }))
        << "the assigner never received the report";
    // Repeated polling does not add a second report.
    for (int i = 0; i < 5; ++i) {
      EXPECT_EQ(StateOf(live, parent, assignment_id), "completed");
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  const std::vector<std::string> reports = Reports(parent);
  ASSERT_EQ(reports.size(), 1u);
  EXPECT_NE(reports[0].find("assignment_id: " + assignment_id), std::string::npos) << reports[0];
  EXPECT_NE(reports[0].find("state: completed"), std::string::npos) << reports[0];
  EXPECT_NE(reports[0].find("child answer"), std::string::npos) << reports[0];
}

TEST_F(AssignmentDriverTest, DispatchReturnsWhileTheTaskTurnIsStillBlocked) {
  gate_->blocked_text = "blocked task";
  script_->push_back(Reply("unblocked answer"));
  const std::string parent = CreateParentSession();
  std::string assignment_id;
  {
    LiveServer live(config_, *store_, Options());
    const auto started = std::chrono::steady_clock::now();
    const nlohmann::json response = Dispatch(live, 2, parent, "blocked task");
    const auto elapsed = std::chrono::steady_clock::now() - started;
    ASSERT_TRUE(response.contains("result")) << response.dump();
    EXPECT_LT(elapsed, std::chrono::seconds(2));
    EXPECT_EQ(response["result"]["state"], "running");
    assignment_id = response["result"]["assignmentId"].get<std::string>();

    // The Turn is in the model call and the task is still running.
    ASSERT_TRUE(WaitUntil([&] { return gate_->entered.load(); }));
    EXPECT_EQ(StateOf(live, parent, assignment_id), "running");

    gate_->release = true;
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, assignment_id) == "completed"; }));
  }
}

TEST_F(AssignmentDriverTest, ReportWaitsWhileTheAssignerTurnIsRunning) {
  // The assigner's own Turn blocks in the model call. Its first reply is the coordinator's and its
  // second the child's, so the script is consumed in that order.
  gate_->blocked_text = "coordinator prompt";
  script_->push_back(Reply("coordinator reply"));
  script_->push_back(Reply("child reply"));
  const std::string parent = CreateParentSession();
  {
    LiveServer live(config_, *store_, Options());
    nlohmann::json prompt = nlohmann::json::array();
    prompt.push_back(nlohmann::json{{"type", "text"}, {"text", "coordinator prompt"}});
    live.Send(Request(2, "session/prompt", {{"sessionId", parent}, {"prompt", prompt}}));
    ASSERT_TRUE(WaitUntil([&] { return gate_->entered.load(); }))
        << "the coordinator Turn never reached the model";

    const nlohmann::json response = Dispatch(live, 3, parent, "child task");
    ASSERT_TRUE(response.contains("result")) << response.dump();
    const std::string assignment_id = response["result"]["assignmentId"].get<std::string>();
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, assignment_id) == "completed"; }));
    // The report is held while the coordinator's Turn runs. A delivery would have happened by now,
    // so a short grace period makes this check meaningful.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_TRUE(Reports(parent).empty()) << "the report was delivered during the coordinator Turn";

    gate_->release = true;
    const nlohmann::json prompt_response = live.WaitForResponse(2);
    EXPECT_TRUE(prompt_response.contains("result")) << prompt_response.dump();
    ASSERT_TRUE(WaitUntil([&] { return Reports(parent).size() == 1; }))
        << "the report was not delivered when the coordinator Turn ended";
  }
}

// D (Server layer): a restart that finds a task still running reports it, as failed, to its
// assigner, and a later restart over the same directory does not report it again. The leftover is
// made by a store that moves the task to running and is then dropped, so no run of this process
// holds it; no process is killed here (assignment_crash_test.cc does that at the queue layer).
TEST_F(AssignmentDriverTest, RestartReportsALeftoverAsFailedToItsAssignerOnce) {
  const std::string parent = CreateParentSession();
  std::string leftover;
  {
    AssignmentStore before_stop(tmp_ / "data" / "bunny" / "assignments");
    agent_modules::bunny::AssignmentRecord record;
    shared::Error error;
    ASSERT_TRUE(before_stop.Dispatch(parent, "stopped while running", {}, "", record, error))
        << error.message;
    leftover = record.assignment_id;
    agent_modules::bunny::AssignmentRecord running;
    ASSERT_TRUE(before_stop.Transition(leftover, AssignmentState::kRunning, running, error))
        << error.message;
  }

  // The first restart: the assigner is idle, so the report is delivered while the Server starts.
  { Server restarted(config_, *store_, Options()); }
  const std::vector<std::string> reports = Reports(parent);
  ASSERT_EQ(reports.size(), 1u);
  EXPECT_NE(reports[0].find("assignment_id: " + leftover), std::string::npos) << reports[0];
  EXPECT_NE(reports[0].find("state: failed"), std::string::npos) << reports[0];
  EXPECT_NE(reports[0].find("interrupted by restart: the task did not finish before the process "
                            "stopped."),
            std::string::npos)
      << reports[0];

  const std::vector<AssignmentEvent> events = EventsOf(leftover);
  ASSERT_FALSE(events.empty());
  EXPECT_EQ(events.back().to_state, AssignmentState::kFailed);
  EXPECT_EQ(events.back().state_reason, agent_modules::bunny::kInterruptedByRestart);

  // The second restart: nothing is interrupted and nothing is reported again.
  { Server again(config_, *store_, Options()); }
  EXPECT_EQ(Reports(parent).size(), 1u);
}

}  // namespace
}  // namespace mcode::acp
