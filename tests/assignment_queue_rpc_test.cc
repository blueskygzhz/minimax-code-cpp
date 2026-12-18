#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <istream>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <sstream>
#include <streambuf>
#include <string>
#include <thread>
#include <utility>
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

std::string Request(int id, const std::string& method, const nlohmann::json& params) {
  return nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}}
      .dump();
}

// The Turns of the dispatched tasks wait in their model call until `open` is set. A wait gives up
// after ten seconds, so a broken test cannot hang. While the gate is closed a task keeps its slot.
struct TurnGate {
  std::atomic<bool> open{false};
};

class GatedProvider : public agent_runtime::Provider {
 public:
  explicit GatedProvider(std::shared_ptr<TurnGate> gate) : gate_(std::move(gate)) {}

  agent_runtime::AssistantMessage Stream(const agent_runtime::ModelConfig&,
                                         const agent_runtime::Context&,
                                         const agent_runtime::StreamCallbacks&) override {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!gate_->open.load() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    agent_runtime::AssistantMessage reply;
    reply.content.push_back(agent_runtime::TextBlock{"done"});
    reply.stop_reason = agent_runtime::StopReason::kStop;
    return reply;
  }

 private:
  std::shared_ptr<TurnGate> gate_;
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

// A Server whose Turns wait at a gate, driven over a live channel: requests are sent and responses
// read while the Turns are in flight. Destroying it opens the gate, closes the input and lets Serve
// return, which joins the runs still in flight.
class GatedServer {
 public:
  GatedServer(config::Config config, app::SessionStore& store)
      : gate_(std::make_shared<TurnGate>()), server_(WithKey(std::move(config)), store, Options(gate_)) {}

  ~GatedServer() {
    gate_->open = true;
    requests_.Close();
    if (serve_.joinable()) serve_.join();
  }

  GatedServer(const GatedServer&) = delete;
  GatedServer& operator=(const GatedServer&) = delete;

  void Send(const std::string& request) { requests_.Push(request); }

  // The response to request `id`, or null JSON if none arrives within ten seconds.
  nlohmann::json WaitForResponse(int id) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
      std::istringstream lines(output_.Text());
      std::string line;
      while (std::getline(lines, line)) {
        if (line.empty()) continue;
        nlohmann::json value = nlohmann::json::parse(line, nullptr, false);
        if (!value.is_discarded() && value.contains("id") &&
            value["id"].is_number_integer() && value["id"].get<int>() == id &&
            !value.contains("method")) {
          return value;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return nlohmann::json();
  }

 private:
  // The Turn service only calls the provider factory with a key configured.
  static config::Config WithKey(config::Config config) {
    config.providers["minimax"].api_key = "test-key";
    return config;
  }

  static ServerOptions Options(const std::shared_ptr<TurnGate>& gate) {
    ServerOptions options;
    options.provider_factory = [gate](agent_runtime::Api) {
      return std::unique_ptr<agent_runtime::Provider>(new GatedProvider(gate));
    };
    return options;
  }

  std::shared_ptr<TurnGate> gate_;
  Server server_;
  LiveRequests requests_;
  LiveOutput output_;
  std::istream in_{&requests_};
  std::ostream out_{&output_};
  // Declared last, so it is the first of these to be destroyed; the destructor body joins it.
  std::thread serve_{[this] { server_.Serve(in_, out_, nullptr); }};
};

// mcode/assignment/dispatch over the ACP wire, with the slot queue (`assignmentConcurrency`) in
// effect. The config is read from <dataDir>/config.yaml by config::LoadConfig, as acp_command does,
// and each Serve call builds a new Server over the same data directory.
class AssignmentQueueRpcTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-assignment-queue-rpc-" + std::to_string(getpid()) + "-" + shared::NewUuid());
    fs::create_directories(tmp_ / "workspace");
    fs::create_directories(data_dir());
    config_ = config::DefaultConfig();
    store_ = std::make_unique<app::SessionStore>(config::ResolveRuntimePaths(data_dir()));
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(tmp_, ec);
  }

  fs::path data_dir() const { return tmp_ / "data"; }

  // Writes <dataDir>/config.yaml with `yaml` and loads it. Returns the LoadConfig result.
  bool WriteAndLoadConfig(const std::string& yaml, std::string& error) {
    {
      std::ofstream out(data_dir() / "config.yaml", std::ios::binary);
      out << yaml;
      // The dispatched tasks run their Turns now. Point the key at a variable that is never set, so
      // no Turn can reach a provider with a key from the environment.
      out << "providers:\n  minimax:\n    apiKeyEnv: MCODE_ASSIGNMENT_QUEUE_MISSING_KEY\n";
    }
    config_ = config::DefaultConfig();
    return config::LoadConfig(data_dir(), std::nullopt, config_, error);
  }

  std::vector<nlohmann::json> Serve(const std::vector<std::string>& requests) {
    std::stringstream input;
    for (const std::string& request : requests) input << request << "\n";
    std::stringstream output;
    ServerOptions options;
    Server server(config_, *store_, options);
    server.Serve(input, output, nullptr);

    std::vector<nlohmann::json> messages;
    std::string line;
    while (std::getline(output, line)) {
      if (line.empty()) continue;
      nlohmann::json value = nlohmann::json::parse(line, nullptr, false);
      if (!value.is_discarded()) messages.push_back(std::move(value));
    }
    return messages;
  }

  static nlohmann::json Response(const std::vector<nlohmann::json>& messages, int id) {
    for (const nlohmann::json& message : messages) {
      if (message.contains("id") && message["id"].is_number_integer() &&
          message["id"].get<int>() == id) {
        return message;
      }
    }
    return nlohmann::json();
  }

  // A conversation Session created over session/new, playing the coordinator.
  std::string NewSession() {
    const std::vector<nlohmann::json> messages =
        Serve({Request(1, "session/new", {{"cwd", (tmp_ / "workspace").string()}})});
    const nlohmann::json response = Response(messages, 1);
    if (!response.contains("result")) return "";
    return response["result"].value("sessionId", std::string());
  }

  // Dispatches `count` tasks from `parent` in one Server, with request ids first_id, first_id+1, ...
  std::vector<nlohmann::json> DispatchMany(const std::string& parent, int count, int first_id) {
    std::vector<std::string> requests;
    for (int i = 0; i < count; ++i) {
      requests.push_back(Request(first_id + i, "mcode/assignment/dispatch",
                                 {{"sessionId", parent}, {"goal", "task " + std::to_string(i)}}));
    }
    return Serve(requests);
  }

  fs::path tmp_;
  config::Config config_;
  std::unique_ptr<app::SessionStore> store_;
};

TEST_F(AssignmentQueueRpcTest, ConcurrencyTwoRunsTwoAndQueuesTheThirdAtPlaceOne) {
  std::string error;
  ASSERT_TRUE(WriteAndLoadConfig("assignmentConcurrency: 2\n", error)) << error;
  ASSERT_EQ(config_.assignment_concurrency, 2);
  const std::string parent = NewSession();
  ASSERT_FALSE(parent.empty());

  // The first two Turns wait at the gate, so their slots are still taken when the third arrives.
  GatedServer gated(config_, *store_);
  for (int i = 0; i < 3; ++i) {
    gated.Send(Request(2 + i, "mcode/assignment/dispatch",
                       {{"sessionId", parent}, {"goal", "task " + std::to_string(i)}}));
  }
  std::vector<nlohmann::json> messages;
  for (int id : {2, 3, 4}) {
    messages.push_back(gated.WaitForResponse(id));
    ASSERT_TRUE(messages.back().contains("result")) << messages.back().dump();
  }
  const nlohmann::json first = Response(messages, 2)["result"];
  const nlohmann::json second = Response(messages, 3)["result"];
  const nlohmann::json third = Response(messages, 4)["result"];

  EXPECT_EQ(first["state"], "running");
  EXPECT_FALSE(first.contains("queuePosition")) << first.dump();
  EXPECT_EQ(second["state"], "running");
  EXPECT_FALSE(second.contains("queuePosition")) << second.dump();
  EXPECT_EQ(third["state"], "queued");
  ASSERT_TRUE(third.contains("queuePosition")) << third.dump();
  EXPECT_TRUE(third["queuePosition"].is_number_integer());
  EXPECT_EQ(third["queuePosition"], 1);
}

TEST_F(AssignmentQueueRpcTest, QueuedTaskHasARealTaskSessionWhileItWaits) {
  std::string error;
  ASSERT_TRUE(WriteAndLoadConfig("assignmentConcurrency: 2\n", error)) << error;
  const std::string parent = NewSession();
  ASSERT_FALSE(parent.empty());

  // As above: the first two Turns hold both slots until the gate opens at the end of the test.
  GatedServer gated(config_, *store_);
  for (int i = 0; i < 3; ++i) {
    gated.Send(Request(2 + i, "mcode/assignment/dispatch",
                       {{"sessionId", parent}, {"goal", "task " + std::to_string(i)}}));
  }
  std::vector<nlohmann::json> messages;
  for (int id : {2, 3, 4}) messages.push_back(gated.WaitForResponse(id));
  const nlohmann::json queued = Response(messages, 4)["result"];
  ASSERT_EQ(queued["state"], "queued") << queued.dump();
  const std::string session_id = queued["sessionId"].get<std::string>();
  EXPECT_FALSE(session_id.empty());
  EXPECT_NE(session_id, parent);

  // The queued task's Session exists and is a task of the assigner, as for a running one.
  protocol::SessionMetadata session;
  std::string load_error;
  ASSERT_TRUE(store_->Load(session_id, session, load_error)) << load_error;
  EXPECT_EQ(session.session_id, session_id);
  EXPECT_EQ(session.parent_session_id, parent);
  EXPECT_EQ(session.kind, protocol::SessionKind::kTask);
}

TEST_F(AssignmentQueueRpcTest, DefaultConcurrencyRunsASingleDispatchWithoutQueuePosition) {
  std::string error;
  ASSERT_TRUE(WriteAndLoadConfig("model: minimax/MiniMax-M3\n", error)) << error;
  ASSERT_EQ(config_.assignment_concurrency, 20);
  const std::string parent = NewSession();
  ASSERT_FALSE(parent.empty());

  const std::vector<nlohmann::json> messages = DispatchMany(parent, 1, 2);
  const nlohmann::json response = Response(messages, 2);
  ASSERT_TRUE(response.contains("result")) << response.dump();
  EXPECT_EQ(response["result"]["state"], "running");
  EXPECT_FALSE(response["result"].contains("queuePosition")) << response.dump();
}

TEST_F(AssignmentQueueRpcTest, ZeroConcurrencyIsRejectedAtConfigLoad) {
  std::string error;
  EXPECT_FALSE(WriteAndLoadConfig("assignmentConcurrency: 0\n", error));
  EXPECT_NE(error.find("assignmentConcurrency"), std::string::npos) << error;
}

}  // namespace
}  // namespace mcode::acp
