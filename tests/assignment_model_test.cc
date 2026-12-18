// The model an assigned task's Turn runs on. A task takes the user's `subagentModel` when it is
// set, and otherwise inherits the assigner's model; the coordinator's own Turns keep the assigner's
// model. A scripted coordinator calls assignment_create twice in one Turn, and the two tasks run
// through the same driver and report path as the RPC. Every wait is a poll with a ten second limit.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <istream>
#include <map>
#include <memory>
#include <mutex>
#include <ostream>
#include <sstream>
#include <streambuf>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <unistd.h>

#include "acp/json_rpc.h"
#include "acp/server.h"
#include "config/config.h"
#include "config/data_dir.h"
#include "local-runtime-v2/session_store.h"
#include "protocol/local.h"
#include "shared/uuid.h"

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
constexpr const char* kCoordinatorPrompt = "coordinator: dispatch both";
constexpr const char* kFirstGoal = "task one: summarise the parser";
constexpr const char* kSecondGoal = "task two: summarise the lexer";
constexpr const char* kFirstAnswer = "first answer";
constexpr const char* kSecondAnswer = "second answer";
constexpr const char* kParentModel = "minimax/MiniMax-M4";
constexpr const char* kExecModel = "minimax/MiniMax-EXEC";

AssistantMessage Reply(const std::string& text) {
  AssistantMessage message;
  message.content.push_back(TextBlock{text});
  message.stop_reason = StopReason::kStop;
  return message;
}

// The coordinator's call to assignment_create with `goal`.
AssistantMessage DispatchCall(const std::string& call_id, const std::string& goal) {
  AssistantMessage call;
  call.content.push_back(
      ToolCallBlock{call_id, "assignment_create", nlohmann::json{{"goal", goal}}});
  call.stop_reason = StopReason::kToolUse;
  return call;
}

// One model call the scripted provider served: the Turn's latest user text, the model it was
// called with ("provider/id"), and whether the Turn was the coordinator's.
struct ModelCall {
  std::string prompt;
  std::string model;
  bool coordinator = false;
};

// What the scripted models did, shared by every Turn of one test.
struct ProbeState {
  std::mutex mutex;
  std::vector<ModelCall> calls;
  // While hold_first is set, the model call of the first task blocks until release is set (ten
  // seconds at most), so the test can read the task's Session while its Turn is running.
  std::atomic<bool> hold_first{false};
  std::atomic<bool> entered{false};
  std::atomic<bool> release{false};
};

// The coordinator calls assignment_create for the first goal, then for the second, then answers.
// Each task answers with its own text.
class ModelProbeProvider : public agent_runtime::Provider {
 public:
  explicit ModelProbeProvider(std::shared_ptr<ProbeState> state) : state_(std::move(state)) {}

  AssistantMessage Stream(const agent_runtime::ModelConfig& model,
                          const agent_runtime::Context& context,
                          const agent_runtime::StreamCallbacks&) override {
    bool coordinator = false;
    std::string last_user;
    int results = 0;
    for (const agent_runtime::Message& message : context.messages) {
      if (const auto* user = std::get_if<UserMessage>(&message)) {
        last_user = user->text;
        if (user->text.rfind(kCoordinatorPrefix, 0) == 0) coordinator = true;
      } else if (std::holds_alternative<ToolResultMessage>(message)) {
        ++results;
      }
    }
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->calls.push_back(
          ModelCall{last_user, model.provider_id + "/" + model.id, coordinator});
    }

    if (coordinator) {
      if (results == 0) return DispatchCall("call-1", kFirstGoal);
      if (results == 1) return DispatchCall("call-2", kSecondGoal);
      return Reply("coordinator done");
    }
    if (state_->hold_first.load() && last_user.rfind("task one", 0) == 0) {
      state_->entered = true;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      while (!state_->release.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    if (last_user == kFirstGoal) return Reply(kFirstAnswer);
    if (last_user == kSecondGoal) return Reply(kSecondAnswer);
    return Reply("unexpected prompt");
  }

 private:
  std::shared_ptr<ProbeState> state_;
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

// A Server driven over a live channel. Destroying it closes the input and lets Serve return, which
// joins the runs in flight.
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

class AssignmentModelTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-assignment-model-" + std::to_string(getpid()) + "-" + shared::NewUuid());
    fs::create_directories(tmp_ / "workspace");
    config_ = config::DefaultConfig();
    config_.model = kParentModel;
    // The models are scripted and nothing is sent: the literal key only lets a Turn pass the
    // missing-key check, and the variable it names is one that is not set.
    config_.providers["minimax"].api_key = "test-key";
    config_.providers["minimax"].api_key_env = "MCODE_ASSIGNMENT_MODEL_MISSING_KEY";
    store_ = std::make_unique<app::SessionStore>(config::ResolveRuntimePaths(tmp_ / "data"));
    state_ = std::make_shared<ProbeState>();
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(tmp_, ec);
  }

  ServerOptions Options() const {
    ServerOptions options;
    auto state = state_;
    options.provider_factory = [state](agent_runtime::Api) {
      return std::unique_ptr<agent_runtime::Provider>(new ModelProbeProvider(state));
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

  void Prompt(LiveServer& live, int id, const std::string& session, const std::string& text) {
    nlohmann::json prompt = nlohmann::json::array();
    prompt.push_back(nlohmann::json{{"type", "text"}, {"text", text}});
    live.Send(Request(id, "session/prompt", {{"sessionId", session}, {"prompt", prompt}}));
  }

  // The assigner's assignments by goal, as mcode/assignment/list reports them.
  std::map<std::string, nlohmann::json> ListedByGoal(LiveServer& live,
                                                     const std::string& assigner) {
    const int id = next_id_++;
    live.Send(Request(id, "mcode/assignment/list", {{"sessionId", assigner}}));
    // Kept in a local: a range over a member of a temporary response would dangle.
    const nlohmann::json response = live.WaitForResponse(id);
    std::map<std::string, nlohmann::json> by_goal;
    for (const nlohmann::json& item : response["result"]["assignments"]) {
      by_goal[item["goal"].get<std::string>()] = item;
    }
    return by_goal;
  }

  // Both tasks are listed as completed.
  bool BothCompleted(LiveServer& live, const std::string& parent) {
    const std::map<std::string, nlohmann::json> listed = ListedByGoal(live, parent);
    for (const std::string goal : {kFirstGoal, kSecondGoal}) {
      const auto it = listed.find(goal);
      if (it == listed.end() || it->second["state"] != "completed") return false;
    }
    return true;
  }

  // The user messages of a Session's ledger that carry a <task-report> block.
  std::vector<std::string> Reports(const std::string& session_id) {
    protocol::SessionMetadata metadata;
    std::string error;
    EXPECT_TRUE(store_->Load(session_id, metadata, error)) << error;
    std::vector<std::string> reports;
    for (const agent_runtime::Message& message : store_->LoadLedger(metadata, error)) {
      if (const auto* user = std::get_if<UserMessage>(&message)) {
        if (user->text.rfind("<task-report>", 0) == 0) reports.push_back(user->text);
      }
    }
    return reports;
  }

  // The model each Turn whose latest user text starts with `prefix` was served with, in call order.
  std::vector<std::string> ModelsFor(const std::string& prefix, bool coordinator) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    std::vector<std::string> models;
    for (const ModelCall& call : state_->calls) {
      if (call.coordinator == coordinator && call.prompt.rfind(prefix, 0) == 0) {
        models.push_back(call.model);
      }
    }
    return models;
  }

  protocol::SessionMetadata Stored(const std::string& session_id) {
    protocol::SessionMetadata metadata;
    std::string error;
    EXPECT_TRUE(store_->Load(session_id, metadata, error)) << error;
    return metadata;
  }

  fs::path tmp_;
  config::Config config_;
  std::unique_ptr<app::SessionStore> store_;
  std::shared_ptr<ProbeState> state_;
  int next_id_ = 1000;
};

TEST_F(AssignmentModelTest, SubagentModelRunsEachDispatchedTaskWhileTheCoordinatorKeepsItsModel) {
  config_.subagent_model = kExecModel;
  const std::string parent = CreateParentSession();
  ASSERT_FALSE(parent.empty());
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ASSERT_TRUE(WaitUntil([&] { return BothCompleted(live, parent); }))
        << "both tasks never reached completed";
  }

  // Each task's Turn was served with the subagentModel, once for its goal.
  EXPECT_EQ(ModelsFor(kFirstGoal, false), std::vector<std::string>{kExecModel});
  EXPECT_EQ(ModelsFor(kSecondGoal, false), std::vector<std::string>{kExecModel});
  // The coordinator's Turn kept the parent's model on every call: two dispatches and the answer.
  const std::vector<std::string> coordinator = ModelsFor(kCoordinatorPrefix, true);
  EXPECT_GE(coordinator.size(), 3u);
  for (const std::string& model : coordinator) EXPECT_EQ(model, kParentModel);
}

TEST_F(AssignmentModelTest, WithoutASubagentModelEachTaskInheritsTheParentModel) {
  ASSERT_TRUE(config_.subagent_model.empty());
  const std::string parent = CreateParentSession();
  ASSERT_FALSE(parent.empty());
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ASSERT_TRUE(WaitUntil([&] { return BothCompleted(live, parent); }))
        << "both tasks never reached completed";
  }
  EXPECT_EQ(ModelsFor(kFirstGoal, false), std::vector<std::string>{kParentModel});
  EXPECT_EQ(ModelsFor(kSecondGoal, false), std::vector<std::string>{kParentModel});
}

TEST_F(AssignmentModelTest, BothDispatchedTasksCompleteAndReportTheirAssignmentIds) {
  config_.subagent_model = kExecModel;
  const std::string parent = CreateParentSession();
  ASSERT_FALSE(parent.empty());
  std::map<std::string, nlohmann::json> listed;
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ASSERT_TRUE(WaitUntil([&] { return BothCompleted(live, parent); }))
        << "both tasks never reached completed";
    // The coordinator's Turn answers, and each report is held until then.
    const nlohmann::json response = live.WaitForResponse(2);
    EXPECT_TRUE(response.contains("result")) << response.dump();
    listed = ListedByGoal(live, parent);
  }

  const std::string first_id = listed[kFirstGoal]["assignmentId"].get<std::string>();
  const std::string second_id = listed[kSecondGoal]["assignmentId"].get<std::string>();
  ASSERT_TRUE(WaitUntil([&] { return Reports(parent).size() == 2; }))
      << "the coordinator did not receive both reports";
  const std::vector<std::string> reports = Reports(parent);
  bool first_reported = false;
  bool second_reported = false;
  for (const std::string& report : reports) {
    if (report.find("assignment_id: " + first_id) != std::string::npos) {
      first_reported = true;
      EXPECT_NE(report.find("state: completed"), std::string::npos) << report;
      EXPECT_NE(report.find(kFirstAnswer), std::string::npos) << report;
    }
    if (report.find("assignment_id: " + second_id) != std::string::npos) {
      second_reported = true;
      EXPECT_NE(report.find("state: completed"), std::string::npos) << report;
      EXPECT_NE(report.find(kSecondAnswer), std::string::npos) << report;
    }
  }
  EXPECT_TRUE(first_reported) << "no report names " << first_id;
  EXPECT_TRUE(second_reported) << "no report names " << second_id;
}

TEST_F(AssignmentModelTest, ChildSessionRecordsTheModelAndItsSourceBeforeItsTurnStarts) {
  config_.subagent_model = kExecModel;
  state_->hold_first = true;
  const std::string parent = CreateParentSession();
  ASSERT_FALSE(parent.empty());
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ASSERT_TRUE(WaitUntil([&] { return state_->entered.load(); }))
        << "the first task's Turn never reached the model";

    // The first task's Turn is in its model call, so the record it runs on is already on disk.
    std::string session_id;
    ASSERT_TRUE(WaitUntil([&] {
      const auto listed = ListedByGoal(live, parent);
      const auto it = listed.find(kFirstGoal);
      if (it == listed.end()) return false;
      session_id = it->second["sessionId"].get<std::string>();
      return true;
    })) << "the first task is not listed";
    const protocol::SessionMetadata running = Stored(session_id);
    EXPECT_EQ(running.model.provider_id, "minimax");
    EXPECT_EQ(running.model.model_id, "MiniMax-EXEC");
    EXPECT_EQ(running.model_source, "subagentModel");
    EXPECT_EQ(running.subagent_role, "worker");

    state_->release = true;
    ASSERT_TRUE(WaitUntil([&] { return BothCompleted(live, parent); }))
        << "both tasks never reached completed";
  }
}

TEST_F(AssignmentModelTest, InheritedTaskSessionRecordsTheParentModelAsItsSource) {
  const std::string parent = CreateParentSession();
  ASSERT_FALSE(parent.empty());
  std::string first_session;
  {
    LiveServer live(config_, *store_, Options());
    Prompt(live, 2, parent, kCoordinatorPrompt);
    ASSERT_TRUE(WaitUntil([&] { return BothCompleted(live, parent); }))
        << "both tasks never reached completed";
    first_session = ListedByGoal(live, parent)[kFirstGoal]["sessionId"].get<std::string>();
  }
  const protocol::SessionMetadata metadata = Stored(first_session);
  EXPECT_EQ(metadata.model.provider_id, "minimax");
  EXPECT_EQ(metadata.model.model_id, "MiniMax-M4");
  EXPECT_EQ(metadata.model_source, "parent");
}

}  // namespace
}  // namespace mcode::acp
