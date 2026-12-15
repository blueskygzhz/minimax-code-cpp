#include "agent-core/retry.h"

#include <algorithm>
#include <limits>
#include <optional>

namespace mcode::agent_core {
namespace {

constexpr std::int64_t kMaxServerRetryAfterMs = 120000;

std::int64_t ServerRetryAfterCapMs(const RetryPolicy& policy) {
  const std::int64_t max_delay = std::max<std::int64_t>(0, policy.max_delay_ms);
  const std::int64_t half_window = std::max<std::int64_t>(0, policy.max_elapsed_ms / 2);
  return std::max(max_delay, std::min(kMaxServerRetryAfterMs, half_window));
}

}  // namespace

bool IsRetryableFailure(const agent_runtime::AssistantMessage& message) {
  if (message.stop_reason != agent_runtime::StopReason::kError) return false;
  const int status = message.http_status;
  if (status == 0) return true;  // connection/TLS failure before a status line
  if (status == 408 || status == 409 || status == 425 || status == 429) return true;
  if (status >= 500) return true;
  return false;
}

std::int64_t RetryDelayMs(const RetryPolicy& policy, int retry_index,
                          std::int64_t retry_after_ms,
                          std::int64_t remaining_deadline_ms,
                          std::mt19937& random) {
  return RetryDelayMs(policy, retry_index,
                      retry_after_ms > 0 ? std::optional<std::int64_t>{retry_after_ms}
                                         : std::nullopt,
                      remaining_deadline_ms, random);
}

std::int64_t RetryDelayMs(const RetryPolicy& policy, int retry_index,
                          std::optional<std::int64_t> retry_after_ms,
                          std::int64_t remaining_deadline_ms,
                          std::mt19937& random) {
  const std::int64_t maximum = std::max<std::int64_t>(0, policy.max_delay_ms);
  const std::int64_t base = std::max<std::int64_t>(0, policy.base_delay_ms);
  std::int64_t step = std::min(maximum, base);
  for (int i = 0; i < std::max(0, std::min(retry_index, 16)) && step < maximum; ++i) {
    step = step > maximum / 2 ? maximum : std::min(maximum, step * 2);
  }
  std::int64_t delay = 0;
  if (step > 0) {
    std::uniform_int_distribution<std::int64_t> distribution(step / 2, step);
    delay = distribution(random);
  }
  if (retry_after_ms) {
    delay = std::min(ServerRetryAfterCapMs(policy), std::max<std::int64_t>(0, *retry_after_ms));
  }
  return std::min(delay, std::max<std::int64_t>(0, remaining_deadline_ms));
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
