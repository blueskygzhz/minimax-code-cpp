#include "acp/server.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>
#include <thread>

#include "acp/protocol.h"
#include "agent-modules/permission/engine.h"
#include "agent-tools/permission.h"
#include "agent-runtime/model_resolver.h"
#include "shared/jsonl.h"
#include "shared/strings.h"
#include "shared/uuid.h"

namespace mcode::acp {
namespace fs = std::filesystem;
namespace permission = mcode::agent_modules::permission;
namespace goal_mod = mcode::agent_modules::goal;

namespace {

const char* kModeDefault = "default";

// packages/code-acp `BASE_EXTENSION_METHODS`.
const std::vector<std::string> kBaseExtensionMethods = {
    "session/activate",
    "mcode/session/activate",
    "mcode/session/steer",
    "mcode/session/btw",
    "mcode/session/queue/list",
    "mcode/session/queue/enqueue",
    "mcode/session/queue/update",
    "mcode/session/queue/delete",
    "mcode/session/queue/steer",
    "mcode/session/delegation/get",
    "mcode/session/delegation/stop",
    "mcode/session/delegation/message",
    "mcode/session/delegation/transcript",
};

// packages/code-acp `GOAL_EXTENSION_METHODS`.
const std::vector<std::string> kGoalExtensionMethods = {
    "mcode/session/goal/get",
    "mcode/session/goal/create",
    "mcode/session/goal/patch",
    "mcode/session/goal/clear",
};

agent_runtime::ModelReference DefaultReference(const config::Config& config) {
  agent_runtime::ModelReference reference;
  std::string text = config.model;
  if (text.find('/') == std::string::npos) text = "minimax/" + text;
  std::string error;
  agent_runtime::ParseModelReference(text, reference, error);
  return reference;
}

std::string PromptText(const nlohmann::json& params, std::vector<std::string>& unsupported) {
  if (!params.is_object()) return "";
  return DecodePrompt(params.value("prompt", nlohmann::json()), unsupported);
}

void RejectAdditionalDirectories(const nlohmann::json& params) {
  if (!params.is_object() || !params.contains("additionalDirectories") ||
      params["additionalDirectories"].is_null()) {
    return;
  }
  const nlohmann::json& directories = params["additionalDirectories"];
  if (!directories.is_array() || !directories.empty()) {
    throw RpcError::InvalidParams("Additional directories are not supported by MiniMax Code ACP.");
  }
}

std::optional<std::string> ComparableAbsolutePath(const std::string& value) {
  const fs::path path(value);
  if (value.empty() || !path.is_absolute()) return std::nullopt;
  std::string normalized = path.lexically_normal().string();
#ifdef _WIN32
  std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
#endif
  return normalized;
}

bool IsInternalSubagentSession(const protocol::SessionMetadata& metadata) {
  if (metadata.kind == protocol::SessionKind::kTask) return true;
  std::string agent_name = shared::Trim(metadata.agent_name);
  std::transform(agent_name.begin(), agent_name.end(), agent_name.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return agent_name == "explore" || agent_name == "worker" || agent_name == "verifier";
}

std::string IsoTimestamp(std::int64_t milliseconds) {
  using namespace std::chrono;
  const std::chrono::milliseconds since_epoch(milliseconds);
  const seconds whole_seconds = floor<seconds>(since_epoch);
  const std::time_t raw_time = static_cast<std::time_t>(whole_seconds.count());
  std::tm utc{};
#ifdef _WIN32
  if (gmtime_s(&utc, &raw_time) != 0) return {};
#else
  if (gmtime_r(&raw_time, &utc) == nullptr) return {};
#endif
  const auto millis =
      duration_cast<std::chrono::milliseconds>(since_epoch - whole_seconds).count();
  std::ostringstream formatted;
  formatted << std::put_time(&utc, "%Y-%m-%dT%H:%M:%S") << '.' << std::setw(3)
            << std::setfill('0') << millis << 'Z';
  return formatted.str();
}

const char* StopReasonFor(const app::RunOutcome& outcome) {
  switch (outcome.status) {
    case protocol::ExecStatus::kSucceeded:
      return StopReasonEndTurn();
    case protocol::ExecStatus::kCancelled:
    case protocol::ExecStatus::kTimeout:
      return StopReasonCancelled();
    case protocol::ExecStatus::kLimitExceeded:
      return StopReasonMaxTurnRequests();
    case protocol::ExecStatus::kFailed:
      throw RpcError::Internal(
          outcome.error.message.empty()
              ? "MiniMax Code Runtime failed."
              : "MiniMax Code Runtime failed: " + outcome.error.message);
  }
  return StopReasonEndTurn();
}

nlohmann::json UsageJson(const agent_runtime::Usage& usage) {
  return nlohmann::json{{"inputTokens", usage.input},
                        {"outputTokens", usage.output},
                        {"totalTokens", usage.total_tokens}};
}

// --- parameter validation (packages/tui/src/acp/extensions.ts) ---------------

const nlohmann::json& RequireRecord(const nlohmann::json& value) {
  if (!value.is_object()) {
    throw RpcError::InvalidParams("Extension params must be an object.");
  }
  return value;
}

std::string RequireText(const nlohmann::json& value, const char* label) {
  if (!value.is_string() || shared::Trim(value.get<std::string>()).empty()) {
    throw RpcError::InvalidParams(std::string(label) + " must be a non-empty string.");
  }
  return shared::Trim(value.get<std::string>());
}

// Message text keeps its whitespace but must not be blank.
std::string RequireMessageText(const nlohmann::json& value, const char* label) {
  if (!value.is_string() || shared::Trim(value.get<std::string>()).empty()) {
    throw RpcError::InvalidParams(std::string(label) + " must be a non-empty string.");
  }
  return value.get<std::string>();
}

void RejectUnknownKeys(const nlohmann::json& params,
                       const std::vector<std::string>& supported) {
  for (auto it = params.begin(); it != params.end(); ++it) {
    if (it.key() == "_meta") continue;
    if (std::find(supported.begin(), supported.end(), it.key()) == supported.end()) {
      throw RpcError::InvalidParams(it.key() + " is not supported by this method.");
    }
  }
}

// Steering while the cancelled prompt Turn is still stopping: nothing is
// queued, and the client may retry once the prompt returns.
RpcError PromptStoppingError() {
  RpcError error = RpcError::Internal(
      "MiniMax Code Runtime failed: Session already has an active Turn. The cancelled ACP "
      "prompt Turn is still stopping; nothing was queued. Send the message as a new "
      "session/prompt once the cancelled prompt returns.");
  error.data = nlohmann::json{{"code", "local_session_busy"},
                              {"retryable", true},
                              {"reason", "prompt-turn-stopping"}};
  return error;
}

// `[{name, value}]` pairs (ACP env and header lists) to a map.
std::map<std::string, std::string> PairList(const nlohmann::json& value, const char* label) {
  std::map<std::string, std::string> pairs;
  if (value.is_null()) return pairs;
  if (!value.is_array()) throw RpcError::InvalidParams(std::string(label) + " must be an array.");
  for (const nlohmann::json& pair : value) {
    if (!pair.is_object() || !pair.value("name", nlohmann::json()).is_string() ||
        !pair.value("value", nlohmann::json()).is_string()) {
      throw RpcError::InvalidParams(std::string(label) + " entries need string name and value.");
    }
    pairs[pair["name"].get<std::string>()] = pair["value"].get<std::string>();
  }
  return pairs;
}

// packages/tui/src/acp/agent.ts `mapClientMcpServers`: an entry with `command`
// is stdio; otherwise `type` selects http or sse.
std::vector<ClientMcpServer> ParseClientMcpServers(const nlohmann::json& value) {
  if (!value.is_array()) throw RpcError::InvalidParams("mcpServers must be an array.");
  std::vector<ClientMcpServer> servers;
  for (const nlohmann::json& entry : value) {
    if (!entry.is_object()) throw RpcError::InvalidParams("Each MCP server must be an object.");
    ClientMcpServer server;
    server.name = RequireText(entry.value("name", nlohmann::json()), "MCP server name");
    if (entry.contains("command")) {
      server.type = "stdio";
      server.command = RequireText(entry["command"], "MCP server command");
      if (entry.contains("args")) {
        const nlohmann::json& args = entry["args"];
        if (!args.is_array()) throw RpcError::InvalidParams("MCP server args must be an array.");
        for (const nlohmann::json& arg : args) {
          if (!arg.is_string()) throw RpcError::InvalidParams("MCP server args must be strings.");
          server.args.push_back(arg.get<std::string>());
        }
      }
      server.env = PairList(entry.value("env", nlohmann::json()), "MCP server env");
    } else {
      const std::string type = entry.value("type", std::string());
      if (type != "http" && type != "sse") {
        throw RpcError::InvalidParams("Unsupported client MCP transport: " + type + ".");
      }
      server.type = type;
      server.url = RequireText(entry.value("url", nlohmann::json()), "MCP server url");
      server.headers = PairList(entry.value("headers", nlohmann::json()), "MCP server headers");
    }
    for (const ClientMcpServer& seen : servers) {
      if (seen.name == server.name) {
        throw RpcError::InvalidParams("Duplicate session MCP server name: " + server.name);
      }
    }
    servers.push_back(std::move(server));
  }
  return servers;
}

// Runtime config for one client server. Only stdio can be started by this
// build, so other transports carry no command and fail like a broken config
// server when the Turn loads its tools.
config::McpServerConfig RuntimeMcpConfig(const ClientMcpServer& server) {
  config::McpServerConfig config;
  config.name = server.name;
  if (server.type == "stdio") {
    config.command = server.command;
    config.args = server.args;
    config.env = server.env;
  }
  return config;
}

}  // namespace

namespace {

bool IsJsWhitespace(char c) {
  return c == ' ' || c == '\t' || c == '\v' || c == '\f' || c == '\r';
}

// Matches one line against `^\s*threadGoal\s*:\s*false\s*(?:#.*)?$`, the
// pattern packages/code-acp `readThreadGoalEnabledFromConfig` applies in
// multiline mode. A `#` before the key makes the line a comment, not a match.
bool LineDisablesThreadGoal(const std::string& line) {
  static const std::string kKey = "threadGoal";
  static const std::string kValue = "false";
  std::size_t pos = 0;
  while (pos < line.size() && IsJsWhitespace(line[pos])) ++pos;
  if (line.compare(pos, kKey.size(), kKey) != 0) return false;
  pos += kKey.size();
  while (pos < line.size() && IsJsWhitespace(line[pos])) ++pos;
  if (pos >= line.size() || line[pos] != ':') return false;
  ++pos;
  while (pos < line.size() && IsJsWhitespace(line[pos])) ++pos;
  if (line.compare(pos, kValue.size(), kValue) != 0) return false;
  pos += kValue.size();
  while (pos < line.size() && IsJsWhitespace(line[pos])) ++pos;
  return pos == line.size() || line[pos] == '#';
}

}  // namespace

bool ReadThreadGoalEnabled(const fs::path& data_dir) {
  std::ifstream in(data_dir / "config.yaml", std::ios::binary);
  if (!in) return true;
  std::string line;
  while (std::getline(in, line)) {
    if (LineDisablesThreadGoal(line)) return false;
  }
  return true;
}

namespace {

// The final_text of the report of an assignment that a restart found running.
constexpr const char* kInterruptedReportText =
    "interrupted by restart: the task did not finish before the process stopped.";

}  // namespace

Server::Server(config::Config config, app::SessionStore& store, ServerOptions options)
    : config_(std::move(config)), store_(store), options_(std::move(options)) {
  const fs::path data_dir = store_.paths().root.parent_path();
  goals_ = std::make_unique<goal_mod::Store>(data_dir / "goals.json");
  StartDelegation();
  assignment_store_ = std::make_unique<agent_modules::bunny::AssignmentStore>(
      data_dir / "bunny" / "assignments", AssignmentSessionFactory());
  assignments_ = std::make_unique<agent_modules::bunny::AssignmentQueue>(
      *assignment_store_, config_.assignment_concurrency,
      [this](const agent_modules::bunny::AssignmentRecord& started) {
        StartAssignmentRun(started);
      });
  assignment_reports_ = std::make_unique<agent_modules::bunny::AssignmentReportService>(
      *assignment_store_, data_dir / "bunny" / "assignment-reports.json",
      [this](const std::string& assigner_session_id, const std::string& combined_text) {
        return DeliverAssignmentReport(assigner_session_id, combined_text);
      });
  // Each leftover the queue just moved to failed gets its state: failed report now, so its assigner
  // hears of it at its next idle moment. Only this restart's leftovers are listed, and a report is
  // kept once per assignment_id, so a later restart does not report the same task again.
  for (const agent_modules::bunny::InterruptedAssignment& interrupted :
       assignments_->InterruptedOnStart()) {
    shared::Error report_failure;
    if (!assignment_reports_->OnAssignmentFinished(interrupted.assignment_id,
                                                   kInterruptedReportText, report_failure)) {
      std::cerr << "warning: the interruption of assignment " << interrupted.assignment_id
                << " could not be reported to " << interrupted.assigner_session_id << ": "
                << report_failure.message << "\n";
    }
  }
}

Server::~Server() { JoinAssignmentRuns(); }

int Server::Serve(std::istream& in, std::ostream& out, const std::atomic<bool>* cancel) {
  connection_ = std::make_unique<Connection>(in, out);
  EnableAssignmentRuns();
  {
    std::lock_guard<std::mutex> lock(worker_mutex_);
    stopping_ = false;
  }

  std::thread worker([this]() {
    for (;;) {
      nlohmann::json request;
      {
        std::unique_lock<std::mutex> lock(worker_mutex_);
        request_ready_.wait(lock, [this] { return stopping_ || !requests_.empty(); });
        if (stopping_ && requests_.empty()) return;
        request = std::move(requests_.front());
        requests_.pop_front();
      }
      const nlohmann::json id = request.value("id", nlohmann::json());
      const std::string method = request.value("method", std::string());
      const nlohmann::json params = request.value("params", nlohmann::json());
      try {
        if (method == method::kSessionPrompt) {
          StartPrompt(id, params);  // answers from its own thread
          continue;
        }
        const nlohmann::json result = HandleRequest(method, params);
        connection_->Respond(id, result);
      } catch (const RpcError& error) {
        connection_->RespondError(id, error);
      } catch (const std::exception& error) {
        connection_->RespondError(id, RpcError::Internal(error.what()));
      }
    }
  });

  nlohmann::json message;
  while (connection_->Read(message)) {
    if (cancel != nullptr && cancel->load()) break;
    const std::string method = message.value("method", std::string());
    const bool is_request = message.contains("id") && !message["id"].is_null();
    if (!is_request) {
      try {
        HandleNotification(method, message.value("params", nlohmann::json()));
      } catch (const std::exception&) {
        // A notification has no reply channel.
      }
      continue;
    }
    {
      std::lock_guard<std::mutex> lock(worker_mutex_);
      requests_.push_back(std::move(message));
    }
    request_ready_.notify_one();
  }

  {
    std::lock_guard<std::mutex> lock(worker_mutex_);
    stopping_ = true;
  }
  request_ready_.notify_all();
  worker.join();
  // The worker is done, so no further prompt threads can be started.
  for (std::thread& prompt : prompt_threads_) prompt.join();
  prompt_threads_.clear();
  JoinAssignmentRuns();
  return 0;
}

void Server::HandleNotification(const std::string& method, const nlohmann::json& params) {
  if (method == method::kSessionCancel) {
    std::shared_ptr<SessionState> session = FindSession(params);
    if (session) {
      {
        std::lock_guard<std::mutex> lock(session->state_mutex);
        if (session->prompt_running) session->prompt_stopping = true;
      }
      session->cancel.store(true);
    }
  }
}

nlohmann::json Server::HandleRequest(const std::string& method, const nlohmann::json& params) {
  if (method == method::kInitialize) return Initialize(params);
  if (method == method::kAuthenticate) return Authenticate(params);
  if (method == method::kSessionNew) return SessionNew(params);
  if (method == method::kSessionLoad) return SessionLoad(params, true);
  if (method == method::kSessionResume) return SessionLoad(params, false);
  if (method == "session/fork") return SessionFork(params);
  if (method == method::kSessionList) return SessionList(params);
  if (method == method::kSessionClose) return SessionClose(params);
  if (method == method::kSessionSetMode) return SessionSetMode(params);
  if (method == method::kSessionSetModel) return SessionSetModel(params);
  if (method == method::kSessionSetConfigOption) return SessionSetConfigOption(params);

  if (method == "session/activate" || method == "mcode/session/activate") return Activate(params);
  if (method == "mcode/session/steer") return Steer(params);
  if (method == "mcode/session/queue/list") return QueueList(params);
  if (method == "mcode/session/queue/enqueue") return QueueEnqueue(params);
  if (method == "mcode/session/queue/update") return QueueUpdate(params);
  if (method == "mcode/session/queue/delete") return QueueDelete(params);
  if (method == "mcode/session/queue/steer") return QueueSteer(params);
  if (method == "mcode/session/btw" || method == "_session/side_question") {
    return SideQuestion(params);
  }
  if (method == "mcode/session/goal/get") return GoalGet(params);
  if (method == "mcode/session/goal/create") return GoalCreate(params);
  if (method == "mcode/session/goal/patch") return GoalPatch(params);
  if (method == "mcode/session/goal/clear") return GoalClear(params);
  if (method == "mcode/session/delegation/get") return DelegationGet(params);
  if (method == "mcode/session/delegation/stop") return DelegationStop(params);
  if (method == "mcode/session/delegation/message") return DelegationMessage(params);
  if (method == "mcode/session/delegation/transcript") return DelegationTranscript(params);
  if (method == "mcode/assignment/dispatch") return AssignmentDispatch(params);
  if (method == "mcode/assignment/list") return AssignmentList(params);

  throw RpcError::MethodNotFound(method);
}

nlohmann::json Server::Initialize(const nlohmann::json& params) {
  const nlohmann::json capabilities = params.value("clientCapabilities", nlohmann::json::object());
  const bool terminal_auth =
      capabilities.value("auth", nlohmann::json::object()).value("terminal", false) ||
      capabilities.value("_meta", nlohmann::json::object()).value("terminal-auth", false);

  // Extension notifications are opt-in, as in packages/tui/src/acp/extensions.ts.
  extension_notifications_ = false;
  const nlohmann::json meta = capabilities.value("_meta", nlohmann::json::object());
  if (meta.contains("minimax-code/extensions")) {
    const nlohmann::json& extension = meta["minimax-code/extensions"];
    if (extension.is_boolean()) {
      extension_notifications_ = extension.get<bool>();
    } else if (extension.is_object()) {
      extension_notifications_ = extension.value("version", 0) == 1 &&
                                 extension.value("notifications", false);
    }
  }

  nlohmann::json methods = nlohmann::json::array();
  for (std::size_t i = 0; i < kBaseExtensionMethods.size(); ++i) {
    if (i == 9 && options_.goals_enabled) {
      for (const std::string& goal_method : kGoalExtensionMethods) methods.push_back(goal_method);
    }
    methods.push_back(kBaseExtensionMethods[i]);
  }
  nlohmann::json notifications =
      nlohmann::json::array({"mcode/session/current_session_update",
                             "mcode/session/queue_update"});
  if (options_.goals_enabled) notifications.push_back("mcode/session/goal_update");
  notifications.push_back("mcode/session/delegation_update");

  nlohmann::json result{
      {"protocolVersion", kProtocolVersion},
      {"agentCapabilities",
       {{"loadSession", true},
        {"mcpCapabilities", {{"http", true}, {"sse", true}}},
        {"promptCapabilities",
         {{"image", false}, {"audio", false}, {"embeddedContext", false}}},
        {"sessionCapabilities",
         {{"list", nlohmann::json::object()},
          {"fork", nlohmann::json::object()},
          {"resume", nlohmann::json::object()},
          {"close", nlohmann::json::object()}}}}},
      {"agentInfo",
       {{"name", "minimax-code"}, {"title", "MiniMax Code"}, {"version", options_.version}}},
      {"_meta",
       {{"minimax-code/profile", options_.profile_label},
        {"promptQueueing", {{"supported", true}}},
        {"sideQuestion", {{"supported", true}}},
        {"minimax-code/extensions",
         {{"version", 1}, {"methods", methods}, {"notifications", notifications}}}}}};

  if (terminal_auth) {
    result["authMethods"] = AuthMethods(options_.explicit_profile);
  }
  return result;
}

nlohmann::json Server::AuthMethods(const std::string& explicit_profile) {
  // packages/code-acp BOOTSTRAP_AUTH_METHODS / TUI AUTH_METHODS. The API key
  // variable is MINIMAX_API_KEY: the one this build's config reads. The
  // reference names MCODE_PROVIDER_API_KEY, which this build does not read.
  nlohmann::json login_cn = nlohmann::json::array({"login", "--region", "cn"});
  nlohmann::json login_global = nlohmann::json::array({"login", "--region", "global"});
  if (!explicit_profile.empty()) {
    login_cn.push_back("--profile");
    login_cn.push_back(explicit_profile);
    login_global.push_back("--profile");
    login_global.push_back(explicit_profile);
  }
  const nlohmann::json api_key_var = nlohmann::json::array(
      {nlohmann::json{{"name", "MINIMAX_API_KEY"}, {"label", "MiniMax API key"}, {"secret", true}}});
  return nlohmann::json::array(
      {nlohmann::json{{"type", "terminal"},
                      {"id", "minimax-code-login"},
                      {"name", "Sign in to MiniMax Code (Mainland China)"},
                      {"args", login_cn}},
       nlohmann::json{{"type", "terminal"},
                      {"id", "minimax-code-login-global"},
                      {"name", "Sign in to MiniMax Code (Global)"},
                      {"args", login_global}},
       nlohmann::json{{"type", "env_var"},
                      {"id", "minimax-code-api-key"},
                      {"name", "Use a MiniMax API key (Mainland China)"},
                      {"vars", api_key_var}},
       nlohmann::json{{"type", "env_var"},
                      {"id", "minimax-code-api-key-global"},
                      {"name", "Use a MiniMax API key (Global)"},
                      {"vars", api_key_var}}});
}

nlohmann::json Server::Authenticate(const nlohmann::json& params) {
  const std::string method_id = params.value("methodId", std::string());
  static const std::vector<std::string> kMethods = {
      "minimax-code-login", "minimax-code-login-global", "minimax-code-api-key",
      "minimax-code-api-key-global"};
  if (std::find(kMethods.begin(), kMethods.end(), method_id) == kMethods.end()) {
    throw RpcError::InvalidParams("Unknown authentication method.");
  }
  return nlohmann::json::object();
}

nlohmann::json Server::SessionNew(const nlohmann::json& params) {
  const std::string cwd = params.value("cwd", std::string());
  if (cwd.empty()) throw RpcError::InvalidParams("session/new requires cwd.");
  // Validated before anything is written, so a bad entry leaves no Session behind.
  std::vector<ClientMcpServer> mcp_servers;
  if (params.contains("mcpServers") && !params["mcpServers"].is_null()) {
    mcp_servers = ParseClientMcpServers(params["mcpServers"]);
  }

  protocol::SessionMetadata metadata;
  metadata.session_id = shared::NewUuid();
  metadata.workspace_dir = fs::path(cwd).lexically_normal().string();
  metadata.kind = protocol::SessionKind::kConversation;
  metadata.status = protocol::SessionStatusView::kStarted;
  const agent_runtime::ModelReference reference = DefaultReference(config_);
  metadata.model = protocol::ModelIdentity{reference.provider_id, reference.model_id,
                                           reference.variant};
  metadata.created_at_ms = agent_runtime::NowMillis();
  metadata.updated_at_ms = metadata.created_at_ms;

  std::string error;
  if (!store_.Create(metadata, error)) {
    throw RpcError::Internal("cannot create the Session: " + error);
  }

  std::shared_ptr<SessionState> session = SessionStateFor(metadata);
  session->mcp_servers = std::move(mcp_servers);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_[session->session_id] = session;
  }
  return ControlState(*session);
}

nlohmann::json Server::SessionLoad(const nlohmann::json& params, bool replay) {
  RejectAdditionalDirectories(params);
  if (!params.is_object() || !params.contains("sessionId") || !params["sessionId"].is_string()) {
    throw RpcError::InvalidParams("sessionId is required.");
  }
  const std::string session_id = params["sessionId"].get<std::string>();
  if (session_id.empty()) throw RpcError::InvalidParams("sessionId is required.");

  protocol::SessionMetadata metadata;
  std::string error;
  if (!store_.Load(session_id, metadata, error)) {
    throw RpcError::ResourceNotFound("Session " + session_id + " was not found.");
  }
  if (IsInternalSubagentSession(metadata)) {
    throw RpcError::InvalidParams("Sub-agent Sessions are internal and cannot be opened.");
  }
  if (!params.contains("cwd") || !params["cwd"].is_string()) {
    throw RpcError::InvalidParams("cwd must be an absolute path matching the Session workspace.");
  }
  const std::string cwd = params["cwd"].get<std::string>();
  const std::optional<std::string> requested_cwd = ComparableAbsolutePath(cwd);
  const std::optional<std::string> stored_cwd = ComparableAbsolutePath(metadata.workspace_dir);
  if (!requested_cwd || !stored_cwd || *requested_cwd != *stored_cwd) {
    throw RpcError::InvalidParams("Requested cwd does not match the persisted session workspace: " +
                                  cwd + ".");
  }

  std::vector<app::LedgerEntry> history;
  if (replay) {
    // Validate the complete ledger before attaching the Session or replaying partial updates.
    error.clear();
    history = store_.LoadLedgerEntries(metadata, error);
    if (!error.empty()) {
      throw RpcError::Internal("cannot load Session history: " + error);
    }
  }

  std::shared_ptr<SessionState> session = SessionStateFor(metadata);
  {
    // Loading keeps the MCP servers the Session already has in this process.
    std::lock_guard<std::mutex> lock(mutex_);
    auto previous = sessions_.find(session_id);
    if (previous != sessions_.end()) session->mcp_servers = previous->second->mcp_servers;
    sessions_[session_id] = session;
  }

  if (replay) {
    std::map<const agent_runtime::ToolCallBlock*, std::string> tool_ids_by_call;
    std::map<std::string, std::string> tool_ids;
    std::size_t fallback_tool_index = 0;
    for (const app::LedgerEntry& entry : history) {
      const auto* assistant = std::get_if<agent_runtime::AssistantMessage>(&entry.message);
      if (assistant == nullptr) continue;
      for (const agent_runtime::ContentBlock& block : assistant->content) {
        const auto* call = std::get_if<agent_runtime::ToolCallBlock>(&block);
        if (call == nullptr) continue;
        const std::string tool_id = call->id.empty()
                                        ? "history-tool-call-" +
                                              std::to_string(fallback_tool_index++)
                                        : call->id;
        tool_ids_by_call[call] = tool_id;
        if (!call->id.empty()) tool_ids[call->id] = tool_id;
      }
    }

    for (const app::LedgerEntry& entry : history) {
      const agent_runtime::Message& message = entry.message;
      if (const auto* user = std::get_if<agent_runtime::UserMessage>(&message)) {
        if (user->text.rfind("<system-reminder>", 0) == 0) continue;
        nlohmann::json update{{"sessionUpdate", "user_message_chunk"},
                              {"messageId", entry.id},
                              {"content", TextContent(user->text)}};
        SendUpdate(session_id, update);
        continue;
      }
      if (const auto* assistant = std::get_if<agent_runtime::AssistantMessage>(&message)) {
        for (const agent_runtime::ContentBlock& block : assistant->content) {
          if (const auto* text = std::get_if<agent_runtime::TextBlock>(&block)) {
            if (text->text.empty()) continue;
            nlohmann::json update = MessageChunk(text->text);
            update["messageId"] = entry.id;
            SendUpdate(session_id, update);
            continue;
          }
          if (const auto* thinking = std::get_if<agent_runtime::ThinkingBlock>(&block)) {
            if (thinking->redacted) {
              SendUpdate(session_id,
                         MessageChunk("[Unsupported history content: redacted thinking omitted]"));
            } else if (!thinking->thinking.empty()) {
              nlohmann::json update = ThoughtChunk(thinking->thinking);
              update["messageId"] = entry.id;
              SendUpdate(session_id, update);
            }
            continue;
          }
          const auto* call = std::get_if<agent_runtime::ToolCallBlock>(&block);
          if (call != nullptr) {
            const auto id = tool_ids_by_call.find(call);
            const std::string tool_id = id == tool_ids_by_call.end() ? call->id : id->second;
            if (tool_id.empty()) {
              SendUpdate(session_id,
                         MessageChunk("[Unsupported history content: tool call has no id]"));
            } else {
              SendUpdate(session_id, ToolCallStart(tool_id, call->name, call->arguments));
            }
          }
        }
        continue;
      }
      if (const auto* result = std::get_if<agent_runtime::ToolResultMessage>(&message)) {
        const auto id = tool_ids.find(result->tool_call_id);
        const std::string tool_id =
            id == tool_ids.end() ? result->tool_call_id : id->second;
        if (tool_id.empty()) {
          SendUpdate(session_id,
                     MessageChunk("[Unsupported history content: tool result has no call id]"));
        } else {
          SendUpdate(session_id, ToolCallUpdate(tool_id, result->tool_name, result->text,
                                                result->is_error));
        }
      }
    }
  }
  return ControlState(*session);
}

nlohmann::json Server::SessionFork(const nlohmann::json& params) {
  if (params.is_object() && params.contains("additionalDirectories") &&
      params["additionalDirectories"].is_array() &&
      !params["additionalDirectories"].empty()) {
    throw RpcError::InvalidParams("additionalDirectories is not supported.");
  }
  const std::string session_id = params.value("sessionId", std::string());
  if (session_id.empty()) throw RpcError::InvalidParams("sessionId is required.");

  protocol::SessionMetadata source;
  std::string error;
  if (!store_.Load(session_id, source, error)) {
    throw RpcError::ResourceNotFound("Session " + session_id + " was not found.");
  }
  const std::string cwd = params.value("cwd", std::string());
  if (!cwd.empty() && fs::path(cwd).lexically_normal().string() != source.workspace_dir) {
    throw RpcError::InvalidParams("cwd " + cwd + " does not match the Session workspace " +
                                  source.workspace_dir + ".");
  }
  // Without `mcpServers` the fork keeps its source's MCP servers, as the reference does.
  std::vector<ClientMcpServer> mcp_servers;
  if (params.contains("mcpServers") && !params["mcpServers"].is_null()) {
    mcp_servers = ParseClientMcpServers(params["mcpServers"]);
  } else {
    std::lock_guard<std::mutex> lock(mutex_);
    auto source_state = sessions_.find(session_id);
    if (source_state != sessions_.end()) mcp_servers = source_state->second->mcp_servers;
  }

  protocol::SessionMetadata fork = source;
  fork.session_id = shared::NewUuid();
  fork.type = protocol::SessionTypeView::kBranch;
  fork.status = protocol::SessionStatusView::kStarted;
  fork.activity = protocol::SessionActivityState::kIdle;
  fork.created_at_ms = agent_runtime::NowMillis();
  fork.updated_at_ms = fork.created_at_ms;
  fork.title = source.title.empty() ? "Fork" : source.title;

  error.clear();
  std::vector<agent_runtime::Message> history = store_.LoadLedger(source, error);
  if (!error.empty()) {
    throw RpcError::Internal("cannot load Session history for fork: " + error);
  }
  for (auto it = history.begin(); it != history.end();) {
    const auto* user = std::get_if<agent_runtime::UserMessage>(&*it);
    if (user != nullptr && user->text.rfind("<system-reminder>", 0) == 0) {
      it = history.erase(it);
      continue;
    }
    ++it;
  }
  if (!store_.Create(fork, error)) {
    throw RpcError::Internal("cannot create the forked Session: " + error);
  }
  if (!history.empty() && !store_.AppendLedger(fork, history, error)) {
    throw RpcError::Internal("cannot copy the Session history: " + error);
  }

  std::shared_ptr<SessionState> session = SessionStateFor(fork);
  session->mcp_servers = std::move(mcp_servers);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_[session->session_id] = session;
  }
  return ControlState(*session);
}

nlohmann::json Server::SessionList(const nlohmann::json& params) {
  std::size_t limit = 100;
  if (params.is_object() && params.contains("limit") && !params["limit"].is_null()) {
    const nlohmann::json& requested_limit = params["limit"];
    if (!requested_limit.is_number_integer() || requested_limit.is_boolean()) {
      throw RpcError::InvalidParams("limit must be a positive integer.");
    }
    std::uint64_t value = 0;
    if (requested_limit.is_number_unsigned()) {
      value = requested_limit.get<std::uint64_t>();
    } else {
      const std::int64_t signed_value = requested_limit.get<std::int64_t>();
      if (signed_value <= 0) {
        throw RpcError::InvalidParams("limit must be an integer from 1 to 100000.");
      }
      value = static_cast<std::uint64_t>(signed_value);
    }
    if (value == 0 || value > 100000) {
      throw RpcError::InvalidParams("limit must be an integer from 1 to 100000.");
    }
    limit = static_cast<std::size_t>(value);
  }

  std::string cwd;
  if (params.is_object() && params.contains("cwd") && !params["cwd"].is_null()) {
    if (!params["cwd"].is_string()) throw RpcError::InvalidParams("cwd must be a string.");
    cwd = params["cwd"].get<std::string>();
  }
  std::optional<std::string> requested_cwd;
  if (!cwd.empty()) {
    requested_cwd = ComparableAbsolutePath(cwd);
    if (!requested_cwd) {
      throw RpcError::InvalidParams("Session list cwd must be absolute.");
    }
  }

  std::string cursor;
  if (params.is_object() && params.contains("cursor") && !params["cursor"].is_null()) {
    if (!params["cursor"].is_string()) throw RpcError::InvalidParams("cursor must be a string.");
    cursor = params["cursor"].get<std::string>();
  }

  std::string error;
  std::vector<protocol::SessionMetadata> all = store_.List(0, error);
  if (!error.empty()) throw RpcError::Internal("cannot list Sessions: " + error);
  std::vector<protocol::SessionMetadata> eligible;
  for (const protocol::SessionMetadata& metadata : all) {
    if (IsInternalSubagentSession(metadata)) continue;
    // Peek Sessions (the `/btw` side questions) are hidden from the list.
    if (metadata.kind == protocol::SessionKind::kPeek) continue;
    const std::optional<std::string> session_cwd = ComparableAbsolutePath(metadata.workspace_dir);
    if (!session_cwd) continue;
    if (requested_cwd && *session_cwd != *requested_cwd) continue;
    eligible.push_back(metadata);
  }
  std::sort(eligible.begin(), eligible.end(),
            [](const protocol::SessionMetadata& left, const protocol::SessionMetadata& right) {
              if (left.updated_at_ms != right.updated_at_ms) {
                return left.updated_at_ms > right.updated_at_ms;
              }
              return left.session_id < right.session_id;
            });

  std::size_t start = 0;
  if (!cursor.empty()) {
    const auto anchor = std::find_if(eligible.begin(), eligible.end(), [&cursor](const auto& item) {
      return item.session_id == cursor;
    });
    if (anchor == eligible.end()) return nlohmann::json{{"sessions", nlohmann::json::array()}};
    start = static_cast<std::size_t>(std::distance(eligible.begin(), anchor)) + 1;
  }

  nlohmann::json sessions = nlohmann::json::array();
  const std::size_t end = std::min(eligible.size(), start + limit);
  for (std::size_t index = start; index < end; ++index) {
    const protocol::SessionMetadata& metadata = eligible[index];
    nlohmann::json info{{"sessionId", metadata.session_id}, {"cwd", metadata.workspace_dir}};
    if (!metadata.title.empty()) info["title"] = metadata.title;
    const std::string updated_at = IsoTimestamp(metadata.updated_at_ms);
    if (!updated_at.empty()) info["updatedAt"] = updated_at;
    sessions.push_back(std::move(info));
  }
  nlohmann::json result{{"sessions", sessions}};
  if (end < eligible.size() && !sessions.empty()) {
    result["nextCursor"] = eligible[end - 1].session_id;
  }
  return result;
}

nlohmann::json Server::SessionClose(const nlohmann::json& params) {
  const std::string session_id =
      params.is_object() ? params.value("sessionId", std::string()) : std::string();
  if (session_id.empty()) throw RpcError::InvalidParams("sessionId is required.");

  // Closing is only valid for an ACP attachment owned by this Server. Do not
  // let FindSession re-attach a persisted Session after it has been closed.
  std::shared_ptr<SessionState> session;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
      throw RpcError::ResourceNotFound("Session " + session_id + " is not attached.");
    }
    session = it->second;
  }
  {
    std::lock_guard<std::mutex> lock(session->state_mutex);
    session->prompt_stopping = session->prompt_running;
  }
  session->cancel.store(true);
  session->closed = true;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_.erase(session_id);
  }
  return nlohmann::json::object();
}

nlohmann::json Server::SessionSetMode(const nlohmann::json& params) {
  std::shared_ptr<SessionState> session = FindSession(params);
  const std::string mode_id = params.value("modeId", std::string());
  // Plan Mode is not offered by the headless host (no review surface), so only
  // the default mode can be selected; see ModesState.
  if (mode_id != kModeDefault) {
    throw RpcError::InvalidParams("Unknown mode: " + mode_id);
  }
  session->plan_mode = false;
  SendUpdate(session->session_id, CurrentModeUpdate(mode_id));
  return nlohmann::json{{"modes", ModesState(*session)}};
}

nlohmann::json Server::SessionSetModel(const nlohmann::json& params) {
  std::shared_ptr<SessionState> session = FindSession(params);
  const std::string model = params.value("modelId", std::string());
  if (model.empty()) throw RpcError::InvalidParams("modelId is required.");
  session->model = model;
  SendUpdate(session->session_id,
             nlohmann::json{{"sessionUpdate", "current_model_update"}, {"modelId", model}});
  return ModelsState(*session);
}

nlohmann::json Server::SessionSetConfigOption(const nlohmann::json& params) {
  std::shared_ptr<SessionState> session = FindSession(params);
  const std::string config_id = params.value("configId", std::string());
  const std::string value = params.value("value", std::string());
  if (config_id == "permission-mode") {
    protocol::PermissionMode mode;
    if (!protocol::ParsePermissionMode(value, mode)) {
      throw RpcError::InvalidParams("Unknown permission mode: " + value);
    }
    session->permission = mode;
  } else if (config_id == "model") {
    session->model = value;
  } else if (config_id == "thought_level") {
    session->effort = value;
  } else {
    throw RpcError::InvalidParams("Unknown config option: " + config_id);
  }
  return nlohmann::json{{"configOptions", ConfigOptions(*session)}};
}

namespace {

// Marks a Session busy for the length of one of its Turns. While it is busy, the reports of its
// assignments wait in AssignmentReportService instead of being appended to its ledger mid-Turn.
class CoordinatorBusy {
 public:
  CoordinatorBusy(agent_modules::bunny::AssignmentReportService& reports, std::string session_id)
      : reports_(reports), session_id_(std::move(session_id)) {
    reports_.SetCoordinatorBusy(session_id_, true);
  }
  ~CoordinatorBusy() { reports_.SetCoordinatorBusy(session_id_, false); }
  CoordinatorBusy(const CoordinatorBusy&) = delete;
  CoordinatorBusy& operator=(const CoordinatorBusy&) = delete;

 private:
  agent_modules::bunny::AssignmentReportService& reports_;
  const std::string session_id_;
};

}  // namespace

app::RunOutcome Server::RunOnce(const std::shared_ptr<SessionState>& session,
                                const std::string& prompt, const std::string& session_id) {
  app::TurnService service(config_, store_);
  if (options_.provider_factory) service.SetProviderFactory(options_.provider_factory);
  app::TurnRequest request;
  request.prompt = prompt;
  request.session_id = session_id;
  request.workspace = session->cwd;
  request.model = session->model.empty() ? DefaultReference(config_) : [&] {
    agent_runtime::ModelReference reference;
    std::string error;
    if (!agent_runtime::ParseModelReference(session->model, reference, error)) {
      throw RpcError::InvalidParams("Invalid model: " + session->model);
    }
    return reference;
  }();
  request.effort = session->effort;
  request.permission = session->permission;
  request.context_mode = session->context_mode;
  request.prompt_mode = session->prompt_mode;
  // threadGoal in config.yaml: the goal tools are offered to every Turn of this process.
  request.thread_goal = options_.goals_enabled;
  if (!options_.system_prompt.empty()) request.system_prompt = options_.system_prompt;
  request.append_system_prompt = options_.append_system_prompt;
  // Every Turn of this process can delegate: the `task` tool is projected by the
  // Turn service from the runtime the ACP server owns.
  request.subagent = delegation_.get();
  // The same queue `mcode/assignment/dispatch` dispatches through; the Turn offers assignment_create
  // only to an ordinary conversation (turn_service.cc).
  request.assignments = assignments_.get();
  for (const ClientMcpServer& server : session->mcp_servers) {
    request.session_mcp_servers.push_back(RuntimeMcpConfig(server));
  }

  agent_tools::PermissionGate gate(session->permission, session->cwd,
                                   store_.paths().root.parent_path(), session->session_id);
  request.authorize = [this, session, &gate](const agent_core::ToolDefinition& definition,
                                             const nlohmann::json& arguments,
                                             std::string& deny_reason) {
    const permission::Decision decision = gate.Check(definition, arguments);
    if (decision.behavior == permission::Behavior::kAllow) return true;
    if (decision.behavior == permission::Behavior::kDeny) {
      deny_reason = "Permission denied: " + decision.reason;
      return false;
    }
    std::string denial;
    if (RequestPermission(session, definition.name, definition.description, arguments,
                          decision.reason, denial)) {
      return true;
    }
    deny_reason = denial.empty() ? permission::AskRefusal(decision) : denial;
    return false;
  };
  // Steering: messages another ACP request delivered while this Turn streams.
  request.take_steering = [session]() {
    std::lock_guard<std::mutex> lock(session->state_mutex);
    std::vector<std::string> pending;
    pending.swap(session->steering);
    return pending;
  };
  request.on_started = [session](const protocol::RunIds& ids, bool) {
    std::lock_guard<std::mutex> lock(session->state_mutex);
    session->active_turn_id = ids.turn_id;
    session->started_turn_id = ids.turn_id;
    session->state_changed.notify_all();
  };

  agent_core::TurnEvents events;
  events.on_text_delta = [this, session](const std::string& delta) {
    SendUpdate(session->session_id, MessageChunk(delta));
  };
  events.on_thinking_delta = [this, session](const std::string& delta) {
    SendUpdate(session->session_id, ThoughtChunk(delta));
  };
  events.on_tool_start = [this, session](const agent_runtime::ToolCallBlock& call) {
    SendUpdate(session->session_id, ToolCallStart(call.id, call.name, call.arguments));
  };
  events.on_tool_end = [this, session](const agent_runtime::ToolResultMessage& result) {
    SendUpdate(session->session_id,
               ToolCallUpdate(result.tool_call_id, result.tool_name, result.text,
                              result.is_error));
  };
  events.on_warning = [this, session](const std::string& message) {
    SendUpdate(session->session_id, MessageChunk(message));
  };

  // Released after the Turn returns, so reports that arrived during it are delivered then.
  CoordinatorBusy busy(*assignment_reports_, session_id);
  return service.Run(request, events, &session->cancel);
}

namespace {

// `_meta["minimax-code/turn"]` of a prompt result, as packages/tui sends it.
nlohmann::json PromptResultJson(const app::RunOutcome& outcome) {
  nlohmann::json meta{{"runId", "acp_" + outcome.ids.turn_id},
                      {"turnId", outcome.ids.turn_id},
                      {"durationMs", outcome.duration_ms},
                      {"usageIncomplete", outcome.usage.total_tokens <= 0}};
  if (outcome.status != protocol::ExecStatus::kSucceeded && !outcome.error.message.empty()) {
    meta["error"] = nlohmann::json{{"message", outcome.error.message},
                                   {"code", outcome.error.code}};
  }
  nlohmann::json result{{"stopReason", StopReasonFor(outcome)},
                        {"_meta", nlohmann::json{{"minimax-code/turn", meta}}}};
  if (outcome.usage.total_tokens > 0) result["usage"] = UsageJson(outcome.usage);
  return result;
}

}  // namespace

void Server::StartPrompt(const nlohmann::json& id, const nlohmann::json& params) {
  std::shared_ptr<SessionState> session = FindSession(params);
  std::vector<std::string> unsupported;
  const std::string prompt = PromptText(params, unsupported);
  if (!unsupported.empty()) {
    SendUpdate(session->session_id,
               MessageChunk("[ignored " + unsupported.front() + " prompt content]"));
  }
  if (shared::Trim(prompt).empty()) {
    throw RpcError::InvalidParams("A prompt must carry at least one text block.");
  }
  if (!AdmitPrompt(*session)) {
    throw RpcError::InvalidParams("A prompt is already active for this session.");
  }
  try {
    prompt_threads_.emplace_back(&Server::RunPromptAndRespond, this, id, session, prompt);
  } catch (...) {
    ReleasePrompt(*session);
    throw;
  }
}

bool Server::AdmitPrompt(SessionState& session) {
  std::lock_guard<std::mutex> lock(session.state_mutex);
  if (session.prompt_running) return false;
  session.prompt_running = true;
  session.prompt_stopping = false;
  session.active_turn_id.clear();
  session.started_turn_id.clear();
  session.activation_error.clear();
  session.cancel.store(false);
  return true;
}

void Server::ReleasePrompt(SessionState& session) {
  {
    std::lock_guard<std::mutex> lock(session.state_mutex);
    session.prompt_running = false;
    session.prompt_stopping = false;
    session.active_turn_id.clear();
    session.cancel.store(false);
  }
  session.state_changed.notify_all();
}

void Server::RunPromptAndRespond(nlohmann::json id, std::shared_ptr<SessionState> session,
                                 std::string prompt) {
  bool ok = true;
  nlohmann::json result;
  RpcError error;
  try {
    result = PromptResultJson(RunOnce(session, prompt, session->session_id));
  } catch (const RpcError& failure) {
    ok = false;
    error = failure;
  } catch (const std::exception& failure) {
    ok = false;
    error = RpcError::Internal(failure.what());
  }
  // Released before the response, so the client's next prompt is admitted.
  ReleasePrompt(*session);
  if (ok) {
    connection_->Respond(id, result);
  } else {
    connection_->RespondError(id, error);
  }
}

nlohmann::json Server::Activate(const nlohmann::json& params) {
  RequireRecord(params);
  RequireText(params.value("sessionId", nlohmann::json()), "sessionId");
  std::shared_ptr<SessionState> session = FindSession(params);
  NotifyExtension("mcode/session/current_session_update",
                  nlohmann::json{{"sessionId", session->session_id}});
  return nlohmann::json{{"sessionId", session->session_id}};
}

nlohmann::json Server::Steer(const nlohmann::json& params) {
  RequireRecord(params);
  const std::string text = RequireMessageText(params.value("text", nlohmann::json()), "text");
  std::shared_ptr<SessionState> session = FindSession(params);
  std::string turn_id;
  bool stopped = false;
  {
    std::lock_guard<std::mutex> lock(session->state_mutex);
    turn_id = session->active_turn_id;
    stopped = session->prompt_stopping;
    if (session->prompt_running && !turn_id.empty() && !stopped) {
      session->steering.push_back(text);
    }
  }
  if (stopped) throw PromptStoppingError();
  if (turn_id.empty()) {
    throw RpcError::InvalidParams(
        "Steering requires an admitted, active ACP prompt Turn for this Session.");
  }
  return nlohmann::json{{"turnId", turn_id}, {"mode", "steered"}};
}

nlohmann::json Server::QueueList(const nlohmann::json& params) {
  std::shared_ptr<SessionState> session = FindSession(params);
  return nlohmann::json{{"items", QueueSnapshot(*session)}};
}

nlohmann::json Server::QueueEnqueue(const nlohmann::json& params) {
  RequireRecord(params);
  const std::string text = RequireMessageText(params.value("text", nlohmann::json()), "text");
  std::shared_ptr<SessionState> session = FindSession(params);
  QueuedItem item;
  item.item_id = "q_" + shared::NewUuid().substr(0, 12);
  item.session_id = session->session_id;
  item.content = text;
  item.created_at = agent_runtime::NowMillis();
  {
    std::lock_guard<std::mutex> lock(session->state_mutex);
    session->queue.push_back(item);
  }
  SaveQueue(*session);
  NotifyExtension("mcode/session/queue_update",
                  nlohmann::json{{"sessionId", session->session_id},
                                 {"items", QueueSnapshot(*session)}});
  return QueuedJson(item);
}

nlohmann::json Server::QueueUpdate(const nlohmann::json& params) {
  RequireRecord(params);
  const std::string item_id = RequireText(params.value("itemId", nlohmann::json()), "itemId");
  const std::string text = RequireMessageText(params.value("text", nlohmann::json()), "text");
  std::shared_ptr<SessionState> session = FindSession(params);
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(session->state_mutex);
    for (QueuedItem& item : session->queue) {
      if (item.item_id != item_id) continue;
      item.content = text;
      found = true;
      break;
    }
    if (!found) return nlohmann::json{{"item", nullptr}};
  }
  SaveQueue(*session);
  const std::vector<nlohmann::json> items = QueueSnapshot(*session);
  NotifyExtension("mcode/session/queue_update",
                  nlohmann::json{{"sessionId", session->session_id}, {"items", items}});
  for (const nlohmann::json& item : items) {
    if (item.value("itemId", std::string()) == item_id) return nlohmann::json{{"item", item}};
  }
  return nlohmann::json{{"item", nullptr}};
}

nlohmann::json Server::QueueDelete(const nlohmann::json& params) {
  RequireRecord(params);
  const std::string item_id = RequireText(params.value("itemId", nlohmann::json()), "itemId");
  std::shared_ptr<SessionState> session = FindSession(params);
  std::optional<nlohmann::json> removed;
  {
    std::lock_guard<std::mutex> lock(session->state_mutex);
    for (auto it = session->queue.begin(); it != session->queue.end(); ++it) {
      if (it->item_id != item_id) continue;
      removed = QueuedJson(*it);
      session->queue.erase(it);
      break;
    }
  }
  if (!removed) return nlohmann::json{{"item", nullptr}};
  SaveQueue(*session);
  NotifyExtension("mcode/session/queue_update",
                  nlohmann::json{{"sessionId", session->session_id},
                                 {"items", QueueSnapshot(*session)}});
  return nlohmann::json{{"item", *removed}};
}

nlohmann::json Server::QueueSteer(const nlohmann::json& params) {
  RequireRecord(params);
  const std::string item_id = RequireText(params.value("itemId", nlohmann::json()), "itemId");
  std::shared_ptr<SessionState> session = FindSession(params);
  QueuedItem item;
  std::string steered_turn_id;
  bool steer = false;
  {
    std::lock_guard<std::mutex> lock(session->state_mutex);
    auto it = std::find_if(session->queue.begin(), session->queue.end(),
                           [&item_id](const QueuedItem& queued) { return queued.item_id == item_id; });
    if (it == session->queue.end()) {
      throw RpcError::InvalidParams("Unknown queue item " + item_id + ".");
    }
    if (session->prompt_running) {
      // Steers the running Turn, like `mcode/session/steer`.
      if (session->prompt_stopping) throw PromptStoppingError();
      if (session->active_turn_id.empty()) {
        throw RpcError::InvalidParams(
            "Steering a queued message requires an admitted, active ACP prompt Turn for this "
            "Session.");
      }
      steer = true;
      steered_turn_id = session->active_turn_id;
      session->steering.push_back(it->content);
    } else {
      // Idle: the item starts a Turn of its own, as the reference runtime does.
      session->prompt_running = true;
      session->prompt_stopping = false;
      session->active_turn_id.clear();
      session->started_turn_id.clear();
      session->activation_error.clear();
      session->cancel.store(false);
    }
    item = *it;
    session->queue.erase(it);
  }
  SaveQueue(*session);
  NotifyExtension("mcode/session/queue_update",
                  nlohmann::json{{"sessionId", session->session_id},
                                 {"items", QueueSnapshot(*session)}});
  if (steer) {
    return nlohmann::json{{"queueItemId", item.item_id}, {"turnId", steered_turn_id}};
  }

  try {
    prompt_threads_.emplace_back(&Server::RunActivatedPrompt, this, session, item);
  } catch (...) {
    ReleasePrompt(*session);
    throw;
  }
  const std::string turn_id = WaitForActivatedTurn(session);
  return nlohmann::json{{"queueItemId", item.item_id}, {"turnId", turn_id}};
}

void Server::RunActivatedPrompt(std::shared_ptr<SessionState> session, QueuedItem item) {
  std::string failure;
  try {
    const app::RunOutcome outcome = RunOnce(session, item.content, session->session_id);
    if (outcome.status != protocol::ExecStatus::kSucceeded) failure = outcome.error.message;
  } catch (const RpcError& error) {
    failure = error.message;
  } catch (const std::exception& error) {
    failure = error.what();
  }
  bool started = false;
  {
    std::lock_guard<std::mutex> lock(session->state_mutex);
    started = !session->started_turn_id.empty();
    if (!started) {
      session->queue.insert(session->queue.begin(), item);
      session->activation_error =
          failure.empty() ? "The queued message did not start a Turn." : failure;
    }
  }
  if (!started) {
    SaveQueue(*session);
    NotifyExtension("mcode/session/queue_update",
                    nlohmann::json{{"sessionId", session->session_id},
                                   {"items", QueueSnapshot(*session)}});
  }
  ReleasePrompt(*session);
}

std::string Server::WaitForActivatedTurn(const std::shared_ptr<SessionState>& session) {
  std::unique_lock<std::mutex> lock(session->state_mutex);
  session->state_changed.wait(lock, [&session] {
    return !session->started_turn_id.empty() || !session->prompt_running;
  });
  if (!session->started_turn_id.empty()) return session->started_turn_id;
  throw RpcError::Internal(session->activation_error.empty()
                               ? "The queued message did not start a Turn."
                               : session->activation_error);
}

nlohmann::json Server::GoalGet(const nlohmann::json& params) {
  if (!options_.goals_enabled) {
    throw RpcError::InvalidParams(
        "Goal extensions are disabled by the Runtime feature configuration.");
  }
  std::shared_ptr<SessionState> session = FindSession(params);
  goal_mod::Goal goal;
  std::string error;
  if (!goals_->Get(session->session_id, goal, error)) {
    return nlohmann::json{{"goal", nullptr}};
  }
  return nlohmann::json{{"goal", GoalJson(goal)}};
}

nlohmann::json Server::GoalCreate(const nlohmann::json& params) {
  if (!options_.goals_enabled) {
    throw RpcError::InvalidParams(
        "Goal extensions are disabled by the Runtime feature configuration.");
  }
  RequireRecord(params);
  const std::string objective =
      RequireText(params.value("objective", nlohmann::json()), "objective");
  std::int64_t budget = 0;
  if (params.contains("tokenBudget") && !params["tokenBudget"].is_null()) {
    if (!params["tokenBudget"].is_number() || params["tokenBudget"].get<double>() <= 0) {
      throw RpcError::InvalidParams("tokenBudget must be null or a positive number.");
    }
    budget = static_cast<std::int64_t>(params["tokenBudget"].get<double>());
  }
  std::shared_ptr<SessionState> session = FindSession(params);
  goal_mod::Goal created;
  std::string code;
  std::string error;
  if (!goals_->Create(session->session_id, objective, budget, created, code, error)) {
    throw RpcError::InvalidParams(error);
  }
  NotifyExtension("mcode/session/goal_update",
                  nlohmann::json{{"sessionId", session->session_id},
                                 {"goal", GoalJson(created)}});
  return nlohmann::json{{"goal", GoalJson(created)}};
}

nlohmann::json Server::GoalPatch(const nlohmann::json& params) {
  if (!options_.goals_enabled) {
    throw RpcError::InvalidParams(
        "Goal extensions are disabled by the Runtime feature configuration.");
  }
  RequireRecord(params);
  const bool has_status = params.contains("status") && !params["status"].is_null();
  const bool has_objective = params.contains("objective") && !params["objective"].is_null();
  const bool has_budget = params.contains("tokenBudget");
  if (!has_status && !has_objective && !has_budget) {
    throw RpcError::InvalidParams("Goal patch must change at least one field.");
  }
  std::shared_ptr<SessionState> session = FindSession(params);
  goal_mod::Goal goal;
  std::string error;
  if (!goals_->Get(session->session_id, goal, error)) {
    throw RpcError::InvalidParams("The session has no goal.");
  }

  if (has_status) {
    const std::string status = RequireText(params["status"], "status");
    static const std::vector<std::string> kStatuses = {"active", "paused", "blocked", "complete",
                                                       "budget_limited"};
    if (std::find(kStatuses.begin(), kStatuses.end(), status) == kStatuses.end()) {
      throw RpcError::InvalidParams("status is not a supported Goal status.");
    }
    goal_mod::Status target = goal_mod::Status::kActive;
    goal_mod::ParseStatus(status, target);
    goal_mod::Action action = goal_mod::Action::kPause;
    switch (target) {
      case goal_mod::Status::kActive:
        action = goal_mod::Action::kResume;
        break;
      case goal_mod::Status::kPaused:
        action = goal_mod::Action::kPause;
        break;
      case goal_mod::Status::kBlocked:
        action = goal_mod::Action::kBlock;
        break;
      case goal_mod::Status::kComplete:
        action = goal_mod::Action::kComplete;
        break;
      case goal_mod::Status::kBudgetLimited:
        throw RpcError::InvalidParams(
            "budget_limited is set by token accounting; raise tokenBudget instead.");
      default:
        throw RpcError::InvalidParams("status is not a supported Goal status.");
    }
    std::string code;
    if (!goal_mod::Apply(goal, action, 0, code, error)) {
      throw RpcError::InvalidParams(error);
    }
  }
  if (has_objective) {
    goal.objective = RequireText(params["objective"], "objective");
  }
  if (has_budget) {
    if (params["tokenBudget"].is_null()) {
      goal.token_budget = 0;
    } else if (params["tokenBudget"].is_number() && params["tokenBudget"].get<double>() > 0) {
      goal.token_budget = static_cast<std::int64_t>(params["tokenBudget"].get<double>());
      if (goal.status == goal_mod::Status::kBudgetLimited &&
          goal.tokens_used < goal.token_budget) {
        goal.status = goal_mod::Status::kActive;
        goal.status_reason.clear();
      }
    } else {
      throw RpcError::InvalidParams("tokenBudget must be null or a positive number.");
    }
  }
  goal.updated_at = agent_runtime::NowMillis();
  goal.decision_epoch = goal.updated_at;
  if (!goals_->Put(goal, error)) {
    throw RpcError::Internal("cannot persist the goal: " + error);
  }
  NotifyExtension("mcode/session/goal_update",
                  nlohmann::json{{"sessionId", session->session_id}, {"goal", GoalJson(goal)}});
  return nlohmann::json{{"goal", GoalJson(goal)}};
}

nlohmann::json Server::GoalClear(const nlohmann::json& params) {
  if (!options_.goals_enabled) {
    throw RpcError::InvalidParams(
        "Goal extensions are disabled by the Runtime feature configuration.");
  }
  std::shared_ptr<SessionState> session = FindSession(params);
  std::string error;
  if (!goals_->Clear(session->session_id, error)) {
    throw RpcError::Internal("cannot clear the goal: " + error);
  }
  NotifyExtension("mcode/session/goal_update",
                  nlohmann::json{{"sessionId", session->session_id},
                                 {"goal", nullptr},
                                 {"goalId", nullptr}});
  return nlohmann::json{{"cleared", true}};
}

nlohmann::json Server::SideQuestion(const nlohmann::json& params) {
  RequireRecord(params);
  RequireText(params.value("sessionId", nlohmann::json()), "sessionId");
  nlohmann::json question_value = params.value("question", nlohmann::json());
  if (!question_value.is_string() || shared::Trim(question_value.get<std::string>()).empty()) {
    question_value = params.value("text", nlohmann::json());
  }
  const std::string question = RequireText(question_value, "question");

  std::shared_ptr<SessionState> parent = FindSession(params);
  protocol::SessionMetadata parent_metadata;
  std::string error;
  if (!store_.Load(parent->session_id, parent_metadata, error)) {
    throw RpcError::ResourceNotFound("Session " + parent->session_id + " was not found.");
  }
  error.clear();
  std::vector<agent_runtime::Message> history = store_.LoadLedger(parent_metadata, error);
  if (!error.empty()) {
    throw RpcError::Internal("cannot load Session history for side question: " + error);
  }
  const bool has_reply =
      std::any_of(history.begin(), history.end(), [](const agent_runtime::Message& message) {
        const auto* assistant = std::get_if<agent_runtime::AssistantMessage>(&message);
        return assistant != nullptr && !agent_runtime::TextOf(*assistant).empty();
      });
  if (!has_reply) {
    throw RpcError::InvalidParams("This Session has no settled reply to branch from yet.");
  }

  protocol::SessionMetadata side = parent_metadata;
  side.session_id = shared::NewUuid();
  side.kind = protocol::SessionKind::kPeek;
  side.type = protocol::SessionTypeView::kBranch;
  side.parent_session_id = parent->session_id;
  side.title = "BTW";
  side.status = protocol::SessionStatusView::kStarted;
  side.created_at_ms = agent_runtime::NowMillis();
  side.updated_at_ms = side.created_at_ms;
  if (!store_.Create(side, error)) {
    throw RpcError::Internal("cannot create the side Session: " + error);
  }
  if (!store_.AppendLedger(side, history, error)) {
    throw RpcError::Internal("cannot seed the side Session: " + error);
  }

  std::shared_ptr<SessionState> session = SessionStateFor(side);
  session->mcp_servers = parent->mcp_servers;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_[side.session_id] = session;
  }
  const app::RunOutcome outcome = RunOnce(session, question, side.session_id);
  if (outcome.status != protocol::ExecStatus::kSucceeded) {
    throw RpcError::Internal(outcome.error.message.empty() ? "The side question failed."
                                                           : outcome.error.message);
  }
  return nlohmann::json{{"answer", outcome.answer}};
}

// --- delegated agents (packages/tui/src/acp/extensions.ts) -------------------

namespace {

// The reportable status of a Session that only exists on disk, derived from the
// four stored states the reference's Session DTO carries.
agent_modules::subagent::AgentStatus StoredDelegationStatus(
    protocol::SessionStatusView status) {
  using agent_modules::subagent::AgentStatus;
  switch (status) {
    case protocol::SessionStatusView::kIdle:
      return AgentStatus::kCompleted;
    case protocol::SessionStatusView::kStarted:
      return AgentStatus::kRunning;
    case protocol::SessionStatusView::kError:
      return AgentStatus::kFailed;
    case protocol::SessionStatusView::kAbort:
      return AgentStatus::kStopped;
  }
  return AgentStatus::kUnknown;
}

}  // namespace

namespace {

// "provider/model", with the "#variant" suffix when the reference has one (the form
// ParseModelReference reads back).
std::string ReferenceText(const agent_runtime::ModelReference& reference) {
  std::string text = reference.provider_id + "/" + reference.model_id;
  if (!reference.variant.empty()) text += "#" + reference.variant;
  return text;
}

// Total tokens of one Turn: the provider's total when it reported one, else the sum of the
// fresh and cached counts.
std::int64_t TotalTokensOf(const agent_runtime::Usage& usage) {
  if (usage.total_tokens > 0) return usage.total_tokens;
  return usage.input + usage.output + usage.cache_read + usage.cache_write;
}

}  // namespace

void Server::StartDelegation() {
  agent_modules::subagent::Runner runner;
  runner.create_session = [this](const std::string& parent_session_id, const std::string& title,
                                 const std::string& agent_name, std::string& error) {
    return CreateDelegatedSession(parent_session_id, title, agent_name, error);
  };
  runner.run = [this](const agent_modules::subagent::ChildSpec& spec) {
    return RunDelegatedTurn(spec);
  };
  runner.cancel = [this](const std::string& session_id) {
    std::shared_ptr<SessionState> session;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = sessions_.find(session_id);
      if (it != sessions_.end()) session = it->second;
    }
    if (!session) return false;
    {
      std::lock_guard<std::mutex> lock(session->state_mutex);
      if (session->prompt_running) session->prompt_stopping = true;
    }
    session->cancel.store(true);
    return true;
  };
  runner.live_status = [this](const std::string& session_id) {
    return LiveDelegationStatus(session_id);
  };
  delegation_ = std::make_unique<agent_modules::subagent::DelegationRuntime>(std::move(runner));
  delegation_->SetObserver(
      [this](const std::string& root_session_id) { NotifyDelegationUpdate(root_session_id); });
}

agent_modules::bunny::AssignmentStore::CreateSessionFn Server::AssignmentSessionFactory() {
  return [this](const std::string& parent_session_id, const std::string& title,
                std::string& error) -> std::string {
    // FindSession throws for a parent that is not attached; the store only sees an empty id.
    try {
      return CreateDelegatedSession(parent_session_id, title, "", error);
    } catch (const RpcError& failure) {
      error = failure.message;
    } catch (const std::exception& failure) {
      error = failure.what();
    }
    return "";
  };
}

std::string Server::CreateDelegatedSession(const std::string& parent_session_id,
                                          const std::string& title,
                                          const std::string& agent_name, std::string& error) {
  std::shared_ptr<SessionState> parent = FindSession(nlohmann::json{{"sessionId", parent_session_id}});
  protocol::SessionMetadata parent_metadata;
  if (!store_.Load(parent_session_id, parent_metadata, error)) return "";

  protocol::SessionMetadata child = parent_metadata;
  child.session_id = shared::NewUuid();
  child.kind = protocol::SessionKind::kTask;
  child.type = protocol::SessionTypeView::kBranch;
  child.parent_session_id = parent_session_id;
  child.title = title;
  child.agent_name = agent_name.empty() ? parent_metadata.agent_name : agent_name;
  // The child's own model source and role are set when its Turn is about to run.
  child.model_source.clear();
  child.subagent_role.clear();
  child.status = protocol::SessionStatusView::kStarted;
  child.activity = protocol::SessionActivityState::kRunning;
  child.created_at_ms = agent_runtime::NowMillis();
  child.updated_at_ms = child.created_at_ms;
  if (!store_.Create(child, error)) return "";

  std::shared_ptr<SessionState> session = SessionStateFor(child);
  // The child runs with the delegation that owns it, not with this process's defaults.
  session->permission = parent->permission;
  session->model = parent->model;
  session->effort = parent->effort;
  session->cwd = parent->cwd;
  session->prompt_mode = parent->prompt_mode;
  session->context_mode = parent->context_mode;
  session->mcp_servers = parent->mcp_servers;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_[child.session_id] = session;
  }
  // Admitted before the run starts, so the member reads as running from the
  // moment it exists and a message can join its Turn.
  AdmitPrompt(*session);
  return child.session_id;
}

agent_modules::subagent::ChildOutcome Server::RunDelegatedTurn(
    const agent_modules::subagent::ChildSpec& spec) {
  agent_modules::subagent::ChildOutcome outcome;
  std::shared_ptr<SessionState> session;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(spec.session_id);
    if (it != sessions_.end()) session = it->second;
  }
  if (!session) {
    outcome.status = agent_modules::subagent::AgentStatus::kFailed;
    outcome.error_message = "the delegated Session is not attached.";
    return outcome;
  }
  app::RunOutcome run;
  try {
    ApplyChildModel(spec, *session);
    run = RunOnce(session, spec.prompt, spec.session_id);
  } catch (const RpcError& error) {
    run.status = protocol::ExecStatus::kFailed;
    run.error.message = error.message;
  } catch (const std::exception& error) {
    run.status = protocol::ExecStatus::kFailed;
    run.error.message = error.what();
  }
  ReleasePrompt(*session);
  outcome.final_text = run.answer;
  switch (run.status) {
    case protocol::ExecStatus::kSucceeded:
      outcome.status = agent_modules::subagent::AgentStatus::kCompleted;
      break;
    case protocol::ExecStatus::kCancelled:
      outcome.status = agent_modules::subagent::AgentStatus::kStopped;
      break;
    default:
      outcome.status = agent_modules::subagent::AgentStatus::kFailed;
      outcome.error_message = run.error.message;
      break;
  }
  return outcome;
}

void Server::ApplyChildModel(const agent_modules::subagent::ChildSpec& spec,
                             SessionState& child) {
  std::string parent_model;
  bool parent_attached = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(spec.parent_session_id);
    if (it != sessions_.end()) {
      parent_attached = true;
      parent_model = it->second->model;
    }
  }
  // An assigner this process has not attached (a queued task that starts after a restart) keeps
  // its model on disk.
  if (!parent_attached) {
    protocol::SessionMetadata parent;
    std::string error;
    if (store_.Load(spec.parent_session_id, parent, error) && !parent.model.model_id.empty()) {
      agent_runtime::ModelReference reference;
      reference.provider_id = parent.model.provider_id;
      reference.model_id = parent.model.model_id;
      reference.variant = parent.model.variant;
      parent_model = ReferenceText(reference);
    }
  }
  // The parent Turn runs the Runtime default when the parent names no model.
  if (parent_model.empty()) parent_model = ReferenceText(DefaultReference(config_));

  const std::string role = agent_modules::subagent::RoleOf(spec.agent_name);
  const agent_modules::subagent::ChildModelChoice choice =
      agent_modules::subagent::ChooseChildModel(role, spec.requested_model,
                                                config_.subagent_model, parent_model);
  // A model other than the parent's does not carry the parent's effort: it runs that
  // model's own default. Naming the parent's model keeps the effort.
  if (choice.model != parent_model) child.effort.clear();
  child.model = choice.model;

  std::string error;
  protocol::SessionMetadata metadata;
  if (!store_.Load(spec.session_id, metadata, error)) return;
  agent_runtime::ModelReference reference;
  if (agent_runtime::ParseModelReference(choice.model, reference, error)) {
    metadata.model = protocol::ModelIdentity{reference.provider_id, reference.model_id,
                                             reference.variant};
  }
  metadata.model_source = agent_modules::subagent::ModelSourceName(choice.source);
  metadata.subagent_role = role;
  store_.SaveMetadata(metadata, error);
}

agent_modules::subagent::DelegationTokens Server::DelegationTokensOf(
    const std::string& root_session_id) const {
  std::vector<std::string> session_ids{root_session_id};
  std::string error;
  for (const agent_modules::subagent::Member& member :
       DelegationMembers(root_session_id, error)) {
    session_ids.push_back(member.session_id);
  }
  std::vector<agent_modules::subagent::TokenUsageRecord> records;
  for (const std::string& session_id : session_ids) {
    protocol::SessionMetadata metadata;
    if (!store_.Load(session_id, metadata, error)) continue;
    std::vector<app::TurnUsageRecord> turns;
    if (!store_.LoadUsage(metadata, turns, error)) continue;
    for (const app::TurnUsageRecord& turn : turns) {
      records.push_back({turn.role, TotalTokensOf(turn.usage)});
    }
  }
  return agent_modules::subagent::SummarizeDelegationTokens(records);
}

std::optional<agent_modules::subagent::AgentStatus> Server::LiveDelegationStatus(
    const std::string& session_id) const {
  std::shared_ptr<SessionState> session;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(session_id);
    if (it != sessions_.end()) session = it->second;
  }
  // A Session this process is not driving has no live status: the runtime's
  // recorded outcome is then the whole truth.
  if (!session) return std::nullopt;
  const int pending = session->pending_permissions.load();
  {
    std::lock_guard<std::mutex> lock(session->state_mutex);
    if (!session->prompt_running) return std::nullopt;
  }
  return pending > 0 ? agent_modules::subagent::AgentStatus::kWaiting
                     : agent_modules::subagent::AgentStatus::kRunning;
}

std::vector<agent_modules::subagent::Member> Server::DelegationMembers(
    const std::string& root_session_id, std::string& error) const {
  using agent_modules::subagent::Member;
  std::vector<Member> members;
  std::set<std::string> seen;
  if (delegation_) {
    for (Member member : delegation_->MembersUnder(root_session_id)) {
      if (const auto status = LiveDelegationStatus(member.session_id)) {
        member.status = *status;
      }
      // A blocked child is idle at the Runtime; the pending approval is what
      // tells it apart from a finished one, and it is the only waiting reason
      // this host can observe.
      member.waiting_reason =
          member.status == agent_modules::subagent::AgentStatus::kWaiting
              ? agent_modules::subagent::WaitingReason::kPermission
              : agent_modules::subagent::WaitingReason::kNone;
      seen.insert(member.session_id);
      members.push_back(std::move(member));
    }
  }
  // Members that only exist on disk (an earlier process spawned them) stay
  // visible, as the reference lists every Session of the tree.
  for (const protocol::SessionMetadata& metadata : store_.List(0, error)) {
    if (metadata.session_id == root_session_id) continue;
    if (metadata.parent_session_id.empty()) continue;
    if (metadata.kind == protocol::SessionKind::kPeek) continue;
    if (RootSessionId(metadata.session_id) != root_session_id) continue;
    if (seen.find(metadata.session_id) != seen.end()) continue;
    Member member;
    member.session_id = metadata.session_id;
    member.parent_session_id = metadata.parent_session_id;
    member.agent_name = metadata.agent_name;
    member.task = metadata.title;
    member.created_at_ms = metadata.created_at_ms;
    member.updated_at_ms = metadata.updated_at_ms;
    if (const auto status = LiveDelegationStatus(metadata.session_id)) {
      member.status = *status;
      if (*status == agent_modules::subagent::AgentStatus::kWaiting) {
        member.waiting_reason = agent_modules::subagent::WaitingReason::kPermission;
      }
    } else {
      member.status = StoredDelegationStatus(metadata.status);
    }
    seen.insert(metadata.session_id);
    members.push_back(std::move(member));
  }
  std::sort(members.begin(), members.end(), [](const Member& left, const Member& right) {
    if (left.created_at_ms != right.created_at_ms) return left.created_at_ms < right.created_at_ms;
    return left.session_id < right.session_id;
  });
  return members;
}

nlohmann::json Server::DelegationSnapshot(const std::string& root_session_id) const {
  std::string error;
  nlohmann::json members = nlohmann::json::array();
  for (const agent_modules::subagent::Member& member : DelegationMembers(root_session_id, error)) {
    members.push_back(agent_modules::subagent::MemberJson(member));
  }
  const agent_modules::subagent::DelegationTokens tokens = DelegationTokensOf(root_session_id);
  return nlohmann::json{
      {"schemaVersion", 1},
      {"rootSessionId", root_session_id},
      {"members", members},
      {"tokens",
       nlohmann::json{{"coordinatorTokens", tokens.coordinator_tokens},
                      {"workerTokens", tokens.worker_tokens},
                      {"workerShare", tokens.worker_share}}}};
}

std::string Server::RequireDelegatedAgent(const std::string& session_id,
                                          const std::string& target_session_id) {
  const std::string root_session_id = RootSessionId(session_id);
  std::string error;
  for (const agent_modules::subagent::Member& member : DelegationMembers(root_session_id, error)) {
    if (member.session_id == target_session_id) return root_session_id;
  }
  throw RpcError::InvalidParams("targetSessionId " + target_session_id +
                                " is not a delegated agent of root Session " + root_session_id +
                                ".");
}

void Server::NotifyDelegationUpdate(const std::string& root_session_id) {
  if (!extension_notifications_) return;
  std::vector<std::string> attached;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : sessions_) attached.push_back(entry.first);
  }
  // Every attached Session of the tree hears about a change of its members.
  for (const std::string& session_id : attached) {
    if (RootSessionId(session_id) != root_session_id) continue;
    NotifyExtension("mcode/session/delegation_update",
                    nlohmann::json{{"sessionId", session_id},
                                   {"snapshot", DelegationSnapshot(root_session_id)}});
  }
}

nlohmann::json Server::DelegationGet(const nlohmann::json& params) {
  RequireRecord(params);
  RejectUnknownKeys(params, {"sessionId"});
  RequireText(params.value("sessionId", nlohmann::json()), "sessionId");
  // No pending-Session branch: the reference answers an empty snapshot for a
  // Session that was reserved but never written, and this host has no such
  // window. `session/new` writes the Session before it answers (SessionNew ->
  // store_.Create at server.cc:488), `session/fork` copies the ledger before it
  // answers (SessionFork), and `mcode/session/btw` creates its child before it
  // answers (SideQuestion). FindSession therefore either finds the posted
  // Session or throws resourceNotFound.
  std::shared_ptr<SessionState> session = FindSession(params);
  const std::string root = RootSessionId(session->session_id);
  return nlohmann::json{{"snapshot", DelegationSnapshot(root)}};
}

nlohmann::json Server::DelegationStop(const nlohmann::json& params) {
  RequireRecord(params);
  RejectUnknownKeys(params, {"sessionId", "targetSessionId"});
  RequireText(params.value("sessionId", nlohmann::json()), "sessionId");
  std::shared_ptr<SessionState> session = FindSession(params);
  std::optional<std::string> target;
  std::string root;
  if (params.contains("targetSessionId") && !params["targetSessionId"].is_null()) {
    const std::string wanted = RequireText(params["targetSessionId"], "targetSessionId");
    root = RequireDelegatedAgent(session->session_id, wanted);
    target = wanted;
  } else {
    root = RootSessionId(session->session_id);
  }
  const agent_modules::subagent::StopReceipt receipt =
      delegation_ ? delegation_->Stop(root, target)
                  : agent_modules::subagent::StopReceipt{root, target, false, {}, {}, {}};
  return nlohmann::json{{"receipt", agent_modules::subagent::ReceiptJson(receipt)}};
}

nlohmann::json Server::DelegationMessage(const nlohmann::json& params) {
  RequireRecord(params);
  RejectUnknownKeys(params, {"sessionId", "targetSessionId", "text", "clientRequestId"});
  RequireText(params.value("sessionId", nlohmann::json()), "sessionId");
  const std::string target =
      RequireText(params.value("targetSessionId", nlohmann::json()), "targetSessionId");
  const std::string text = RequireMessageText(params.value("text", nlohmann::json()), "text");
  std::shared_ptr<SessionState> session = FindSession(params);
  RequireDelegatedAgent(session->session_id, target);

  auto no_running_turn = [] {
    return RpcError::InvalidParams(
        "The delegated agent has no running Turn to receive this message.");
  };
  // Like `mcode/session/steer`: join the running Turn only. Starting a Turn here
  // would bypass the delegation that owns the agent, so its parent would never
  // get the answer.
  std::shared_ptr<SessionState> child = FindSession(nlohmann::json{{"sessionId", target}});
  std::string turn_id;
  {
    std::lock_guard<std::mutex> lock(child->state_mutex);
    if (!child->prompt_running || child->prompt_stopping || child->active_turn_id.empty()) {
      throw no_running_turn();
    }
    turn_id = child->active_turn_id;
    child->steering.push_back(text);
  }
  return nlohmann::json{
      {"targetSessionId", target}, {"turnId", turn_id}, {"mode", "steered"}};
}

nlohmann::json Server::DelegationTranscript(const nlohmann::json& params) {
  RequireRecord(params);
  RejectUnknownKeys(params, {"sessionId", "targetSessionId", "limit", "before"});
  RequireText(params.value("sessionId", nlohmann::json()), "sessionId");
  const std::string target =
      RequireText(params.value("targetSessionId", nlohmann::json()), "targetSessionId");
  std::size_t limit = 50;  // DELEGATION_TRANSCRIPT_DEFAULT_LIMIT
  if (params.contains("limit") && !params["limit"].is_null()) {
    if (!params["limit"].is_number_integer() || params["limit"].get<int>() <= 0 ||
        params["limit"].get<int>() > 100) {
      throw RpcError::InvalidParams("limit must be an integer from 1 to 100.");
    }
    limit = static_cast<std::size_t>(params["limit"].get<int>());
  }
  std::string before;
  if (params.contains("before") && !params["before"].is_null()) {
    before = RequireText(params["before"], "before");
  }
  std::shared_ptr<SessionState> session = FindSession(params);
  RequireDelegatedAgent(session->session_id, target);

  // Turn-local reminders are runtime input, not conversation history. The
  // ledger ids stay with the records so the page cursor names a message.
  std::vector<std::string> ids;
  std::vector<agent_runtime::Message> history;
  protocol::SessionMetadata metadata;
  std::string error;
  if (!store_.Load(target, metadata, error)) {
    throw RpcError::ResourceNotFound("Delegated Session " + target + " was not found.");
  }
  error.clear();
  std::vector<app::LedgerEntry> entries = store_.LoadLedgerEntries(metadata, error);
  if (!error.empty()) {
    throw RpcError::Internal("cannot load delegated Session history: " + error);
  }
  for (app::LedgerEntry& entry : entries) {
    if (const auto* user = std::get_if<agent_runtime::UserMessage>(&entry.message)) {
      if (user->text.rfind("<system-reminder>", 0) == 0) continue;
    }
    ids.push_back(entry.id);
    history.push_back(std::move(entry.message));
  }
  const agent_modules::subagent::EntryWindow window =
      agent_modules::subagent::SliceEntries(ids, limit, before);

  // The projection of a stored message, as `projectTuiAcpHistoryMessage` maps
  // the reference's messages: text becomes chunks carrying their message id,
  // tool calls keep their ids.
  std::map<std::string, std::string> tool_ids;
  for (std::size_t index = 0; index < history.size(); ++index) {
    const auto* assistant = std::get_if<agent_runtime::AssistantMessage>(&history[index]);
    if (assistant == nullptr) continue;
    for (const agent_runtime::ContentBlock& block : assistant->content) {
      if (const auto* call = std::get_if<agent_runtime::ToolCallBlock>(&block)) {
        tool_ids[call->id] = "t" + std::to_string(index) + ":" + call->id;
      }
    }
  }
  nlohmann::json updates = nlohmann::json::array();
  for (std::size_t index = window.first; index < window.last; ++index) {
    const std::string& message_id = ids[index];
    const agent_runtime::Message& message = history[index];
    if (const auto* user = std::get_if<agent_runtime::UserMessage>(&message)) {
      updates.push_back(nlohmann::json{{"sessionUpdate", "user_message_chunk"},
                                       {"messageId", message_id},
                                       {"content", TextContent(user->text)}});
      continue;
    }
    if (const auto* assistant = std::get_if<agent_runtime::AssistantMessage>(&message)) {
      for (const agent_runtime::ContentBlock& block : assistant->content) {
        if (const auto* text = std::get_if<agent_runtime::TextBlock>(&block)) {
          if (text->text.empty()) continue;
          nlohmann::json update = MessageChunk(text->text);
          update["messageId"] = message_id;
          updates.push_back(std::move(update));
          continue;
        }
        if (const auto* call = std::get_if<agent_runtime::ToolCallBlock>(&block)) {
          const auto id = tool_ids.find(call->id);
          updates.push_back(ToolCallStart(id == tool_ids.end() ? call->id : id->second, call->name,
                                          call->arguments));
        }
      }
      continue;
    }
    if (const auto* result = std::get_if<agent_runtime::ToolResultMessage>(&message)) {
      const auto id = tool_ids.find(result->tool_call_id);
      updates.push_back(ToolCallUpdate(
          id == tool_ids.end() ? result->tool_call_id : id->second, result->tool_name,
          result->text, result->is_error));
    }
  }

  nlohmann::json body{{"targetSessionId", target},
                      {"updates", updates},
                      {"hasMore", window.has_more}};
  if (!window.next_cursor.empty()) body["nextCursor"] = window.next_cursor;
  return body;
}

nlohmann::json Server::AssignmentDispatch(const nlohmann::json& params) {
  RequireRecord(params);
  RejectUnknownKeys(params, {"sessionId", "goal", "doneWhen", "reportBack", "spaceId"});
  const std::string session_id =
      RequireText(params.value("sessionId", nlohmann::json()), "sessionId");
  const std::string goal = RequireText(params.value("goal", nlohmann::json()), "goal");

  std::vector<std::string> done_when;
  if (params.contains("doneWhen") && !params["doneWhen"].is_null()) {
    if (!params["doneWhen"].is_array()) {
      throw RpcError::InvalidParams("doneWhen must be an array of strings.");
    }
    for (const nlohmann::json& item : params["doneWhen"]) {
      done_when.push_back(RequireText(item, "doneWhen entries"));
    }
  }
  bool report_back = true;
  if (params.contains("reportBack") && !params["reportBack"].is_null()) {
    if (!params["reportBack"].is_boolean()) {
      throw RpcError::InvalidParams("reportBack must be a boolean.");
    }
    report_back = params["reportBack"].get<bool>();
  }
  std::string space_id;
  if (params.contains("spaceId") && !params["spaceId"].is_null()) {
    if (!params["spaceId"].is_string()) throw RpcError::InvalidParams("spaceId must be a string.");
    space_id = shared::Trim(params["spaceId"].get<std::string>());
  }

  // Checked here rather than left to the factory: an unknown assigner must fail as not found and
  // must not create the assignments directory.
  protocol::SessionMetadata assigner;
  std::string load_error;
  if (!store_.Load(session_id, assigner, load_error)) {
    throw RpcError::ResourceNotFound("Session " + session_id + " was not found.");
  }

  agent_modules::bunny::AssignmentRecord record;
  shared::Error failure;
  // The record and the place are read by the queue under its mutex, right after the admission pass:
  // running when the task got a slot (its run has already started on another thread), else queued
  // with its 1-based place. The RPC does not wait for the run.
  int queue_position = -1;
  if (!assignments_->Dispatch(session_id, goal, done_when, space_id, record, failure, report_back,
                              &queue_position)) {
    if (failure.code == "INVALID_ARGUMENT") throw RpcError::InvalidParams(failure.message);
    if (failure.code == "TASK_SPAWN_FAILED") {
      throw RpcError::Internal("TASK_SPAWN_FAILED: " + failure.message);
    }
    throw RpcError::Internal("cannot dispatch the assignment: " + failure.message);
  }
  nlohmann::json result{{"assignmentId", record.assignment_id},
                        {"sessionId", record.session_id},
                        {"state", agent_modules::bunny::AssignmentStateName(record.state)}};
  if (queue_position > 0) result["queuePosition"] = queue_position;
  return result;
}

nlohmann::json Server::AssignmentList(const nlohmann::json& params) {
  RequireRecord(params);
  RejectUnknownKeys(params, {"sessionId"});
  const std::string session_id =
      RequireText(params.value("sessionId", nlohmann::json()), "sessionId");

  std::vector<agent_modules::bunny::AssignmentRecord> records;
  shared::Error failure;
  if (!assignment_store_->ListByAssigner(session_id, records, failure)) {
    throw RpcError::Internal("cannot list assignments: " + failure.message);
  }
  nlohmann::json assignments = nlohmann::json::array();
  for (const agent_modules::bunny::AssignmentRecord& record : records) {
    assignments.push_back(nlohmann::json{
        {"assignmentId", record.assignment_id},
        {"sessionId", record.session_id},
        {"spaceId", record.space_id},
        {"goal", record.goal},
        {"doneWhen", record.done_when},
        {"reportBack", record.report_back},
        {"state", agent_modules::bunny::AssignmentStateName(record.state)},
        {"createdAt", record.created_at},
        {"updatedAt", record.updated_at},
    });
  }
  return nlohmann::json{{"assignments", assignments}};
}

namespace {

// The role an assigned task's Turn runs as. A task is the execution layer, so the role is the one
// config `subagentModel` applies to (ChooseChildModel); the task names no model of its own.
constexpr const char* kAssignmentRole = "worker";

// The prompt of an assignment's Turn: its goal, then the criteria for "done" when it has any.
std::string AssignmentPrompt(const agent_modules::bunny::AssignmentRecord& record) {
  std::string prompt = record.goal;
  if (!record.done_when.empty()) {
    prompt += "\n\nDone when:";
    for (const std::string& criterion : record.done_when) prompt += "\n- " + criterion;
  }
  return prompt;
}

}  // namespace

void Server::StartAssignmentRun(const agent_modules::bunny::AssignmentRecord& started) {
  std::lock_guard<std::mutex> lock(runs_mutex_);
  if (!runs_enabled_) {
    deferred_runs_.push_back(started);
    return;
  }
  run_threads_.emplace_back(&Server::RunAssignment, this, started);
}

void Server::EnableAssignmentRuns() {
  {
    std::lock_guard<std::mutex> lock(runs_mutex_);
    runs_enabled_ = true;
    for (const agent_modules::bunny::AssignmentRecord& record : deferred_runs_) {
      run_threads_.emplace_back(&Server::RunAssignment, this, record);
    }
    deferred_runs_.clear();
  }
  // Retries the reports still awaiting from an earlier process.
  assignment_reports_->Flush();
}

void Server::RunAssignment(agent_modules::bunny::AssignmentRecord record) {
  agent_modules::subagent::ChildSpec spec;
  spec.session_id = record.session_id;
  spec.parent_session_id = record.assigner_session_id;
  spec.description = record.goal;
  spec.prompt = AssignmentPrompt(record);
  // ApplyChildModel picks the Turn's model from this role: subagentModel, else the assigner's model.
  spec.agent_name = kAssignmentRole;

  // A permission request this Turn makes moves the task to waiting_approval
  // (PermissionPendingChanged). Registered before the Turn can ask, removed once it has returned.
  {
    std::lock_guard<std::mutex> lock(permission_mutex_);
    assignment_run_sessions_[record.session_id] = record.assignment_id;
  }

  agent_modules::subagent::ChildOutcome outcome;
  try {
    // A task Session this process has not attached (a queued task that starts after a restart) is
    // loaded from disk first. A Session that is on no disk fails the run.
    FindSession(nlohmann::json{{"sessionId", record.session_id}});
    outcome = RunDelegatedTurn(spec);
  } catch (const RpcError& failure) {
    outcome.status = agent_modules::subagent::AgentStatus::kFailed;
    outcome.error_message = failure.message;
  } catch (const std::exception& failure) {
    outcome.status = agent_modules::subagent::AgentStatus::kFailed;
    outcome.error_message = failure.what();
  }
  {
    std::lock_guard<std::mutex> lock(permission_mutex_);
    assignment_run_sessions_.erase(record.session_id);
  }

  // FinishRun frees the slot and starts the next queued task, if any. It retries a failed write
  // under the retry policy, off the RPC thread; a write that still fails is warned about there, and
  // the task stays running on disk until a restart marks it interrupted.
  const agent_modules::bunny::AssignmentState final_state =
      outcome.status == agent_modules::subagent::AgentStatus::kCompleted
          ? agent_modules::bunny::AssignmentState::kCompleted
          : agent_modules::bunny::AssignmentState::kFailed;
  agent_modules::bunny::AssignmentRecord finished;
  shared::Error failure;
  if (!assignments_->FinishRun(record.assignment_id, final_state, finished, failure)) return;

  // The report is added once per assignment_id, so a retry does not deliver it twice. A report that
  // still cannot be added is warned about by the service.
  shared::Error report_failure;
  assignment_reports_->OnAssignmentFinishedWithRetry(record.assignment_id, outcome.final_text,
                                                     report_failure);
}

void Server::JoinAssignmentRuns() {
  for (;;) {
    std::vector<std::thread> threads;
    {
      std::lock_guard<std::mutex> lock(runs_mutex_);
      threads.swap(run_threads_);
    }
    // A run that finishes may start the next queued task, which adds to run_threads_; the loop
    // picks those up.
    if (threads.empty()) return;
    for (std::thread& run : threads) run.join();
  }
}

bool Server::DeliverAssignmentReport(const std::string& assigner_session_id,
                                     const std::string& combined_text) {
  protocol::SessionMetadata metadata;
  std::string error;
  if (!store_.Load(assigner_session_id, metadata, error)) return false;
  agent_runtime::UserMessage report;
  report.text = combined_text;
  report.timestamp_ms = agent_runtime::NowMillis();
  return store_.AppendLedger(metadata, {agent_runtime::Message(report)}, error);
}

std::shared_ptr<Server::SessionState> Server::FindSession(const nlohmann::json& params) {
  const std::string session_id =
      params.is_object() ? params.value("sessionId", std::string()) : std::string();
  if (session_id.empty()) throw RpcError::InvalidParams("sessionId is required.");
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(session_id);
    if (it != sessions_.end()) return it->second;
  }
  protocol::SessionMetadata metadata;
  std::string error;
  if (!store_.Load(session_id, metadata, error)) {
    throw RpcError::ResourceNotFound("Session " + session_id + " is not attached.");
  }
  std::shared_ptr<SessionState> session = SessionStateFor(metadata);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_[session_id] = session;
  }
  return session;
}

std::shared_ptr<Server::SessionState> Server::SessionStateFor(
    const protocol::SessionMetadata& metadata) {
  auto session = std::make_shared<SessionState>();
  session->session_id = metadata.session_id;
  session->cwd = metadata.workspace_dir;
  session->permission = config_.permission;
  session->context_mode = metadata.context_mode;
  session->prompt_mode = metadata.prompt_mode;
  session->plan_mode = metadata.interaction_mode == protocol::SessionInteractionModeView::kPlan;
  if (!metadata.model.model_id.empty()) {
    session->model = metadata.model.provider_id + "/" + metadata.model.model_id;
    if (!metadata.model.variant.empty()) session->model += "#" + metadata.model.variant;
  }
  LoadQueue(*session);
  return session;
}

nlohmann::json Server::ModesState(const SessionState& session) const {
  // Reference: `planEntryEnabled || interactionMode === 'plan'` decides whether
  // the Plan mode is listed. The headless host never enables it.
  (void)session;
  return nlohmann::json{
      {"currentModeId", kModeDefault},
      {"availableModes",
       nlohmann::json::array(
           {nlohmann::json{{"id", kModeDefault},
                           {"name", "Default"},
                           {"description",
                            "Work normally with the configured tools and permission policy."}}})}};
}

nlohmann::json Server::ModelsState(const SessionState& session) const {
  nlohmann::json available = nlohmann::json::array();
  for (const config::ModelSpec& spec : config::DefaultModels()) {
    available.push_back(nlohmann::json{{"modelId", spec.provider_id + "/" + spec.model_id},
                                       {"name", spec.display_name}});
  }
  std::string current = session.model;
  if (current.empty()) {
    const agent_runtime::ModelReference reference = DefaultReference(config_);
    current = reference.provider_id + "/" + reference.model_id;
  }
  return nlohmann::json{{"currentModelId", current}, {"availableModels", available}};
}

nlohmann::json Server::ConfigOptions(const SessionState& session) const {
  return nlohmann::json::array(
      {nlohmann::json{{"type", "select"},
                      {"id", "permission-mode"},
                      {"name", "Permission mode"},
                      {"description",
                       "Controls how MiniMax Code handles tool permission requests in this "
                       "process."},
                      {"category", "_permission"},
                      {"currentValue", protocol::PermissionModeName(session.permission)},
                      {"options",
                       nlohmann::json::array(
                           {nlohmann::json{{"value", "smart"}, {"name", "Smart"}},
                            nlohmann::json{{"value", "full"}, {"name", "Full access"}},
                            nlohmann::json{{"value", "off"}, {"name", "Off"}}})}},
       nlohmann::json{{"type", "select"},
                      {"id", "model"},
                      {"name", "Model"},
                      {"description", "Selects the model used by subsequent turns in this Session."},
                      {"category", "model"},
                      {"currentValue", ModelsState(session)["currentModelId"]},
                      {"options", ModelsState(session)["availableModels"]}}});
}

nlohmann::json Server::ControlState(const SessionState& session) {
  return nlohmann::json{{"sessionId", session.session_id},
                        {"modes", ModesState(session)},
                        {"models", ModelsState(session)},
                        {"configOptions", ConfigOptions(session)}};
}

nlohmann::json Server::GoalJson(const goal_mod::Goal& goal) const {
  return nlohmann::json{{"goalId", goal.goal_id},
                        {"sessionId", goal.session_id},
                        {"objective", goal.objective},
                        {"status", goal_mod::StatusName(goal.status)},
                        {"statusReason", goal.status_reason},
                        {"tokenBudget",
                         goal.token_budget > 0 ? nlohmann::json(goal.token_budget)
                                               : nlohmann::json(nullptr)},
                        {"tokensUsed", goal.tokens_used},
                        {"verification", goal.verification},
                        {"createdAt", goal.created_at},
                        {"updatedAt", goal.updated_at},
                        {"decisionEpoch", goal.decision_epoch}};
}

nlohmann::json Server::QueuedJson(const QueuedItem& item) const {
  return nlohmann::json{{"itemId", item.item_id},
                        {"sessionId", item.session_id},
                        {"status", item.status},
                        {"source", "api"},
                        {"content", item.content},
                        {"createdAt", item.created_at}};
}

fs::path Server::QueueFile(const std::string& session_id) const {
  return store_.paths().root.parent_path() / "acp" / "queues" / (session_id + ".json");
}

void Server::LoadQueue(SessionState& session) const {
  std::ifstream in(QueueFile(session.session_id));
  if (!in) return;
  nlohmann::json document = nlohmann::json::parse(in, nullptr, false);
  if (document.is_discarded() || !document.is_array()) return;
  std::lock_guard<std::mutex> lock(session.state_mutex);
  for (const nlohmann::json& value : document) {
    if (!value.is_object()) continue;
    QueuedItem item;
    item.item_id = value.value("itemId", std::string());
    item.session_id = session.session_id;
    item.status = value.value("status", std::string("queued"));
    item.content = value.value("content", std::string());
    item.created_at = value.value("createdAt", std::int64_t{0});
    if (item.item_id.empty()) continue;
    session.queue.push_back(std::move(item));
  }
}

bool Server::SaveQueue(const SessionState& session) const {
  nlohmann::json document = nlohmann::json::array();
  {
    std::lock_guard<std::mutex> lock(session.state_mutex);
    for (const QueuedItem& item : session.queue) {
      document.push_back(nlohmann::json{{"itemId", item.item_id},
                                        {"status", item.status},
                                        {"content", item.content},
                                        {"createdAt", item.created_at}});
    }
  }
  const fs::path path = QueueFile(session.session_id);
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  std::string error;
  return shared::WriteFileAtomic(path, document.dump(2) + "\n", error);
}

std::vector<nlohmann::json> Server::QueueSnapshot(const SessionState& session) const {
  std::lock_guard<std::mutex> lock(session.state_mutex);
  std::vector<nlohmann::json> items;
  items.reserve(session.queue.size());
  for (const QueuedItem& item : session.queue) items.push_back(QueuedJson(item));
  return items;
}

std::string Server::RootSessionId(const std::string& session_id) const {
  std::string current = session_id;
  std::string error;
  std::set<std::string> visited;
  for (int depth = 0; depth < 64; ++depth) {
    protocol::SessionMetadata metadata;
    if (!store_.Load(current, metadata, error)) return current;
    if (metadata.parent_session_id.empty()) return current;
    if (!visited.insert(current).second) {
      throw RpcError::Internal("Session parent chain contains a cycle.");
    }
    current = metadata.parent_session_id;
  }
  return current;
}

void Server::PermissionPendingChanged(SessionState& session, int delta) {
  // Called from a destructor, so nothing here may throw.
  try {
    std::lock_guard<std::mutex> lock(permission_mutex_);
    // The counter changes under the lock, so the edges and the moves they call for happen in the
    // same order on every thread.
    const int before = session.pending_permissions.fetch_add(delta);
    const bool rising = delta > 0 && before == 0;
    const bool falling = delta < 0 && before == 1;
    if (!rising && !falling) return;

    const auto run = assignment_run_sessions_.find(session.session_id);
    if (run == assignment_run_sessions_.end()) return;
    const std::string assignment_id = run->second;

    // Only a running task moves out to waiting_approval, and only a waiting one moves back. Any
    // other state (a task already ended) is left alone.
    const agent_modules::bunny::AssignmentState from =
        rising ? agent_modules::bunny::AssignmentState::kRunning
               : agent_modules::bunny::AssignmentState::kWaitingApproval;
    const agent_modules::bunny::AssignmentState to =
        rising ? agent_modules::bunny::AssignmentState::kWaitingApproval
               : agent_modules::bunny::AssignmentState::kRunning;
    agent_modules::bunny::AssignmentView view;
    shared::Error failure;
    if (!assignments_->Get(assignment_id, view, failure)) {
      std::cerr << "warning: cannot read assignment " << assignment_id
                << " for a permission wait: " << failure.message << "\n";
      return;
    }
    if (view.record.state != from) return;
    // Transition may start the queue's next task. That start only takes runs_mutex_ and starts a
    // thread (StartAssignmentRun), so no lock is taken here in the opposite order.
    agent_modules::bunny::AssignmentRecord moved;
    if (!assignments_->Transition(assignment_id, to, moved, failure)) {
      std::cerr << "warning: assignment " << assignment_id << " could not move to "
                << agent_modules::bunny::AssignmentStateName(to) << " for a permission wait: "
                << failure.message << "\n";
    }
  } catch (const std::exception& error) {
    std::cerr << "warning: a permission wait of session " << session.session_id
              << " was not recorded on its assignment: " << error.what() << "\n";
  }
}

bool Server::RequestPermission(const std::shared_ptr<SessionState>& session,
                               const std::string& tool_name,
                               const std::string& tool_description,
                               const nlohmann::json& input, const std::string& reason,
                               std::string& denial) {
  if (session->always_allowed.find(tool_name) != session->always_allowed.end()) return true;

  // A delegated member blocked here reads as waiting, not running. An assignment whose run lives in
  // this Session also reads as waiting_approval until the request is answered (see
  // PermissionPendingChanged). The -1 runs on every return below, after the answer is known.
  PermissionPendingChanged(*session, +1);
  struct PendingDec {
    Server& server;
    SessionState& session;
    ~PendingDec() { server.PermissionPendingChanged(session, -1); }
  } pending_dec{*this, *session};

  const std::string tool_call_id = "permission:" + shared::NewUuid().substr(0, 8);
  // Unlike the TUI's pending-permission event, this ACP authorize contract has
  // no allowAlwaysSupported field. Fail closed rather than offering a persistent
  // permission the caller did not explicitly say it supports.
  constexpr bool allow_always_supported = false;
  const nlohmann::json params = PermissionRequestParams(
      session->session_id, tool_call_id, tool_name, tool_description, input,
      allow_always_supported);

  nlohmann::json response;
  RpcError error;
  if (!connection_ || !connection_->Request(method::kRequestPermission, params, response, error)) {
    denial = "Permission request failed: " + error.message;
    return false;
  }
  const nlohmann::json outcome = response.value("outcome", nlohmann::json::object());
  if (outcome.value("outcome", std::string()) != "selected") {
    denial = "Permission denied" + (reason.empty() ? std::string() : ": " + reason) + ".";
    return false;
  }
  const std::string option = outcome.value("optionId", std::string());
  if (allow_always_supported && option == "allow-always") {
    session->always_allowed[tool_name] = true;
    return true;
  }
  if (option == "allow-once") return true;
  denial = "Permission denied" + (reason.empty() ? std::string() : ": " + reason) + ".";
  return false;
}

void Server::SendUpdate(const std::string& session_id, const nlohmann::json& update) const {
  if (!connection_) return;
  nlohmann::json params{{"sessionId", session_id}, {"update", update}};
  connection_->Notify(method::kSessionUpdate, params);
}

void Server::NotifyExtension(const std::string& method, const nlohmann::json& params) const {
  if (!connection_ || !extension_notifications_) return;
  connection_->Notify(method, params);
}

}  // namespace mcode::acp
