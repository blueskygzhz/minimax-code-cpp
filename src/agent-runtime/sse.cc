#include "agent-runtime/sse.h"

namespace mcode::agent_runtime {

SseDecoder::SseDecoder(Handler handler) : handler_(std::move(handler)) {}

void SseDecoder::Feed(const char* data, std::size_t size) {
  buffer_.append(data, size);
  std::size_t start = 0;
  while (true) {
    std::size_t end = buffer_.find('\n', start);
    if (end == std::string::npos) break;
    std::string line = buffer_.substr(start, end - start);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    ProcessLine(line);
    start = end + 1;
  }
  buffer_.erase(0, start);
}

void SseDecoder::Finish() {
  if (!buffer_.empty()) {
    std::string line = buffer_;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    buffer_.clear();
    ProcessLine(line);
  }
  if (has_data_) Dispatch();
}

void SseDecoder::ProcessLine(const std::string& line) {
  if (line.empty()) {
    if (has_data_) Dispatch();
    return;
  }
  if (line[0] == ':') return;  // comment

  std::string field = line;
  std::string value;
  std::size_t colon = line.find(':');
  if (colon != std::string::npos) {
    field = line.substr(0, colon);
    value = line.substr(colon + 1);
    if (!value.empty() && value[0] == ' ') value.erase(0, 1);
  }

  if (field == "event") {
    pending_.event = value;
  } else if (field == "data") {
    if (has_data_) pending_.data += '\n';
    pending_.data += value;
    has_data_ = true;
  }
}

void SseDecoder::Dispatch() {
  SseEvent event = std::move(pending_);
  pending_ = SseEvent{};
  has_data_ = false;
  handler_(event);
}

}  // namespace mcode::agent_runtime
