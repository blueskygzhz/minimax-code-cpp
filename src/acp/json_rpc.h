#pragma once

// Newline-delimited JSON-RPC 2.0 over stdio, the framing ACP uses. A single
// reader thread feeds `Read`; `Request` may be called from the request worker
// (the agent asks the client for permission) while the reader keeps running.

#include <condition_variable>
#include <istream>
#include <map>
#include <memory>
#include <mutex>
#include <ostream>
#include <string>

#include <nlohmann/json.hpp>

namespace mcode::acp {

// JSON-RPC error codes used by the agent side.
inline constexpr int kParseError = -32700;
inline constexpr int kInvalidRequest = -32600;
inline constexpr int kMethodNotFound = -32601;
inline constexpr int kInvalidParams = -32602;
inline constexpr int kInternalError = -32603;
inline constexpr int kResourceNotFound = -32002;
inline constexpr int kRequestCancelled = -32800;

struct RpcError {
  int code = kInternalError;
  std::string message;
  nlohmann::json data;

  static RpcError InvalidParams(std::string message);
  static RpcError MethodNotFound(const std::string& method);
  static RpcError ResourceNotFound(const std::string& message);
  static RpcError Cancelled(std::string message);
  static RpcError Internal(std::string message);

  nlohmann::json ToJson() const;
};

class Connection {
 public:
  Connection(std::istream& in, std::ostream& out);

  // Reads one JSON object. Returns false at end of input. Only one thread may
  // call this: answers to `Request` are routed to their waiter here.
  bool Read(nlohmann::json& message);

  void Respond(const nlohmann::json& id, const nlohmann::json& result);
  void RespondError(const nlohmann::json& id, const RpcError& error);

  // Sends a notification; the caller owns the method name and payload shape.
  void Notify(const std::string& method, const nlohmann::json& params);

  // Asks the client and waits for its answer. `timeout_ms` of 0 waits forever.
  bool Request(const std::string& method, const nlohmann::json& params,
               nlohmann::json& result, RpcError& error, int timeout_ms = 0);

  // Stops every waiter; used when the input stream closes.
  void Close();

  bool closed() const;

 private:
  struct Pending {
    std::mutex mutex;
    std::condition_variable ready;
    bool done = false;
    bool ok = false;
    nlohmann::json result;
    RpcError error;
  };

  std::istream& in_;
  std::ostream& out_;
  std::mutex write_mutex_;
  mutable std::mutex pending_mutex_;
  std::map<int, std::shared_ptr<Pending>> pending_;
  int next_request_id_ = 1;
  bool closed_ = false;
};

}  // namespace mcode::acp
