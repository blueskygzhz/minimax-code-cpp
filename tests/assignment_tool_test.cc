#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <istream>
#include <memory>
#include <mutex>
#include <ostream>
#include <regex>
#include <set>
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
#include "agent-tools/ptc_tool.h"
#include "config/config.h"
#include "config/data_dir.h"
#include "local-runtime-v2/session_store.h"
#include "local-runtime-v2/turn_service.h"
#include "protocol/local.h"
#include "shared/uuid.h"

// The assignment_create tool, offered to a coordinator Turn. A scripted model calls it, and the
// dispatch goes through the same queue, driver and report path as mcode/assignment/dispatch. The
// model of a Turn is told apart by its prompt: a coordinator prompt starts with kCoordinatorPrefix,
// and every other Turn is a task (its prompt is the task's goal). Every wait is a poll with a ten
// second limit.

namespace mcode::acp {
namespace fs = std::filesystem;
namespace {

using agent_runtime::AssistantMessage;
using agent_runtime::StopReason;
using agent_runtime::TextBlock;
using agent_runtime::ToolCallBlock;
using agent_runtime::ToolResultMessage;
using agent_runtime::UserMessage;

constexpr const char* kCoordinatorPrefix = "coordinator: ";
constexpr const char* kCoordinatorPrompt = "coordinator: dispatch it";

AssistantMessage Reply(const std::string& text) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  message.stop_reason = StopReason::kStop;
  return message;
}

// What the scripted models did and saw, shared by every Turn of one test.
struct ProviderState {
  std::mutex mutex;
  // The coordinator's call: the tool it names and the arguments it passes.
  std::string tool_name = "assignment_create";
  nlohmann::json tool_arguments = nlohmann::json::object();
  // The final answer of the task's Turn.
  std::string task_answer = "child answer";
  // The tools the coordinator's first model call was offered.
  std::vector<agent_runtime::ToolSpec> coordinator_tools;
  // The tool results the coordinator's latest model call was given.
  std::vector<ToolResultMessage> results;
  // The tools and the prompt of the first task model call.
  bool task_seen = false;
  std::vector<std::string> task_tool_names;
  std::string task_prompt;
  // While hold_tasks is set, a task's model call blocks until release is set (ten seconds at most).
  std::atomic<bool> hold_tasks{false};
  std::atomic<bool> task_entered{false};
  std::atomic<bool> release{false};
};

class AssignmentToolProvider : public agent_runtime::Provider {
 public:
  explicit AssignmentToolProvider(std::shared_ptr<ProviderState> state)
      : state_(std::move(state)) {}

  AssistantMessage Stream(const agent_runtime::ModelConfig&,
                          const agent_runtime::Context& context,
                          const agent_runtime::StreamCallbacks&) override {
    bool coordinator = false;
    std::string last_user;
    std::vector<ToolResultMessage> results;
    for (const agent_runtime::Message& message : context.messages) {
      if (const auto* user = std::get_if<UserMessage>(&message)) {
        last_user = user->text;
        if (user->text.rfind(kCoordinatorPrefix, 0) == 0) coordinator = true;
      } else if (const auto* result = std::get_if<ToolResultMessage>(&message)) {
        results.push_back(*result);
      }
    }

    if (!coordinator) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (!state_->task_seen) {
          state_->task_seen = true;
          state_->task_prompt = last_user;
          for (const agent_runtime::ToolSpec& spec : context.tools) {
            state_->task_tool_names.push_back(spec.name);
          }
        }
      }
      if (state_->hold_tasks.load()) {
        state_->task_entered = true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!state_->release.load() && std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
      }
      return Reply(state_->task_answer);
    }

    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      if (state_->coordinator_tools.empty()) state_->coordinator_tools = context.tools;
      state_->results = results;
    }
    // The first call names the tool; once its result is in the context, the Turn ends.
    if (!results.empty()) return Reply("coordinator done");
    std::string tool_name;
    nlohmann::json tool_arguments;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      tool_name = state_->tool_name;
      tool_arguments = state_->tool_arguments;
    }
    AssistantMessage call;
    call.content.push_back(ToolCallBlock{"call-1", tool_name, tool_arguments});
    call.stop_reason = StopReason::kToolUse;
    return call;
  }

 private:
  std::shared_ptr<ProviderState> state_;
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

// Sets an environment variable for one scope, and restores the previous value.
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
  bool had_previous_ = false;
  std::string previous_;
};

class AssignmentToolTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-assignment-tool-" + std::to_string(getpid()) + "-" + shared::NewUuid());
    fs::create_directories(tmp_ / "workspace");
    config_ = config::DefaultConfig();
    // The models are scripted and nothing is sent: the literal key only lets a Turn pass the
    // missing-key check, and the variable it names is one that is not set.
    config_.providers["minimax"].api_key = "test-key";
    config_.providers["minimax"].api_key_env = "MCODE_ASSIGNMENT_TOOL_MISSING_KEY";
    store_ = std::make_unique<app::SessionStore>(config::ResolveRuntimePaths(tmp_ / "data"));
    state_ = std::make_shared<ProviderState>();
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(tmp_, ec);
  }

  // Server options whose Turns are answered by the scripted models of state_.
  ServerOptions Options() const {
    ServerOptions options;
    auto state = state_;
    options.provider_factory = [state](agent_runtime::Api) {
      return std::unique_ptr<agent_runtime::Provider>(new AssignmentToolProvider(state));
    };
    return options;
  }

  // A conversation Session on disk, playing the coordinator that offers assignment_create.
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

  // Sends a coordinator prompt to `session` and returns the request id it was sent with.
  void Prompt(LiveServer& live, int id, const std::string& session, const std::string& text) {
    nlohmann::json prompt = nlohmann::json::array();
    prompt.push_back(nlohmann::json{{"type", "text"}, {"text", text}});
    live.Send(Request(id, "session/prompt", {{"sessionId", session}, {"prompt", prompt}}));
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

  std::vector<ToolResultMessage> ToolResults() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->results;
  }

  // The tool result the coordinator's model received, once the tool has returned.
  bool WaitForToolResult(ToolResultMessage& out) {
    if (!WaitUntil([&] { return !ToolResults().empty(); })) return false;
    out = ToolResults().front();
    return true;
  }

  std::vector<std::string> CoordinatorToolNames() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    std::vector<std::string> names;
    for (const agent_runtime::ToolSpec& spec : state_->coordinator_tools) {
      names.push_back(spec.name);
    }
    return names;
  }

  const agent_runtime::ToolSpec* CoordinatorTool(const std::string& name,
                                                 std::vector<agent_runtime::ToolSpec>& keep) {
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      keep = state_->coordinator_tools;
    }
    for (const agent_runtime::ToolSpec& spec : keep) {
      if (spec.name == name) return &spec;
    }
    return nullptr;
  }

  bool TaskSeen() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->task_seen;
  }

  // Parses "assignment <id> dispatched in session <sid>, state <state>[, queue position N]".
  static bool ParseDispatched(const std::string& text, std::string& assignment_id,
                              std::string& session_id, std::string& state) {
    static const std::regex pattern(
        R"(^assignment (\S+) dispatched in session (\S+), state (\w+)(, queue position \d+)?$)");
    std::smatch match;
    if (!std::regex_match(text, match, pattern)) return false;
    assignment_id = match[1];
    session_id = match[2];
    state = match[3];
    return true;
  }

  fs::path tmp_;
  config::Config config_;
  std::unique_ptr<app::SessionStore> store_;
  std::shared_ptr<ProviderState> state_;
  int next_id_ = 1000;
};

TEST_F(AssignmentToolTest, DispatchReturnsWhileTheTaskIsBlockedAndTheTaskCompletesAndReports) {
  state_->hold_tasks = true;
  state_->tool_arguments = nlohmann::json{{"goal", "x"}};
  const std::string parent = CreateParentSession();
  ASSERT_FALSE(parent.empty());
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);

    // The task's Turn is in its model call and holds until released.
    ASSERT_TRUE(WaitUntil([&] { return state_->task_entered.load(); }))
        << "the task Turn never reached the model";
    // The coordinator's model was given the result while the task was still in progress: the tool
    // did not wait for the task.
    ToolResultMessage result;
    ASSERT_TRUE(WaitForToolResult(result)) << "the tool result never reached the coordinator";
    EXPECT_FALSE(result.is_error) << result.text;
    std::string assignment_id;
    std::string session_id;
    std::string state;
    ASSERT_TRUE(ParseDispatched(result.text, assignment_id, session_id, state)) << result.text;
    EXPECT_NE(result.text.find("dispatched"), std::string::npos) << result.text;
    EXPECT_EQ(state, "running") << result.text;
    EXPECT_EQ(StateOf(live, parent, assignment_id), "running");

    state_->release = true;
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, assignment_id) == "completed"; }))
        << "the assignment never reached completed";
    EXPECT_EQ(Ledger(session_id),
              (std::vector<std::string>{"user: x", "assistant: child answer"}));

    // The report waits for the coordinator's Turn to end, then lands in its ledger.
    const nlohmann::json response = live.WaitForResponse(2);
    EXPECT_TRUE(response.contains("result")) << response.dump();
    ASSERT_TRUE(WaitUntil([&] { return Reports(parent).size() == 1; }))
        << "the assigner never received the report";
    const std::vector<std::string> reports = Reports(parent);
    EXPECT_NE(reports[0].find("assignment_id: " + assignment_id), std::string::npos) << reports[0];
    EXPECT_NE(reports[0].find("state: completed"), std::string::npos) << reports[0];
    EXPECT_NE(reports[0].find("child answer"), std::string::npos) << reports[0];
  }
}

TEST_F(AssignmentToolTest, OfferedWithGoalDoneWhenAndReportBackAndNoModel) {
  state_->tool_arguments = nlohmann::json{{"goal", "x"}};
  const std::string parent = CreateParentSession();
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ToolResultMessage result;
    ASSERT_TRUE(WaitForToolResult(result));
  }

  std::vector<agent_runtime::ToolSpec> offered;
  const agent_runtime::ToolSpec* spec = CoordinatorTool("assignment_create", offered);
  ASSERT_NE(spec, nullptr) << "assignment_create is not in the coordinator's tools";
  const nlohmann::json& properties = spec->parameters["properties"];
  std::set<std::string> names;
  for (const auto& item : properties.items()) names.insert(item.key());
  EXPECT_EQ(names, (std::set<std::string>{"goal", "doneWhen", "reportBack"}));
  EXPECT_EQ(names.count("model"), 0u);
  EXPECT_EQ(spec->parameters["required"], nlohmann::json::array({"goal"}));
  EXPECT_EQ(spec->parameters["additionalProperties"], false);
}

TEST_F(AssignmentToolTest, ModelParameterIsRefusedWithoutDispatching) {
  state_->tool_arguments = nlohmann::json{{"goal", "x"}, {"model", "minimax/MiniMax-M3.1-Flash"}};
  const std::string parent = CreateParentSession();
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ToolResultMessage result;
    ASSERT_TRUE(WaitForToolResult(result));
    EXPECT_TRUE(result.is_error) << result.text;
    EXPECT_EQ(result.text.rfind("INVALID_ARGUMENT", 0), 0u) << result.text;
    EXPECT_NE(result.text.find("model is not a parameter"), std::string::npos) << result.text;
    EXPECT_TRUE(Listed(live, parent).empty());
  }
  EXPECT_FALSE(TaskSeen()) << "a refused call started a task";
}

TEST_F(AssignmentToolTest, TaskSessionIsNotOfferedTheToolSoItCannotDispatch) {
  state_->tool_arguments = nlohmann::json{{"goal", "probe"}};
  const std::string parent = CreateParentSession();
  std::string session_id;
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ToolResultMessage result;
    ASSERT_TRUE(WaitForToolResult(result));
    std::string assignment_id;
    std::string state;
    ASSERT_TRUE(ParseDispatched(result.text, assignment_id, session_id, state)) << result.text;
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, assignment_id) == "completed"; }));
  }

  // The task Turn ran, and its Session is a task (kTask), the kind the tool is withheld from.
  ASSERT_TRUE(TaskSeen());
  protocol::SessionMetadata task;
  std::string error;
  ASSERT_TRUE(store_->Load(session_id, task, error)) << error;
  EXPECT_EQ(task.kind, protocol::SessionKind::kTask);
  EXPECT_EQ(task.parent_session_id, parent);
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    EXPECT_FALSE(state_->task_tool_names.empty());
    EXPECT_EQ(std::count(state_->task_tool_names.begin(), state_->task_tool_names.end(),
                         "assignment_create"),
              0);
  }
  // The coordinator, in the same process, is offered it.
  const std::vector<std::string> coordinator = CoordinatorToolNames();
  EXPECT_EQ(std::count(coordinator.begin(), coordinator.end(), "assignment_create"), 1);
}

TEST_F(AssignmentToolTest, BlankGoalIsRefusedWithoutARecord) {
  state_->tool_arguments = nlohmann::json{{"goal", "   "}};
  const std::string parent = CreateParentSession();
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ToolResultMessage result;
    ASSERT_TRUE(WaitForToolResult(result));
    EXPECT_TRUE(result.is_error) << result.text;
    EXPECT_EQ(result.text.rfind("INVALID_ARGUMENT", 0), 0u) << result.text;
    EXPECT_TRUE(Listed(live, parent).empty());
  }
  EXPECT_FALSE(TaskSeen());
}

TEST_F(AssignmentToolTest, GoalOver4096CharactersIsRefusedWithoutARecord) {
  state_->tool_arguments = nlohmann::json{{"goal", std::string(4097, 'a')}};
  const std::string parent = CreateParentSession();
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ToolResultMessage result;
    ASSERT_TRUE(WaitForToolResult(result));
    EXPECT_TRUE(result.is_error) << result.text;
    EXPECT_EQ(result.text.rfind("INVALID_ARGUMENT", 0), 0u) << result.text;
    EXPECT_TRUE(Listed(live, parent).empty());
  }
  EXPECT_FALSE(TaskSeen());
}

TEST_F(AssignmentToolTest, GoalOf4096CharactersIsAccepted) {
  // 4096 characters of two bytes each: the limit counts characters, not bytes.
  std::string goal;
  for (int i = 0; i < 4096; ++i) goal += "\xC3\xA9";
  state_->tool_arguments = nlohmann::json{{"goal", goal}};
  const std::string parent = CreateParentSession();
  std::string session_id;
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ToolResultMessage result;
    ASSERT_TRUE(WaitForToolResult(result));
    EXPECT_FALSE(result.is_error) << result.text;
    std::string assignment_id;
    std::string state;
    ASSERT_TRUE(ParseDispatched(result.text, assignment_id, session_id, state)) << result.text;
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, assignment_id) == "completed"; }));
  }
  EXPECT_EQ(Ledger(session_id), (std::vector<std::string>{"user: " + goal,
                                                           "assistant: child answer"}));
}

TEST_F(AssignmentToolTest, DoneWhenAndReportBackReachTheRecordAndNoReportIsSentWhenOff) {
  state_->tool_arguments = nlohmann::json{{"goal", "  x  "},
                                          {"doneWhen", nlohmann::json::array({" tests pass "})},
                                          {"reportBack", false}};
  const std::string parent = CreateParentSession();
  std::string session_id;
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ToolResultMessage result;
    ASSERT_TRUE(WaitForToolResult(result));
    EXPECT_FALSE(result.is_error) << result.text;
    std::string assignment_id;
    std::string state;
    ASSERT_TRUE(ParseDispatched(result.text, assignment_id, session_id, state)) << result.text;

    const nlohmann::json listed = Listed(live, parent);
    ASSERT_EQ(listed.size(), 1u);
    EXPECT_EQ(listed[0]["goal"], "x");
    EXPECT_EQ(listed[0]["doneWhen"], nlohmann::json::array({"tests pass"}));
    EXPECT_EQ(listed[0]["reportBack"], false);
    ASSERT_TRUE(WaitUntil([&] { return StateOf(live, parent, assignment_id) == "completed"; }));
    live.WaitForResponse(2);
    // A delivery would have happened by now, so a short grace period makes this check meaningful.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_TRUE(Reports(parent).empty()) << "reportBack false still reported";
  }
  EXPECT_EQ(Ledger(session_id), (std::vector<std::string>{"user: x\n\nDone when:\n- tests pass",
                                                           "assistant: child answer"}));
}

TEST_F(AssignmentToolTest, MalformedDoneWhenAndReportBackAreRefusedWithoutARecord) {
  const std::vector<nlohmann::json> bad = {
      nlohmann::json{{"goal", "x"}, {"doneWhen", "tests pass"}},
      nlohmann::json{{"goal", "x"}, {"doneWhen", nlohmann::json::array({""})}},
      nlohmann::json{{"goal", "x"}, {"reportBack", "yes"}},
  };
  // Each case is its own coordinator Session: a Session's earlier tool results would otherwise
  // end the next Turn before it calls the tool.
  std::vector<std::string> parents;
  for (std::size_t i = 0; i < bad.size(); ++i) parents.push_back(CreateParentSession());
  {
    LiveServer live(config_, *store_, Options());
    for (std::size_t i = 0; i < bad.size(); ++i) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->results.clear();
        state_->tool_arguments = bad[i];
      }
      Prompt(live, static_cast<int>(2 + i), parents[i], kCoordinatorPrompt);
      ToolResultMessage result;
      ASSERT_TRUE(WaitForToolResult(result)) << "case " << i;
      EXPECT_TRUE(result.is_error) << "case " << i << ": " << result.text;
      EXPECT_EQ(result.text.rfind("INVALID_ARGUMENT", 0), 0u) << result.text;
      live.WaitForResponse(static_cast<int>(2 + i));
      EXPECT_TRUE(Listed(live, parents[i]).empty()) << "case " << i;
    }
  }
  EXPECT_FALSE(TaskSeen());
}

TEST_F(AssignmentToolTest, PtcTurnKeepsTheToolTopLevelAndOutOfTheRunCodeCatalog) {
  config_.ptc_enabled = true;
  state_->tool_arguments = nlohmann::json{{"goal", "x"}};
  const std::string parent = CreateParentSession();
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ToolResultMessage result;
    ASSERT_TRUE(WaitForToolResult(result));
    // A direct call still dispatches under PTC.
    EXPECT_FALSE(result.is_error) << result.text;
  }

  // Direct-only: listed at the top level, not a run_code child.
  EXPECT_TRUE(agent_tools::IsPtcDirectOnlyToolName("assignment_create"));
  std::vector<agent_runtime::ToolSpec> offered;
  std::set<std::string> names;
  for (const std::string& name : CoordinatorToolNames()) names.insert(name);
  EXPECT_EQ(names.count("assignment_create"), 1u);
  EXPECT_EQ(names.count("run_code"), 1u);
  EXPECT_EQ(names.count("read"), 0u) << "PTC hides the built-in children from the top level";
  const agent_runtime::ToolSpec* run_code = CoordinatorTool("run_code", offered);
  ASSERT_NE(run_code, nullptr);
  const std::string& description = run_code->description;
  const std::size_t listed_at = description.find("Available child tools: ");
  ASSERT_NE(listed_at, std::string::npos) << description;
  EXPECT_EQ(description.find("assignment_create", listed_at), std::string::npos) << description;
}

TEST_F(AssignmentToolTest, RunCodeStubRefusesTheToolAndDispatchesNothing) {
  // The real worker runs only when MCODE_PTC_E2E_NODE names a node binary, as in the other PTC
  // end-to-end tests.
  const char* e2e_node = std::getenv("MCODE_PTC_E2E_NODE");
  if (e2e_node == nullptr || *e2e_node == '\0') {
    GTEST_SKIP() << "MCODE_PTC_E2E_NODE not set: the real worker was not run";
  }
  ScopedEnv node_env("MINIMAX_NODE");
  node_env.Set(e2e_node);

  config_.ptc_enabled = true;
  state_->tool_name = "run_code";
  state_->tool_arguments = nlohmann::json{
      {"code",
       "let message = '';"
       "try { await tools.assignment_create({ goal: 'x' }); }"
       "catch (error) { message = error.message; }"
       "return [typeof tools.assignment_create, message];"},
      {"description", "stub check"}};
  const std::string parent = CreateParentSession();
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ToolResultMessage result;
    ASSERT_TRUE(WaitForToolResult(result));
    EXPECT_FALSE(result.is_error) << result.text;
    EXPECT_NE(result.text.find("\"function\""), std::string::npos) << result.text;
    EXPECT_NE(result.text.find("assignment_create 只能直接调用"), std::string::npos) << result.text;
    EXPECT_TRUE(Listed(live, parent).empty());
  }
  EXPECT_FALSE(TaskSeen());
}

TEST_F(AssignmentToolTest, TurnWithoutAssignmentServiceIsNotOfferedTheTool) {
  // The `mcode exec` host has no assignment queue: its Turns get no assignment_create.
  app::TurnService service(config_, *store_);
  auto state = state_;
  service.SetProviderFactory([state](agent_runtime::Api) {
    return std::unique_ptr<agent_runtime::Provider>(new AssignmentToolProvider(state));
  });
  app::TurnRequest request;
  request.prompt = kCoordinatorPrompt;
  request.model = agent_runtime::ModelReference{"minimax", "MiniMax-M3.1-Flash", ""};
  request.workspace = tmp_ / "workspace";
  request.assignments = nullptr;

  const app::RunOutcome outcome = service.Run(request, agent_core::TurnEvents{}, nullptr);
  EXPECT_EQ(outcome.status, protocol::ExecStatus::kSucceeded) << outcome.error.message;
  const std::vector<std::string> coordinator = CoordinatorToolNames();
  EXPECT_FALSE(coordinator.empty());
  EXPECT_EQ(std::count(coordinator.begin(), coordinator.end(), "assignment_create"), 0);
}

}  // namespace
}  // namespace mcode::acp
