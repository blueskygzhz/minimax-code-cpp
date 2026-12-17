#include "agent-modules/acp-tool/runtime.h"

#include <chrono>
#include <filesystem>
#include <utility>

#include "acp/client.h"
#include "acp/protocol.h"
#include "shared/uuid.h"

namespace mcode::agent_modules::acp_tool {
namespace {

constexpr std::int64_t kCancelGraceMs = 2000;
constexpr std::int64_t kStopWaitMs = 2000;

std::string StringField(const nlohmann::json& value, const char* key) {
  if (!value.is_object()) return "";
  auto it = value.find(key);
  if (it == value.end() || !it->is_string()) return "";
  return it->get<std::string>();
}

}  // namespace

struct AcpRuntime::Record {
  std::string call_id;
  std::string agent_name;
  std::string prompt;
  std::string cwd;
  mutable std::mutex mutex;
  mutable std::condition_variable settled;
  AcpCallStatus status = AcpCallStatus::kQueued;
  std::string final_text;
  std::string session_id;
  std::string error_code;
  std::string error_message;
  bool done = false;
  bool stop_requested = false;
  std::shared_ptr<acp::ClientConnection> connection;
  std::thread thread;

  ~Record() {
    if (thread.joinable()) thread.join();
  }
};

// Collects the agent's streamed text and answers its permission requests fail-closed.
class AcpRuntime::Handler : public acp::Client {
 public:
  void SessionUpdate(const nlohmann::json& params) override {
    if (!params.is_object()) return;
    auto update_it = params.find("update");
    if (update_it == params.end() || !update_it->is_object()) return;
    const nlohmann::json& update = *update_it;
    if (StringField(update, "sessionUpdate") != "agent_message_chunk") return;
    auto content_it = update.find("content");
    if (content_it == update.end() || !content_it->is_object()) return;
    const nlohmann::json& content = *content_it;
    if (StringField(content, "type") != "text") return;
    const std::string text = StringField(content, "text");
    if (text.empty()) return;
    std::lock_guard<std::mutex> lock(text_mutex_);
    text_ += text;
  }

  nlohmann::json RequestPermission(const nlohmann::json& params) override {
    // The `acp` tool has no user to ask: choose a reject option when the agent offers one,
    // otherwise report the request cancelled so the agent fails closed.
    if (params.is_object()) {
      auto options_it = params.find("options");
      if (options_it != params.end() && options_it->is_array()) {
        for (const nlohmann::json& option : *options_it) {
          const std::string kind = StringField(option, "kind");
          if (kind != "reject_once" && kind != "reject_always") continue;
          const std::string option_id = StringField(option, "optionId");
          if (!option_id.empty()) {
            return nlohmann::json{
                {"outcome", {{"outcome", "selected"}, {"optionId", option_id}}}};
          }
        }
      }
    }
    return nlohmann::json{{"outcome", {{"outcome", "cancelled"}}}};
  }

  std::string Text() const {
    std::lock_guard<std::mutex> lock(text_mutex_);
    return text_;
  }

 private:
  mutable std::mutex text_mutex_;
  std::string text_;
};

AcpRuntime::AcpRuntime(std::vector<AcpAgent> agents) : agents_(std::move(agents)) {}

AcpRuntime::~AcpRuntime() {
  std::vector<std::shared_ptr<Record>> records;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : calls_) records.push_back(entry.second);
  }
  for (const std::shared_ptr<Record>& record : records) {
    bool done = false;
    {
      std::lock_guard<std::mutex> lock(record->mutex);
      done = record->done;
    }
    if (!done) Cancel(record->call_id);
  }
  for (const std::shared_ptr<Record>& record : records) {
    if (record->thread.joinable()) record->thread.join();
  }
}

std::shared_ptr<AcpRuntime::Record> AcpRuntime::RecordOf(const std::string& call_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = calls_.find(call_id);
  return it == calls_.end() ? nullptr : it->second;
}

std::string AcpRuntime::Start(const std::string& agent_name, const std::string& prompt,
                              const std::string& cwd, std::string& error,
                              std::string* error_code) {
  auto fail = [&](const char* code, const std::string& message) {
    if (error_code != nullptr) *error_code = code;
    error = message;
    return std::string();
  };
  const AcpAgent* agent = nullptr;
  for (const AcpAgent& candidate : agents_) {
    if (candidate.name == agent_name) {
      agent = &candidate;
      break;
    }
  }
  if (agent == nullptr) return fail("AGENT_NOT_FOUND", "Agent not found: " + agent_name);
  if (agent->argv.empty() || agent->argv.front().empty()) {
    return fail("ACP_SPAWN_FAILED", "the ACP agent has no command.");
  }
  auto record = std::make_shared<Record>();
  record->call_id = "acp_" + shared::NewUuid();
  record->agent_name = agent_name;
  record->prompt = prompt;
  record->cwd = !agent->cwd.empty() ? agent->cwd : cwd;
  if (record->cwd.empty()) {
    std::error_code ec;
    record->cwd = std::filesystem::current_path(ec).string();
  }
  const AcpAgent spec = *agent;
  const std::string call_id = record->call_id;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    calls_[call_id] = record;
  }
  record->thread = std::thread(&AcpRuntime::RunCall, this, record, spec);
  return call_id;
}

bool AcpRuntime::WaitFor(const std::string& call_id, std::int64_t timeout_ms) const {
  std::shared_ptr<Record> record = RecordOf(call_id);
  if (!record) return true;
  std::unique_lock<std::mutex> lock(record->mutex);
  if (record->done) return true;
  if (timeout_ms <= 0) return false;
  return record->settled.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                  [&record] { return record->done; });
}

void AcpRuntime::Cancel(const std::string& call_id) {
  std::shared_ptr<Record> record = RecordOf(call_id);
  if (!record) return;
  std::shared_ptr<acp::ClientConnection> connection;
  std::string session_id;
  {
    std::lock_guard<std::mutex> lock(record->mutex);
    if (record->done) return;
    record->stop_requested = true;
    connection = record->connection;
    session_id = record->session_id;
  }
  if (connection && !session_id.empty()) {
    try {
      connection->Cancel(session_id);
    } catch (const std::exception&) {
    }
    if (WaitFor(call_id, kCancelGraceMs)) return;
  }
  if (connection) {
    try {
      connection->Close();
    } catch (const std::exception&) {
    }
  }
  WaitFor(call_id, kStopWaitMs);
}

std::optional<AcpCallOutcome> AcpRuntime::OutcomeOf(const std::string& call_id) const {
  std::shared_ptr<Record> record = RecordOf(call_id);
  if (!record) return std::nullopt;
  AcpCallOutcome outcome;
  std::lock_guard<std::mutex> lock(record->mutex);
  outcome.status = record->status;
  outcome.final_text = record->final_text;
  outcome.session_id = record->session_id;
  outcome.error_code = record->error_code;
  outcome.error_message = record->error_message;
  return outcome;
}

void AcpRuntime::RunCall(const std::shared_ptr<Record>& record, AcpAgent agent) {
  Handler handler;
  bool stop_now = false;
  {
    std::lock_guard<std::mutex> lock(record->mutex);
    if (record->stop_requested) {
      record->status = AcpCallStatus::kStopped;
      record->done = true;
      stop_now = true;
    } else {
      record->status = AcpCallStatus::kRunning;
    }
  }
  if (stop_now) {
    record->settled.notify_all();
    return;
  }

  auto stopped = [&record]() {
    std::lock_guard<std::mutex> lock(record->mutex);
    return record->stop_requested;
  };
  std::shared_ptr<acp::ClientConnection> connection;
  auto close_connection = [&connection]() {
    if (!connection) return;
    try {
      connection->Close();
    } catch (const std::exception&) {
    }
  };
  auto finish = [&](AcpCallStatus status, std::string error_code, std::string error_message) {
    close_connection();
    const std::string text = handler.Text();
    {
      std::lock_guard<std::mutex> lock(record->mutex);
      if (record->stop_requested && status != AcpCallStatus::kCompleted) {
        status = AcpCallStatus::kStopped;
        error_code.clear();
        error_message.clear();
      }
      record->status = status;
      record->final_text = text;
      record->error_code = std::move(error_code);
      record->error_message = std::move(error_message);
      record->done = true;
    }
    record->settled.notify_all();
  };

  try {
    connection = std::shared_ptr<acp::ClientConnection>(
        acp::ClientConnection::Spawn(agent.argv, handler, record->cwd).release());
  } catch (const std::exception& error) {
    finish(AcpCallStatus::kFailed, "ACP_SPAWN_FAILED", error.what());
    return;
  }
  {
    std::lock_guard<std::mutex> lock(record->mutex);
    record->connection = connection;
  }
  if (stopped()) {
    finish(AcpCallStatus::kStopped, "", "");
    return;
  }
  try {
    connection->Initialize(nlohmann::json{
        {"protocolVersion", acp::kProtocolVersion},
        {"clientCapabilities", nlohmann::json::object()}});
    if (stopped()) {
      finish(AcpCallStatus::kStopped, "", "");
      return;
    }
    const nlohmann::json session = connection->NewSession(nlohmann::json{{"cwd", record->cwd}});
    const std::string session_id = StringField(session, "sessionId");
    if (session_id.empty()) {
      finish(AcpCallStatus::kFailed, "ACP_PROTOCOL_ERROR",
             "the ACP agent did not return a sessionId.");
      return;
    }
    {
      std::lock_guard<std::mutex> lock(record->mutex);
      record->session_id = session_id;
    }
    if (stopped()) {
      finish(AcpCallStatus::kStopped, "", "");
      return;
    }
    nlohmann::json prompt_params{
        {"sessionId", session_id},
        {"prompt", nlohmann::json::array(
                       {nlohmann::json{{"type", "text"}, {"text", record->prompt}}})}};
    const nlohmann::json result = connection->Prompt(prompt_params);
    const std::string stop_reason = StringField(result, "stopReason");
    if (stop_reason == "cancelled") {
      finish(AcpCallStatus::kStopped, "", "");
    } else if (stop_reason.empty() || stop_reason == "end_turn") {
      finish(AcpCallStatus::kCompleted, "", "");
    } else {
      finish(AcpCallStatus::kFailed, "ACP_STOP_REASON",
             "the ACP agent ended with stopReason: " + stop_reason);
    }
  } catch (const acp::RemoteError& error) {
    finish(AcpCallStatus::kFailed, "ACP_REQUEST_FAILED", error.what());
  } catch (const std::exception& error) {
    finish(AcpCallStatus::kFailed, "ACP_REQUEST_FAILED", error.what());
  }
}

}  // namespace mcode::agent_modules::acp_tool
