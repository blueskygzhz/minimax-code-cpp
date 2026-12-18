#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <fstream>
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

#include "acp/server.h"
#include "agent-modules/bunny/assignment_store.h"
#include "config/config.h"
#include "config/data_dir.h"
#include "local-runtime-v2/session_store.h"
#include "protocol/local.h"
#include "shared/uuid.h"

// A task whose Turn waits for the user's approval gives up its slot: it reads waiting_approval, the
// next queued task starts, and the approval moves the task back to running. The Turn asks for
// approval by reading a file outside its workspace, which the smart policy asks about. Every wait
// is a poll with a ten second limit, and the provider keys on the goal, so the tasks do not depend
// on the order in which they reach the model.

namespace mcode::acp {
namespace fs = std::filesystem;
namespace {

using agent_runtime::AssistantMessage;
using agent_runtime::StopReason;
using agent_runtime::TextBlock;
using agent_runtime::ToolResultMessage;
using agent_runtime::UserMessage;
using agent_modules::bunny::AssignmentEvent;
using agent_modules::bunny::AssignmentState;
using agent_modules::bunny::AssignmentStateName;
using agent_modules::bunny::AssignmentStore;

// A goal that starts with this reads the files it lists after it, separated by '|', one read tool
// call each. Any other goal is answered at once.
constexpr const char* kReadPrefix = "[read] ";
// A goal that starts with this holds its first model call until the test releases it (or ten
// seconds pass), so the test can dispatch a task behind it while it still holds its slot.
constexpr const char* kHoldPrefix = "[hold] ";

AssistantMessage Reply(const std::string& text) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  message.stop_reason = StopReason::kStop;
  return message;
}

std::vector<std::string> Split(const std::string& text, char separator) {
  std::vector<std::string> parts;
  std::size_t start = 0;
  while (true) {
    const std::size_t at = text.find(separator, start);
    parts.push_back(text.substr(start, at == std::string::npos ? std::string::npos : at - start));
    if (at == std::string::npos) return parts;
    start = at + 1;
  }
}

// Calls `read` for each path of the goal, one after another, and then answers with how many reads
// it saw and what the last one returned. The reads are the only tool calls, so the Turn ends when
// the last read has been answered. The context also carries runtime notes as user messages, so the
// goal is the user message that starts with a marker, not the first user message.
class ReadingProvider : public agent_runtime::Provider {
 public:
  explicit ReadingProvider(std::shared_ptr<std::atomic<bool>> hold) : hold_(std::move(hold)) {}

  AssistantMessage Stream(const agent_runtime::ModelConfig&, const agent_runtime::Context& context,
                          const agent_runtime::StreamCallbacks&) override {
    std::string goal;
    std::size_t reads = 0;
    std::string last_result;
    for (const agent_runtime::Message& message : context.messages) {
      if (const auto* user = std::get_if<UserMessage>(&message)) {
        if (user->text.rfind(kReadPrefix, 0) == 0 || user->text.rfind(kHoldPrefix, 0) == 0) {
          goal = user->text;
        }
      }
      if (const auto* result = std::get_if<ToolResultMessage>(&message)) {
        ++reads;
        last_result = result->text;
      }
    }
    if (goal.empty()) return Reply("done");

    if (goal.rfind(kHoldPrefix, 0) == 0 && reads == 0) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      while (!hold_->load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    const std::size_t at = goal.find(kReadPrefix);
    if (at == std::string::npos) return Reply("done");
    const std::vector<std::string> paths =
        Split(goal.substr(at + std::string(kReadPrefix).size()), '|');
    if (reads < paths.size()) {
      AssistantMessage call;
      call.content.push_back(agent_runtime::ToolCallBlock{
          "call-" + std::to_string(reads), "read", nlohmann::json{{"path", paths[reads]}}});
      call.stop_reason = StopReason::kToolUse;
      return call;
    }
    return Reply("read " + std::to_string(reads) + " files; last: " + last_result);
  }

 private:
  std::shared_ptr<std::atomic<bool>> hold_;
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

  // The requests the server has sent to the client for `method`, in the order it sent them.
  std::vector<nlohmann::json> RequestsSent(const std::string& method) const {
    std::vector<nlohmann::json> requests;
    std::istringstream lines(output_.Text());
    std::string line;
    while (std::getline(lines, line)) {
      if (line.empty()) continue;
      const nlohmann::json value = nlohmann::json::parse(line, nullptr, false);
      if (!value.is_discarded() && value.contains("id") && value.contains("method") &&
          value["method"] == method) {
        requests.push_back(value);
      }
    }
    return requests;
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

// The ledger step of one event: "queued" for the dispatch, "from>to" for a transition.
std::string Step(const AssignmentEvent& event) {
  if (!event.from_state) return AssignmentStateName(event.to_state);
  return std::string(AssignmentStateName(*event.from_state)) + ">" +
         AssignmentStateName(event.to_state);
}

class AssignmentWaitTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-assignment-wait-" + std::to_string(getpid()) + "-" + shared::NewUuid());
    fs::create_directories(tmp_ / "workspace");
    fs::create_directories(tmp_ / "outside");
    config_ = config::DefaultConfig();
    // The provider is scripted, so the key only has to be present; it is never sent anywhere.
    config_.providers["minimax"].api_key = "test-key";
    config_.providers["minimax"].api_key_env = "MCODE_ASSIGNMENT_WAIT_MISSING_KEY";
    store_ = std::make_unique<app::SessionStore>(config::ResolveRuntimePaths(tmp_ / "data"));
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(tmp_, ec);
  }

  // A file outside the workspace: reading it asks for approval under the default (smart) policy.
  std::string OutsideFile(const std::string& name) {
    const fs::path file = tmp_ / "outside" / name;
    std::ofstream(file) << "outside text " << name << "\n";
    return file.string();
  }

  ServerOptions Options() const {
    ServerOptions options;
    auto hold = hold_;
    options.provider_factory = [hold](agent_runtime::Api) {
      return std::unique_ptr<agent_runtime::Provider>(new ReadingProvider(hold));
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

  nlohmann::json Dispatch(LiveServer& live, const std::string& parent, const std::string& goal) {
    const int id = next_id_++;
    live.Send(Request(id, "mcode/assignment/dispatch", {{"sessionId", parent}, {"goal", goal}}));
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

  // The permission requests the server has sent for `session_id`, in order.
  std::vector<nlohmann::json> PermissionsFor(LiveServer& live, const std::string& session_id) {
    std::vector<nlohmann::json> for_session;
    for (const nlohmann::json& request : live.RequestsSent("session/request_permission")) {
      if (request["params"]["sessionId"] == session_id) for_session.push_back(request);
    }
    return for_session;
  }

  // Answers the server's permission request `request` (allow once, or deny).
  void Answer(LiveServer& live, const nlohmann::json& request, bool allow) {
    nlohmann::json outcome = allow ? nlohmann::json{{"outcome", "selected"},
                                                    {"optionId", "allow-once"}}
                                   : nlohmann::json{{"outcome", "cancelled"}};
    live.Send(nlohmann::json{{"jsonrpc", "2.0"},
                             {"id", request["id"]},
                             {"result", nlohmann::json{{"outcome", outcome}}}}
                  .dump());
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

  // The ledger steps of an assignment, read from disk with a fresh store.
  std::vector<std::string> StepsOf(const std::string& assignment_id) {
    AssignmentStore disk(tmp_ / "data" / "bunny" / "assignments");
    std::vector<AssignmentEvent> events;
    shared::Error error;
    EXPECT_TRUE(disk.Events(assignment_id, events, error)) << error.message;
    std::vector<std::string> steps;
    for (const AssignmentEvent& event : events) steps.push_back(Step(event));
    return steps;
  }

  fs::path tmp_;
  config::Config config_;
  std::unique_ptr<app::SessionStore> store_;
  // Released by the test to let a "[hold] " goal make its first model call.
  std::shared_ptr<std::atomic<bool>> hold_ = std::make_shared<std::atomic<bool>>(false);
  int next_id_ = 1000;
};

// A. A task whose Turn asks for approval reads waiting_approval and frees its slot: with one slot,
// the task dispatched behind it runs at once.
TEST_F(AssignmentWaitTest, SuspendedTaskReadsWaitingApprovalAndFreesItsSlot) {
  config_.assignment_concurrency = 1;
  const std::string outside = OutsideFile("note.txt");
  const std::string parent = CreateParentSession();
  {
    LiveServer live(config_, *store_, Options());
    const nlohmann::json a = Dispatch(live, parent, std::string(kReadPrefix) + outside);
    ASSERT_TRUE(a.contains("result")) << a.dump();
    EXPECT_EQ(a["result"]["state"], "running") << a.dump();
    const std::string a_id = a["result"]["assignmentId"];
    const std::string a_session = a["result"]["sessionId"];

    ASSERT_TRUE(WaitUntil([&] { return !PermissionsFor(live, a_session).empty(); }))
        << "the Turn never asked for approval";
    EXPECT_EQ(StateOf(live, parent, a_id), "waiting_approval");

    const nlohmann::json b = Dispatch(live, parent, "write the second report");
    ASSERT_TRUE(b.contains("result")) << b.dump();
    EXPECT_EQ(b["result"]["state"], "running") << "the slot A gave up should start B: " << b.dump();
    EXPECT_FALSE(b["result"].contains("queuePosition")) << b.dump();
    const std::string b_id = b["result"]["assignmentId"];
    EXPECT_EQ(StateOf(live, parent, b_id), "running");
    EXPECT_EQ(StateOf(live, parent, a_id), "waiting_approval");

    // Clean up: answer, and let both finish.
    Answer(live, PermissionsFor(live, a_session).front(), true);
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, a_id) == "completed"; }));
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, b_id) == "completed"; }));
  }
}

// A2. The suspension itself starts the task queued behind it: the move to waiting_approval frees
// the slot and the queue starts the next task inside that move. A holds its first model call until
// B is queued, so B is behind A for certain; then both finish.
TEST_F(AssignmentWaitTest, SuspensionStartsTheTaskQueuedBehindIt) {
  config_.assignment_concurrency = 1;
  const std::string outside = OutsideFile("note.txt");
  const std::string parent = CreateParentSession();
  std::string a_id;
  std::string a_session;
  std::string b_id;
  {
    hold_->store(false);
    LiveServer live(config_, *store_, Options());
    const nlohmann::json a =
        Dispatch(live, parent, std::string(kHoldPrefix) + kReadPrefix + outside);
    ASSERT_TRUE(a.contains("result")) << a.dump();
    a_id = a["result"]["assignmentId"];
    a_session = a["result"]["sessionId"];

    const nlohmann::json b = Dispatch(live, parent, "write the second report");
    ASSERT_TRUE(b.contains("result")) << b.dump();
    EXPECT_EQ(b["result"]["state"], "queued") << b.dump();
    EXPECT_EQ(b["result"]["queuePosition"], 1) << b.dump();
    b_id = b["result"]["assignmentId"];
    hold_->store(true);

    ASSERT_TRUE(WaitUntil([&] { return !PermissionsFor(live, a_session).empty(); }));
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, a_id) == "waiting_approval"; }));
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, b_id) == "completed"; }))
        << "the task queued behind the suspended one never ran";

    Answer(live, PermissionsFor(live, a_session).front(), true);
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, a_id) == "completed"; }));
  }
  EXPECT_EQ(StepsOf(a_id),
            (std::vector<std::string>{"queued", "queued>running", "running>waiting_approval",
                                      "waiting_approval>running", "running>completed"}));
  EXPECT_EQ(StepsOf(b_id),
            (std::vector<std::string>{"queued", "queued>running", "running>completed"}));
}

// B. Approval moves the task back to running, not through admission, and both tasks complete with
// the right ledgers.
TEST_F(AssignmentWaitTest, ApprovalResumesTheTaskAndBothTasksComplete) {
  config_.assignment_concurrency = 1;
  const std::string outside = OutsideFile("note.txt");
  const std::string parent = CreateParentSession();
  std::string a_id;
  std::string a_session;
  std::string b_id;
  std::string b_session;
  {
    LiveServer live(config_, *store_, Options());
    const nlohmann::json a = Dispatch(live, parent, std::string(kReadPrefix) + outside);
    ASSERT_TRUE(a.contains("result")) << a.dump();
    a_id = a["result"]["assignmentId"];
    a_session = a["result"]["sessionId"];
    ASSERT_TRUE(WaitUntil([&] { return !PermissionsFor(live, a_session).empty(); }));
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, a_id) == "waiting_approval"; }));

    const nlohmann::json b = Dispatch(live, parent, "write the second report");
    ASSERT_TRUE(b.contains("result")) << b.dump();
    EXPECT_EQ(b["result"]["state"], "running") << b.dump();
    b_id = b["result"]["assignmentId"];
    b_session = b["result"]["sessionId"];

    Answer(live, PermissionsFor(live, a_session).front(), true);
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, a_id) == "completed"; }))
        << "the approved assignment never completed";
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, b_id) == "completed"; }))
        << "the second assignment never completed";
    EXPECT_EQ(PermissionsFor(live, a_session).size(), 1u);
  }

  // A's Turn read the file once the approval came, and its answer carries what it read.
  const std::vector<std::string> a_ledger = Ledger(a_session);
  ASSERT_FALSE(a_ledger.empty());
  EXPECT_NE(a_ledger.back().find("read 1 files; last: "), std::string::npos) << a_ledger.back();
  EXPECT_NE(a_ledger.back().find("outside text note.txt"), std::string::npos) << a_ledger.back();

  EXPECT_EQ(StepsOf(a_id),
            (std::vector<std::string>{"queued", "queued>running", "running>waiting_approval",
                                      "waiting_approval>running", "running>completed"}));
  EXPECT_EQ(StepsOf(b_id),
            (std::vector<std::string>{"queued", "queued>running", "running>completed"}));
}

// C. A refused approval leaves the Turn running: the refusal is its tool result, the Turn answers
// with it and completes. The slot is released at the end, so the next task starts at once.
TEST_F(AssignmentWaitTest, DeniedApprovalContinuesTheTurnAndReleasesTheSlot) {
  config_.assignment_concurrency = 1;
  const std::string outside = OutsideFile("note.txt");
  const std::string parent = CreateParentSession();
  std::string a_id;
  std::string a_session;
  {
    LiveServer live(config_, *store_, Options());
    const nlohmann::json a = Dispatch(live, parent, std::string(kReadPrefix) + outside);
    ASSERT_TRUE(a.contains("result")) << a.dump();
    a_id = a["result"]["assignmentId"];
    a_session = a["result"]["sessionId"];
    ASSERT_TRUE(WaitUntil([&] { return !PermissionsFor(live, a_session).empty(); }));
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, a_id) == "waiting_approval"; }));

    Answer(live, PermissionsFor(live, a_session).front(), false);
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, a_id) == "completed"; }))
        << "the refused assignment never completed";

    // Nothing is left holding the slot: the next task starts at once.
    const nlohmann::json c = Dispatch(live, parent, "write the third report");
    ASSERT_TRUE(c.contains("result")) << c.dump();
    EXPECT_EQ(c["result"]["state"], "running") << c.dump();
    EXPECT_FALSE(c["result"].contains("queuePosition")) << c.dump();
    const std::string c_id = c["result"]["assignmentId"];
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, c_id) == "completed"; }));
    EXPECT_EQ(PermissionsFor(live, a_session).size(), 1u);
  }

  const std::vector<std::string> a_ledger = Ledger(a_session);
  ASSERT_FALSE(a_ledger.empty());
  EXPECT_NE(a_ledger.back().find("Permission denied"), std::string::npos) << a_ledger.back();
  EXPECT_EQ(a_ledger.back().find("outside text"), std::string::npos) << a_ledger.back();
  EXPECT_EQ(StepsOf(a_id),
            (std::vector<std::string>{"queued", "queued>running", "running>waiting_approval",
                                      "waiting_approval>running", "running>completed"}));
}

// D. Repeated reads during one suspension add no row to the ledger, and each suspension adds
// exactly one waiting row and one resume row. Two reads that each need approval give two
// suspensions in turn; the second cannot start before the first is answered, because the Turn asks
// one thing at a time.
TEST_F(AssignmentWaitTest, RepeatedReadsDuringASuspensionWriteOneRowPerSuspension) {
  const std::string first = OutsideFile("first.txt");
  const std::string second = OutsideFile("second.txt");
  const std::string parent = CreateParentSession();
  std::string a_id;
  std::string a_session;
  {
    LiveServer live(config_, *store_, Options());
    const nlohmann::json a =
        Dispatch(live, parent, std::string(kReadPrefix) + first + "|" + second);
    ASSERT_TRUE(a.contains("result")) << a.dump();
    a_id = a["result"]["assignmentId"];
    a_session = a["result"]["sessionId"];

    ASSERT_TRUE(WaitUntil([&] { return PermissionsFor(live, a_session).size() == 1u; }));
    for (int poll = 0; poll < 5; ++poll) {
      EXPECT_EQ(StateOf(live, parent, a_id), "waiting_approval") << "poll " << poll;
      EXPECT_EQ(PermissionsFor(live, a_session).size(), 1u);
    }
    Answer(live, PermissionsFor(live, a_session).front(), true);

    ASSERT_TRUE(WaitUntil([&] { return PermissionsFor(live, a_session).size() == 2u; }))
        << "the second read never asked for approval";
    EXPECT_EQ(StateOf(live, parent, a_id), "waiting_approval");
    Answer(live, PermissionsFor(live, a_session).back(), true);

    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, a_id) == "completed"; }));
  }

  EXPECT_EQ(StepsOf(a_id),
            (std::vector<std::string>{"queued", "queued>running", "running>waiting_approval",
                                      "waiting_approval>running", "running>waiting_approval",
                                      "waiting_approval>running", "running>completed"}));
  const std::vector<std::string> a_ledger = Ledger(a_session);
  ASSERT_FALSE(a_ledger.empty());
  EXPECT_NE(a_ledger.back().find("read 2 files; last: "), std::string::npos) << a_ledger.back();
}

}  // namespace
}  // namespace mcode::acp
