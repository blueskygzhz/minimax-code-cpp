#pragma once

// HTTP transport used by the provider clients. The interface exists so that
// provider parsing can be tested with canned responses.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mcode::agent_runtime {

struct HttpRequest {
  std::string url;  // absolute URL, e.g. https://api.minimax.io/v1/chat/completions
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
};

struct HttpResult {
  bool transport_ok = false;  // false when the connection or TLS failed
  int status = 0;             // HTTP status code when transport_ok is true
  std::string error;          // transport error description when !transport_ok
  std::vector<std::pair<std::string, std::string>> headers;
};

// Parses Retry-After-Ms or Retry-After (seconds / HTTP-date). Header names are
// case-insensitive; retry-after-ms takes precedence. Invalid or missing values
// return nullopt, while a valid zero delay returns 0.
std::optional<std::int64_t> ParseRetryAfterMs(
    const std::vector<std::pair<std::string, std::string>>& headers,
    std::int64_t now_ms);

using StatusHandler = std::function<void(int status)>;
// Returns false to abort the response stream (the connection is closed).
using BodyHandler = std::function<bool(const char* data, std::size_t size)>;

class HttpTransport {
 public:
  virtual ~HttpTransport() = default;

  // Sends a POST. on_status is called once the status line is known, before any
  // body bytes; on_body then receives the body as it arrives.
  virtual HttpResult PostStream(const HttpRequest& request, const StatusHandler& on_status,
                                const BodyHandler& on_body) = 0;
};

// Real transport backed by cpp-httplib. Honors HTTPS_PROXY / HTTP_PROXY.
std::unique_ptr<HttpTransport> CreateHttplibTransport();

}  // namespace mcode::agent_runtime
