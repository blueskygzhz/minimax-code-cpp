#include "agent-core/retry.h"

#include <algorithm>

namespace mcode::agent_core {

bool IsRetryableFailure(const agent_runtime::AssistantMessage& message) {
  if (message.stop_reason != agent_runtime::StopReason::kError) return false;
  const int status = message.http_status;
  if (status == 0) return true;  // connection/TLS failure before a status line
  if (status == 408 || status == 409 || status == 425 || status == 429) return true;
  if (status >= 500) return true;
  return false;
}

std::int64_t RetryDelayMs(const RetryPolicy& policy, int retry_index,
                          std::int64_t retry_after_ms, std::mt19937& random) {
  const std::int64_t step = std::min<std::int64_t>(
      policy.max_delay_ms, policy.base_delay_ms << std::min(retry_index, 16));
  std::uniform_int_distribution<std::int64_t> distribution(step / 2, step);
  std::int64_t delay = distribution(random);
  if (retry_after_ms > delay) delay = retry_after_ms;
  return delay;
}

std::string FailureCode(const agent_runtime::AssistantMessage& message) {
  const int status = message.http_status;
  const std::string text = message.error_message.value_or("");
  if (status == 401 || status == 403) return "LLM_AUTH_ERROR";
  if (status == 429) return "LLM_RATE_LIMITED";
  if (status == 402) return "LLM_CREDITS_EXHAUSTED";
  if (status >= 500) return "LLM_UPSTREAM_ERROR";
  if (text.find("credit") != std::string::npos ||
      text.find("quota") != std::string::npos) {
    return "LLM_CREDITS_EXHAUSTED";
  }
  if (text.find("rate limit") != std::string::npos) return "LLM_RATE_LIMITED";
  if (text.find("Stream ended") != std::string::npos) return "LLM_UPSTREAM_ERROR";
  return "INTERNAL";
}

}  // namespace mcode::agent_core
