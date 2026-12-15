#pragma once

// Retry policy and failure classification for one logical model call. Mirrors
// the shape of packages/agent-core/src/pi-turn-runner/llm-retry.ts: equal-jitter
// exponential backoff from a 5s base, capped at 30s per wait and 300s total,
// with Retry-After taking precedence.

#include <cstdint>
#include <optional>
#include <random>
#include <string>

#include "agent-runtime/types.h"

namespace mcode::agent_core {

struct RetryPolicy {
  int max_retries = 10;
  std::int64_t base_delay_ms = 5000;
  std::int64_t max_delay_ms = 30000;
  std::int64_t max_elapsed_ms = 300000;
  int empty_retries = 2;  // Bounded empty replies, charged to max_retries as well.
};

// Whether the failed attempt may be retried. Transport failures (no status),
// rate limits, request timeouts and 5xx responses are retryable; auth,
// invalid-request and stream-contract failures are not.
bool IsRetryableFailure(const agent_runtime::AssistantMessage& message);

// Equal jitter: half of the exponential step is fixed, half is random. Server
// waits are capped at the TS policy limit and the caller's remaining deadline.
// The integer overload preserves the prior convention that zero means absent.
std::int64_t RetryDelayMs(const RetryPolicy& policy, int retry_index,
                          std::int64_t retry_after_ms,
                          std::int64_t remaining_deadline_ms,
                          std::mt19937& random);
std::int64_t RetryDelayMs(const RetryPolicy& policy, int retry_index,
                          std::optional<std::int64_t> retry_after_ms,
                          std::int64_t remaining_deadline_ms,
                          std::mt19937& random);

// Protocol error code for a failed message (LLM_AUTH_ERROR, LLM_RATE_LIMITED,
// LLM_CREDITS_EXHAUSTED, LLM_UPSTREAM_ERROR, ...).
std::string FailureCode(const agent_runtime::AssistantMessage& message);

}  // namespace mcode::agent_core
