#include "agent-runtime/types.h"

#include <chrono>

namespace mcode::agent_runtime {

std::string ToString(StopReason reason) {
  switch (reason) {
    case StopReason::kStop:
      return "stop";
    case StopReason::kLength:
      return "length";
    case StopReason::kToolUse:
      return "toolUse";
    case StopReason::kError:
      return "error";
    case StopReason::kAborted:
      return "aborted";
  }
  return "stop";
}

StopReason StopReasonFromString(const std::string& value) {
  if (value == "length") return StopReason::kLength;
  if (value == "toolUse") return StopReason::kToolUse;
  if (value == "error") return StopReason::kError;
  if (value == "aborted") return StopReason::kAborted;
  return StopReason::kStop;
}

std::vector<const ToolCallBlock*> ToolCalls(const AssistantMessage& message) {
  std::vector<const ToolCallBlock*> calls;
  for (const auto& block : message.content) {
    if (const auto* call = std::get_if<ToolCallBlock>(&block)) {
      calls.push_back(call);
    }
  }
  return calls;
}

std::string TextOf(const AssistantMessage& message) {
  std::string text;
  for (const auto& block : message.content) {
    if (const auto* part = std::get_if<TextBlock>(&block)) {
      text += part->text;
    }
  }
  return text;
}

std::int64_t NowMillis() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

}  // namespace mcode::agent_runtime
