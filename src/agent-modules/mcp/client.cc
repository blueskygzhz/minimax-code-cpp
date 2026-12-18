#include "agent-modules/mcp/client.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <sys/wait.h>
#include <vector>

namespace mcode::agent_modules::mcp {

namespace {

std::vector<char*> BuildArgv(const std::vector<std::string>& values) {
  std::vector<char*> argv;
  argv.reserve(values.size() + 1);
  for (const std::string& value : values) argv.push_back(const_cast<char*>(value.c_str()));
  argv.push_back(nullptr);
  return argv;
}

}  // namespace

StdioClient::~StdioClient() {
  if (to_child_ >= 0) close(to_child_);
  if (from_child_ >= 0) close(from_child_);
  if (pid_ > 0) {
    kill(-static_cast<pid_t>(pid_), SIGTERM);
    kill(static_cast<pid_t>(pid_), SIGTERM);
    int status = 0;
    waitpid(static_cast<pid_t>(pid_), &status, 0);
  }
}

bool StdioClient::Start(const ServerConfig& config, std::string& error) {
  if (config.command.empty()) {
    error = "MCP server \"" + config.name + "\" has no command.";
    return false;
  }
  server_name_ = config.name;
  timeout_ms_ = config.timeout_ms > 0 ? config.timeout_ms : 30000;

  int in_pipe[2];
  int out_pipe[2];
  if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
    error = std::string("pipe() failed: ") + std::strerror(errno);
    return false;
  }

  const pid_t pid = fork();
  if (pid < 0) {
    error = std::string("fork() failed: ") + std::strerror(errno);
    return false;
  }
  if (pid == 0) {
    setpgid(0, 0);
    dup2(in_pipe[0], STDIN_FILENO);
    dup2(out_pipe[1], STDOUT_FILENO);
    close(in_pipe[0]);
    close(in_pipe[1]);
    close(out_pipe[0]);
    close(out_pipe[1]);
    if (!config.cwd.empty() && chdir(config.cwd.c_str()) != 0) _exit(127);
    for (const auto& [key, value] : config.env) setenv(key.c_str(), value.c_str(), 1);
    std::vector<std::string> values{config.command};
    values.insert(values.end(), config.args.begin(), config.args.end());
    std::vector<char*> argv = BuildArgv(values);
    execvp(argv[0], argv.data());
    _exit(127);
  }

  setpgid(pid, pid);
  close(in_pipe[0]);
  close(out_pipe[1]);
  pid_ = pid;
  to_child_ = in_pipe[1];
  from_child_ = out_pipe[0];
  return true;
}

bool StdioClient::Send(const nlohmann::json& message, std::string& error) {
  if (to_child_ < 0) {
    error = "the MCP server is not running.";
    return false;
  }
  const std::string line = message.dump() + "\n";
  std::size_t written = 0;
  while (written < line.size()) {
    const ssize_t n = write(to_child_, line.data() + written, line.size() - written);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      error = std::string("write to the MCP server failed: ") + std::strerror(errno);
      return false;
    }
    written += static_cast<std::size_t>(n);
  }
  return true;
}

bool StdioClient::Receive(nlohmann::json& message, std::string& error,
                          const std::atomic<bool>* cancel) {
  // The cancel flag is polled at this interval while waiting for the server.
  constexpr long long kCancelPollMs = 100;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_);
  char chunk[4096];
  for (;;) {
    const std::size_t newline = buffer_.find('\n');
    if (newline != std::string::npos) {
      const std::string line = buffer_.substr(0, newline);
      buffer_.erase(0, newline + 1);
      if (line.empty()) continue;
      message = nlohmann::json::parse(line, nullptr, false);
      if (message.is_discarded()) {
        error = "the MCP server wrote invalid JSON.";
        return false;
      }
      return true;
    }
    if (cancel != nullptr && cancel->load()) {
      error = kCancelledError;
      return false;
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (remaining.count() <= 0) {
      error = "timed out waiting for the MCP server.";
      return false;
    }
    pollfd entry{from_child_, POLLIN, 0};
    const int wait_ms = static_cast<int>(std::min<long long>(remaining.count(), kCancelPollMs));
    const int ready = poll(&entry, 1, wait_ms);
    if (ready < 0 && errno == EINTR) continue;
    if (ready < 0) {
      error = "timed out waiting for the MCP server.";
      return false;
    }
    if (ready == 0) continue;
    const ssize_t n = read(from_child_, chunk, sizeof(chunk));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      error = "the MCP server closed its output.";
      return false;
    }
    buffer_.append(chunk, static_cast<std::size_t>(n));
  }
}

bool StdioClient::Request(const std::string& method, const nlohmann::json& params,
                          nlohmann::json& result, std::string& error,
                          const std::atomic<bool>* cancel) {
  if (cancel != nullptr && cancel->load()) {
    error = kCancelledError;
    return false;
  }
  const int id = next_id_++;
  nlohmann::json message{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}};
  if (!params.is_null()) message["params"] = params;
  pending_.insert(id);
  bool ok = Send(message, error);
  if (ok) ok = AwaitReply(id, result, error, cancel);
  if (!ok && error == kCancelledError) {
    // Tell the server to stop this request. The call has already failed, so a write error here
    // is not reported.
    const nlohmann::json cancelled{
        {"jsonrpc", "2.0"},
        {"method", "notifications/cancelled"},
        {"params", {{"requestId", id}, {"reason", "Cancelled by the host."}}}};
    std::string ignored;
    Send(cancelled, ignored);
  }
  pending_.erase(id);
  return ok;
}

bool StdioClient::AwaitReply(int id, nlohmann::json& result, std::string& error,
                             const std::atomic<bool>* cancel) {
  for (;;) {
    nlohmann::json reply;
    if (!Receive(reply, error, cancel)) return false;
    // Notifications and unrelated responses are skipped. So is a late reply to a request that
    // was cancelled or timed out: its id is no longer pending, and ids are never reused.
    if (!reply.is_object() || !reply.contains("id") || !reply["id"].is_number_integer()) {
      continue;
    }
    if (reply["id"].get<int>() != id) continue;
    if (reply.contains("error") && reply["error"].is_object()) {
      const nlohmann::json& failure = reply["error"];
      error = failure.value("message", std::string("MCP request failed."));
      return false;
    }
    result = reply.value("result", nlohmann::json::object());
    return true;
  }
}

bool StdioClient::Initialize(std::string& error) {
  nlohmann::json params{{"protocolVersion", "2024-11-05"},
                        {"capabilities", nlohmann::json::object()},
                        {"clientInfo", {{"name", "minimax-code"}, {"version", "1.0.0"}}}};
  nlohmann::json result;
  if (!Request("initialize", params, result, error)) return false;
  nlohmann::json notification{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}};
  return Send(notification, error);
}

bool StdioClient::ListTools(std::vector<ToolDefinition>& out, std::string& error) {
  out.clear();
  nlohmann::json result;
  if (!Request("tools/list", nlohmann::json::object(), result, error)) return false;
  if (!result.contains("tools") || !result["tools"].is_array()) {
    error = "tools/list returned no tools array.";
    return false;
  }
  for (const nlohmann::json& item : result["tools"]) {
    if (!item.is_object() || !item.contains("name") || !item["name"].is_string()) continue;
    ToolDefinition tool;
    tool.name = item["name"].get<std::string>();
    tool.description = item.value("description", std::string());
    tool.input_schema = item.value("inputSchema", nlohmann::json::object());
    out.push_back(std::move(tool));
  }
  return true;
}

bool StdioClient::CallTool(const std::string& name, const nlohmann::json& arguments,
                           nlohmann::json& result, std::string& error,
                           const std::atomic<bool>* cancel) {
  nlohmann::json params{{"name", name}, {"arguments", arguments}};
  return Request("tools/call", params, result, error, cancel);
}

}  // namespace mcode::agent_modules::mcp
