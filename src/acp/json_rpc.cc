#include "acp/json_rpc.h"

#include <chrono>

namespace mcode::acp {

RpcError RpcError::InvalidParams(std::string message) {
  return RpcError{kInvalidParams, std::move(message), nlohmann::json()};
}

RpcError RpcError::MethodNotFound(const std::string& method) {
  return RpcError{kMethodNotFound, "Method not found: " + method, nlohmann::json()};
}

RpcError RpcError::ResourceNotFound(const std::string& message) {
  return RpcError{kResourceNotFound, message, nlohmann::json()};
}

RpcError RpcError::Cancelled(std::string message) {
  return RpcError{kRequestCancelled, std::move(message), nlohmann::json()};
}

RpcError RpcError::Internal(std::string message) {
  return RpcError{kInternalError, std::move(message), nlohmann::json()};
}

nlohmann::json RpcError::ToJson() const {
  nlohmann::json value{{"code", code}, {"message", message}};
  if (!data.is_null()) value["data"] = data;
  return value;
}

Connection::Connection(std::istream& in, std::ostream& out) : in_(in), out_(out) {}

bool Connection::closed() const {
  std::lock_guard<std::mutex> lock(pending_mutex_);
  return closed_;
}

void Connection::Close() {
  std::vector<std::shared_ptr<Pending>> waiters;
  {
    std::lock_guard<std::mutex> lock(pending_mutex_);
    closed_ = true;
    for (auto& [id, waiter] : pending_) waiters.push_back(waiter);
    pending_.clear();
  }
  for (const std::shared_ptr<Pending>& waiter : waiters) {
    std::lock_guard<std::mutex> lock(waiter->mutex);
    if (waiter->done) continue;
    waiter->done = true;
    waiter->ok = false;
    waiter->error = RpcError::Internal("the ACP client closed the connection.");
    waiter->ready.notify_all();
  }
}

bool Connection::Read(nlohmann::json& message) {
  for (;;) {
    std::string line;
    if (!std::getline(in_, line)) {
      Close();
      return false;
    }
    if (line.find_first_not_of(" \t\r\n") == std::string::npos) continue;
    nlohmann::json value = nlohmann::json::parse(line, nullptr, false);
    if (value.is_discarded()) {
      RespondError(nlohmann::json(),
                   RpcError{kParseError, "Parse error", nlohmann::json()});
      continue;
    }
    const bool is_response = value.is_object() && !value.contains("method") &&
                             value.contains("id") && value["id"].is_number_integer();
    if (is_response) {
      std::shared_ptr<Pending> waiter;
      {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        auto it = pending_.find(value["id"].get<int>());
        if (it != pending_.end()) {
          waiter = it->second;
          pending_.erase(it);
        }
      }
      if (waiter) {
        std::lock_guard<std::mutex> lock(waiter->mutex);
        if (!waiter->done) {
          waiter->done = true;
          if (value.contains("error") && value["error"].is_object()) {
            const nlohmann::json& failure = value["error"];
            waiter->ok = false;
            waiter->error.code = failure.value("code", kInternalError);
            waiter->error.message = failure.value("message", std::string("request failed"));
            waiter->error.data = failure.value("data", nlohmann::json());
          } else {
            waiter->ok = true;
            waiter->result = value.value("result", nlohmann::json::object());
          }
          waiter->ready.notify_all();
        }
      }
      continue;
    }
    message = std::move(value);
    return true;
  }
}

void Connection::Respond(const nlohmann::json& id, const nlohmann::json& result) {
  if (id.is_null()) return;
  nlohmann::json message{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
  std::lock_guard<std::mutex> lock(write_mutex_);
  out_ << message.dump() << '\n';
  out_.flush();
}

void Connection::RespondError(const nlohmann::json& id, const RpcError& error) {
  // A parse error has no recoverable request id and must use JSON-RPC's null id.
  if (id.is_null() && error.code != kParseError) return;
  nlohmann::json message{{"jsonrpc", "2.0"}, {"id", id}, {"error", error.ToJson()}};
  std::lock_guard<std::mutex> lock(write_mutex_);
  out_ << message.dump() << '\n';
  out_.flush();
}

void Connection::Notify(const std::string& method, const nlohmann::json& params) {
  nlohmann::json message{{"jsonrpc", "2.0"}, {"method", method}, {"params", params}};
  std::lock_guard<std::mutex> lock(write_mutex_);
  out_ << message.dump() << '\n';
  out_.flush();
}

bool Connection::Request(const std::string& method, const nlohmann::json& params,
                         nlohmann::json& result, RpcError& error, int timeout_ms) {
  auto waiter = std::make_shared<Pending>();
  int id = 0;
  {
    std::lock_guard<std::mutex> lock(pending_mutex_);
    if (closed_) {
      error = RpcError::Internal("the ACP client closed the connection.");
      return false;
    }
    id = next_request_id_++;
    pending_[id] = waiter;
  }
  {
    nlohmann::json message{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}};
    std::lock_guard<std::mutex> lock(write_mutex_);
    out_ << message.dump() << '\n';
    out_.flush();
  }

  std::unique_lock<std::mutex> lock(waiter->mutex);
  if (timeout_ms > 0) {
    if (!waiter->ready.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                [&waiter] { return waiter->done; })) {
      {
        std::lock_guard<std::mutex> pending_lock(pending_mutex_);
        pending_.erase(id);
      }
      error = RpcError::Internal("the ACP client did not answer " + method + ".");
      return false;
    }
  } else {
    waiter->ready.wait(lock, [&waiter] { return waiter->done; });
  }
  if (!waiter->ok) {
    error = waiter->error;
    return false;
  }
  result = waiter->result;
  return true;
}

}  // namespace mcode::acp
