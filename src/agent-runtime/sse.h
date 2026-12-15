#pragma once

// Incremental Server-Sent Events decoder (WHATWG event-stream format).

#include <functional>
#include <string>

namespace mcode::agent_runtime {

struct SseEvent {
  std::string event;  // empty when the server did not send an "event:" line
  std::string data;   // data lines joined with '\n'
};

class SseDecoder {
 public:
  using Handler = std::function<void(const SseEvent&)>;

  explicit SseDecoder(Handler handler);

  // Feeds raw bytes. Complete events are dispatched synchronously.
  void Feed(const char* data, std::size_t size);

  // Flushes a trailing event that was not terminated by a blank line.
  void Finish();

 private:
  void ProcessLine(const std::string& line);
  void Dispatch();

  Handler handler_;
  std::string buffer_;
  SseEvent pending_;
  bool has_data_ = false;
};

}  // namespace mcode::agent_runtime
