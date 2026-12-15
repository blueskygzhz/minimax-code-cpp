#pragma once

// Stable classification of one failed model call. Mirrors
// packages/shared/src/llm-error-classifier.ts: the same message patterns, the same signal set and
// the same bounded metric label (`error_reason`), so a host buckets a failure the way the reference
// runtime does.
//
// The C++ port reads what a failed `AssistantMessage` carries — the HTTP status, the error text and
// the finish reason — so the daemon-only branches over thrown SDK objects (`APICallError`,
// `DOMException`, `responseBody` envelopes) are not ported: a provider error reaches this runtime
// already flattened into those three fields.

#include <set>
#include <string>

namespace mcode::agent_core {

// `LLMErrorSignal`: what the error text and the numbers say about the failure.
enum class LlmSignal {
  kLength,
  kContentFilter,
  kRefusal,
  kNetwork,
  kStreamSocketClosed,
  kIncompleteStream,
  kStreamIntervalTimeout,
  kOverloaded,
  kServerError,
  kTpmRateLimit,
  kUsageLimit,
  kCreditsExhausted,
  kImageLimit,
  kInvalidRequest,
  kInvalidArgument,
  kRequestTooLarge,
  kContextOverflow,
  kEmptyResponse,
};

// `LLMErrorReason`: the bounded `error_reason` label of the failure metrics.
enum class LlmMetricKind {
  kAbort,
  kTimeout,
  kRateLimited,
  kTpmRateLimited,
  kUsageLimit,
  kCreditsExhausted,
  kAuth,
  kBadRequest,
  kNotFound,
  kContentFilter,
  kServerError,
  kOverloaded,
  kNetwork,
  kEmptyResponse,
  kReplyLoop,
  kUnknown,
  kLength,
};

struct LlmErrorFacts {
  bool explicit_abort = false;
  bool timeout = false;
  // A valid HTTP status; 0 when the provider gave none.
  int http_status = 0;
  std::set<LlmSignal> signals;
};

struct NormalizedLlmError {
  LlmErrorFacts facts;
  // The message the classifier read, bounded like `sanitizeMessage`.
  std::string message;
};

// Best-effort, bounded and no-throw extraction of the stable facts. `finish_reason_length` is the
// failed call's `stop_reason == length`; `aborted` is an explicit user stop.
NormalizedLlmError NormalizeLlmError(const std::string& message, int http_status, bool aborted,
                                     bool finish_reason_length);

bool HasSignal(const LlmErrorFacts& facts, LlmSignal signal);

// `toLLMMetricErrorKind`: the failure metric's label.
LlmMetricKind ToMetricErrorKind(const LlmErrorFacts& facts);

// The label as the metric spells it (`server_error`, `rate_limited`, ...).
const char* MetricKindName(LlmMetricKind kind);

// `toNonPlatformTurnFailureKind`: the kinds a Turn reports as itself rather than as a protocol
// error code.
bool IsNonPlatformFailureKind(LlmMetricKind kind);
const char* NonPlatformFailureKindName(LlmMetricKind kind);

// True when a model-side safety classifier declined the prompt; it must not be retried.
bool IsProviderRefusalMessage(const std::string& message);
// A provider stream truncated before it completed the protocol; its diagnostics are counts and
// timings, so they must never feed the numeric status checks.
bool IsIncompleteStreamMessage(const std::string& message);
// The provider rejected the request for carrying too many images.
bool IsImageLimitMessage(const std::string& message);
// The request is over a size limit (HTTP 413 wording, per-provider bodies, image sizes).
bool IsRequestTooLargeMessage(const std::string& message);
// The prompt is over the model context window, in each provider's wording.
bool IsContextOverflowMessage(const std::string& message);
// MiniMax rejected one image or video block it will not take (`invalid params ... (2013)`).
bool IsMediaContentRejectionMessage(const std::string& message);

}  // namespace mcode::agent_core
