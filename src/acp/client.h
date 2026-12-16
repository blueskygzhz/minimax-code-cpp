#pragma once

// ACP client side: drives an agent over its stdio. Mirrors ClientSideConnection and the Client
// handler of @agentclientprotocol/sdk. Requests go to the agent through json_rpc's Connection; the
// agent's session/update notifications and its requests (permission, file access) are handed to a
// Client implementation.

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>
#include <sys/types.h>

#include "acp/fd_stream.h"
#include "acp/json_rpc.h"

namespace mcode::acp {

// The handler the connection calls for what the agent sends the client. Calls on requests run on
// their own thread; notifications run on the reader thread, in order. A handler must return: a
// permission request that waits for a user should not block Close() forever.
class Client {
 public:
  virtual ~Client() = default;

  // session/update notification; `params` carries sessionId and update.
  virtual void SessionUpdate(const nlohmann::json& params) = 0;

  // session/request_permission. Returns RequestPermissionResponse, for example
  // {"outcome":{"outcome":"selected","optionId":"allow-once"}} or {"outcome":{"outcome":"cancelled"}}.
  virtual nlohmann::json RequestPermission(const nlohmann::json& params) = 0;

  // fs/read_text_file and fs/write_text_file are optional. The defaults answer method not found,
  // so only advertise the matching clientCapabilities when an override is present.
  virtual nlohmann::json ReadTextFile(const nlohmann::json& params);
  virtual nlohmann::json WriteTextFile(const nlohmann::json& params);
};

// An error the agent answered a request with, or a transport failure (code kInternalError).
class RemoteError : public std::runtime_error {
 public:
  explicit RemoteError(RpcError error)
      : std::runtime_error(error.message), error_(std::move(error)) {}
  const RpcError& error() const { return error_; }

 private:
  RpcError error_;
};

class ClientConnection {
 public:
  // Starts `argv` (argv[0] is looked up on PATH) with its stdin and stdout piped to this
  // connection. The child's stderr is inherited. An empty `cwd` keeps the working directory.
  static std::unique_ptr<ClientConnection> Spawn(const std::vector<std::string>& argv,
                                                 Client& handler, const std::string& cwd = "");

  // Speaks ACP over descriptors: `read_fd` carries the agent's output and `write_fd` its input.
  // Takes ownership of both. A positive `child` is reaped by Close().
  ClientConnection(int read_fd, int write_fd, Client& handler, pid_t child = 0);
  ~ClientConnection();

  ClientConnection(const ClientConnection&) = delete;
  ClientConnection& operator=(const ClientConnection&) = delete;

  // Typed methods of the agent. Each returns the result and throws RemoteError on failure.
  nlohmann::json Initialize(const nlohmann::json& params);
  nlohmann::json NewSession(const nlohmann::json& params);
  nlohmann::json LoadSession(const nlohmann::json& params);
  // Blocks until the Turn ends; the result carries stopReason.
  nlohmann::json Prompt(const nlohmann::json& params);
  // session/cancel notification for a session.
  void Cancel(const std::string& session_id);

  // Any other method, such as an extension method. `timeout_ms` of 0 waits for the answer.
  nlohmann::json Call(const std::string& method,
                      const nlohmann::json& params = nlohmann::json::object(), int timeout_ms = 0);

  // Ends the agent's input, waits for an agent we spawned (killing it after a grace period), stops
  // the reader and fails any waiting request. Safe to call more than once.
  void Close();

  bool closed() const { return closed_.load(); }

 private:
  void ReadLoop();
  void HandleIncoming(const nlohmann::json& message);
  void HandleRequest(const nlohmann::json& id, const std::string& method,
                     const nlohmann::json& params);
  void ReapChild();

  Client& handler_;
  pid_t child_ = 0;
  std::atomic<bool> stop_{false};
  std::atomic<bool> closed_{false};
  std::mutex close_mutex_;
  std::unique_ptr<FdInBuf> in_buf_;
  std::unique_ptr<FdOutBuf> out_buf_;
  std::unique_ptr<std::istream> in_;
  std::unique_ptr<std::ostream> out_;
  std::unique_ptr<Connection> connection_;
  std::mutex request_threads_mutex_;
  std::vector<std::thread> request_threads_;
  std::thread reader_;
};

}  // namespace mcode::acp
