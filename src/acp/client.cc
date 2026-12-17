#include "acp/client.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <stdexcept>

#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "acp/protocol.h"

namespace mcode::acp {
namespace {

// How long Close() lets a spawned agent exit on its own after its input ends (SIGKILL after).
constexpr int kCloseGraceMs = 2000;

// Writing to an agent that has exited raises SIGPIPE, which would end the host. Ignore it, so the
// write fails with EPIPE and the failure surfaces as a closed connection. A host's own handler is
// left in place.
void IgnoreBrokenPipe() {
  struct sigaction current {};
  sigaction(SIGPIPE, nullptr, &current);
  if (current.sa_handler == SIG_DFL) signal(SIGPIPE, SIG_IGN);
}

}  // namespace

nlohmann::json Client::ReadTextFile(const nlohmann::json&) {
  throw RpcError::MethodNotFound(method::kReadTextFile);
}

nlohmann::json Client::WriteTextFile(const nlohmann::json&) {
  throw RpcError::MethodNotFound(method::kWriteTextFile);
}

std::unique_ptr<ClientConnection> ClientConnection::Spawn(const std::vector<std::string>& argv,
                                                          Client& handler,
                                                          const std::string& cwd) {
  if (argv.empty()) throw std::invalid_argument("the ACP agent command is empty.");
  // Built before fork(): the child only calls async-signal-safe functions until exec.
  std::vector<char*> args;
  args.reserve(argv.size() + 1);
  for (const std::string& value : argv) args.push_back(const_cast<char*>(value.c_str()));
  args.push_back(nullptr);

  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  auto close_all = [&]() {
    for (int* pipe_fds : {in_pipe, out_pipe}) {
      for (int i = 0; i < 2; ++i) {
        if (pipe_fds[i] >= 0) close(pipe_fds[i]);
        pipe_fds[i] = -1;
      }
    }
  };
  if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
    const std::string reason = std::strerror(errno);
    close_all();
    throw std::runtime_error("cannot create a pipe: " + reason);
  }

  const pid_t pid = fork();
  if (pid < 0) {
    const std::string reason = std::strerror(errno);
    close_all();
    throw std::runtime_error("cannot fork: " + reason);
  }
  if (pid == 0) {
    setpgid(0, 0);
    dup2(in_pipe[0], STDIN_FILENO);
    dup2(out_pipe[1], STDOUT_FILENO);
    close(in_pipe[0]);
    close(in_pipe[1]);
    close(out_pipe[0]);
    close(out_pipe[1]);
    signal(SIGPIPE, SIG_DFL);
    if (!cwd.empty() && chdir(cwd.c_str()) != 0) _exit(127);
    execvp(args[0], args.data());
    _exit(127);
  }
  setpgid(pid, pid);
  close(in_pipe[0]);
  close(out_pipe[1]);
  return std::make_unique<ClientConnection>(out_pipe[0], in_pipe[1], handler, pid);
}

ClientConnection::ClientConnection(int read_fd, int write_fd, Client& handler, pid_t child)
    : handler_(handler),
      child_(child),
      in_buf_(std::make_unique<FdInBuf>(read_fd, stop_)),
      out_buf_(std::make_unique<FdOutBuf>(write_fd)),
      in_(std::make_unique<std::istream>(in_buf_.get())),
      out_(std::make_unique<std::ostream>(out_buf_.get())),
      connection_(std::make_unique<Connection>(*in_, *out_)) {
  IgnoreBrokenPipe();
  reader_ = std::thread(&ClientConnection::ReadLoop, this);
}

ClientConnection::~ClientConnection() { Close(); }

nlohmann::json ClientConnection::Initialize(const nlohmann::json& params) {
  return Call(method::kInitialize, params);
}

nlohmann::json ClientConnection::NewSession(const nlohmann::json& params) {
  return Call(method::kSessionNew, params);
}

nlohmann::json ClientConnection::LoadSession(const nlohmann::json& params) {
  return Call(method::kSessionLoad, params);
}

nlohmann::json ClientConnection::Prompt(const nlohmann::json& params) {
  return Call(method::kSessionPrompt, params);
}

void ClientConnection::Cancel(const std::string& session_id) {
  // Serialized with Close so a notification is never written to a stream being closed.
  std::lock_guard<std::mutex> lock(close_mutex_);
  if (closed_.load()) return;
  connection_->Notify(method::kSessionCancel, nlohmann::json{{"sessionId", session_id}});
}

nlohmann::json ClientConnection::Call(const std::string& name, const nlohmann::json& params,
                                      int timeout_ms) {
  nlohmann::json result;
  RpcError error;
  if (!connection_->Request(name, params, result, error, timeout_ms)) {
    // json_rpc words a closed peer for the server side; this side talks to an agent.
    if (error.code == kInternalError && connection_->closed()) {
      error.message = "the ACP agent closed the connection.";
    }
    throw RemoteError(error);
  }
  return result;
}

void ClientConnection::Close() {
  std::lock_guard<std::mutex> lock(close_mutex_);
  if (closed_.load()) return;
  closed_.store(true);
  // The agent serving stdio exits when its input ends. The reader keeps draining meanwhile.
  out_buf_->Close();
  if (child_ > 0) ReapChild();
  stop_.store(true);
  if (reader_.joinable() && reader_.get_id() != std::this_thread::get_id()) reader_.join();
  connection_->Close();

  std::vector<std::thread> threads;
  {
    std::lock_guard<std::mutex> threads_lock(request_threads_mutex_);
    threads.swap(request_threads_);
  }
  for (std::thread& thread : threads) {
    if (thread.joinable() && thread.get_id() != std::this_thread::get_id()) thread.join();
  }
}

void ClientConnection::ReapChild() {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(kCloseGraceMs);
  int status = 0;
  while (true) {
    const pid_t reaped = waitpid(child_, &status, WNOHANG);
    if (reaped == child_ || (reaped < 0 && errno != EINTR)) {
      child_ = 0;
      return;
    }
    if (std::chrono::steady_clock::now() >= deadline) break;
    poll(nullptr, 0, 20);
  }
  kill(-child_, SIGKILL);
  while (waitpid(child_, &status, 0) < 0 && errno == EINTR) {
  }
  child_ = 0;
}

void ClientConnection::ReadLoop() {
  nlohmann::json message;
  while (connection_->Read(message)) {
    HandleIncoming(message);
  }
}

void ClientConnection::HandleIncoming(const nlohmann::json& message) {
  // Connection::Read returns only messages that are not responses to our requests.
  if (!message.is_object() || !message.contains("method")) return;
  const std::string name = message.value("method", std::string());
  const nlohmann::json params = message.value("params", nlohmann::json::object());

  if (!message.contains("id") || message["id"].is_null()) {
    if (name == method::kSessionUpdate) {
      try {
        handler_.SessionUpdate(params);
      } catch (const std::exception&) {
        // A notification has no reply channel.
      }
    }
    return;
  }

  const nlohmann::json id = message["id"];
  std::lock_guard<std::mutex> lock(request_threads_mutex_);
  request_threads_.emplace_back(
      [this, id, name, params]() { HandleRequest(id, name, params); });
}

void ClientConnection::HandleRequest(const nlohmann::json& id, const std::string& name,
                                     const nlohmann::json& params) {
  try {
    nlohmann::json result;
    if (name == method::kRequestPermission) {
      result = handler_.RequestPermission(params);
    } else if (name == method::kReadTextFile) {
      result = handler_.ReadTextFile(params);
    } else if (name == method::kWriteTextFile) {
      result = handler_.WriteTextFile(params);
    } else {
      throw RpcError::MethodNotFound(name);
    }
    connection_->Respond(id, result);
  } catch (const RpcError& error) {
    connection_->RespondError(id, error);
  } catch (const std::exception& error) {
    connection_->RespondError(id, RpcError::Internal(error.what()));
  }
}

}  // namespace mcode::acp
