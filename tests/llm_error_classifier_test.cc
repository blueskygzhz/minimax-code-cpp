#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "agent-core/llm_error_classifier.h"

namespace mcode::agent_core {
namespace {

// One row of the reference's rule table: the message, the status the transport reported and the
// signals the classifier must add (llm-error-classifier.ts, applyMessageSignals and friends).
struct SignalCase {
  const char* name;
  std::string message;
  int status;
  LlmSignal signal;
};

TEST(LlmErrorClassifierTest, ProviderRefusalsAreRecognisedByTheirWording) {
  // PROVIDER_REFUSAL_MESSAGE_RES, one message per pattern.
  const std::vector<std::string> refusals = {
      "stop_reason: refusal",
      "Your request was flagged as potentially violating our usage policy",
      R"({"code": "invalid_prompt"})",
      "invalid_prompt: the prompt was declined",
      "content_policy_rejected",
      "The model refused this request (safety filter: violence)",
      "blocked by the vendor's usage policy check",
  };
  for (const std::string& message : refusals) {
    EXPECT_TRUE(IsProviderRefusalMessage(message)) << message;
    const NormalizedLlmError normalized = NormalizeLlmError(message, 400, false, false);
    EXPECT_NE(ToMetricErrorKind(normalized.facts), LlmMetricKind::kServerError) << message;
    EXPECT_EQ(ToMetricErrorKind(normalized.facts), LlmMetricKind::kContentFilter) << message;
  }
  // A refusal whose words name no policy stays unclassified.
  EXPECT_FALSE(IsProviderRefusalMessage("the request was refused"));
}

TEST(LlmErrorClassifierTest, AnIncompleteStreamKeepsOnlyItsStructuralSignal) {
  // INCOMPLETE_STREAM_GUARD_MESSAGE_RE: the diagnostics look like status codes.
  const NormalizedLlmError normalized = NormalizeLlmError(
      "stream ended without stop_reason: events=42, ms=1008, status=429", 0, false, false);
  EXPECT_TRUE(HasSignal(normalized.facts, LlmSignal::kIncompleteStream));
  EXPECT_EQ(normalized.facts.http_status, 0);
  EXPECT_FALSE(normalized.facts.timeout);
  // A count of 413 in such a diagnostic is not a size rejection.
  EXPECT_FALSE(IsRequestTooLargeMessage("stream ended without stop_reason: count=413"));
  EXPECT_TRUE(IsIncompleteStreamMessage("stream ended before message_stop"));
  EXPECT_TRUE(IsIncompleteStreamMessage("stream ended without message_start"));
}

TEST(LlmErrorClassifierTest, MessageSignalsCoverTheProviderWording) {
  const std::vector<SignalCase> cases = {
      {"overloaded", R"({"type": "overloaded_error"})", 0, LlmSignal::kOverloaded},
      {"cluster overload", "cluster overload, retry later", 0, LlmSignal::kOverloaded},
      {"server error type", R"({"type": "api_error"})", 0, LlmSignal::kServerError},
      {"service unavailable", R"({"type": "service_unavailable"})", 0,
       LlmSignal::kServerError},
      {"tpm code", "rate window reached (2045)", 0, LlmSignal::kTpmRateLimit},
      {"usage limit code", "usage limit exceeded (2056)", 0, LlmSignal::kUsageLimit},
      {"usage limit words", "usage_limit_not_included", 0, LlmSignal::kUsageLimit},
      {"credits code", "error 1400010161 from the gateway", 0, LlmSignal::kCreditsExhausted},
      {"credits words", "credits exhausted", 0, LlmSignal::kCreditsExhausted},
      {"balance", "insufficient balance", 0, LlmSignal::kCreditsExhausted},
      {"fetch failed", "fetch failed", 0, LlmSignal::kNetwork},
      {"socket hang up", "socket hang up", 0, LlmSignal::kNetwork},
      {"chromium reset", "net::ERR_CONNECTION_RESET", 0, LlmSignal::kNetwork},
      {"stream interval", "unknown error,715", 0, LlmSignal::kStreamIntervalTimeout},
      {"empty response", "empty response from the provider", 0, LlmSignal::kEmptyResponse},
      {"image limit", "Too many images in request: 31 > 30", 0, LlmSignal::kImageLimit},
      {"image count", "at most 20 images", 0, LlmSignal::kImageLimit},
      {"invalid request", "invalid_request_error", 0, LlmSignal::kInvalidRequest},
      {"invalid argument", "invalid_argument", 0, LlmSignal::kInvalidArgument},
      {"request too large", "request entity too large", 0, LlmSignal::kRequestTooLarge},
      {"payload too large", "payload_too_large", 0, LlmSignal::kRequestTooLarge},
      {"413 in text", "HTTP 413 from the gateway", 0, LlmSignal::kRequestTooLarge},
      {"kimi size", "total message size 5943865 exceeds limit 2097152", 0,
       LlmSignal::kRequestTooLarge},
      {"context overflow", "prompt is too long: 250000 tokens > 200000 maximum", 0,
       LlmSignal::kContextOverflow},
      {"minimax context", "invalid params, context window exceeds limit (2013)", 0,
       LlmSignal::kContextOverflow},
      {"gemini context", "The input token count (N) exceeds the maximum number of tokens allowed (M)",
       0, LlmSignal::kContextOverflow},
      {"zhipu context", "Prompt 超长", 0, LlmSignal::kContextOverflow},
  };
  for (const SignalCase& test_case : cases) {
    const NormalizedLlmError normalized =
        NormalizeLlmError(test_case.message, test_case.status, false, false);
    EXPECT_TRUE(HasSignal(normalized.facts, test_case.signal)) << test_case.name;
  }
}

TEST(LlmErrorClassifierTest, ContentFilterNeedsNoStructuredStatus) {
  // The content-filter wording is read only when nothing structured says otherwise.
  const NormalizedLlmError unstructured =
      NormalizeLlmError("the output was blocked by the safety layer", 0, false, false);
  EXPECT_TRUE(HasSignal(unstructured.facts, LlmSignal::kContentFilter));
  const NormalizedLlmError structured =
      NormalizeLlmError("the output was blocked by the safety layer", 500, false, false);
  EXPECT_FALSE(HasSignal(structured.facts, LlmSignal::kContentFilter));
}

TEST(LlmErrorClassifierTest, NumericSignalsFollowTheStatus) {
  // applyNumericSignals: 402 is an exhausted balance; a 429 naming a TPM code is a throttle.
  EXPECT_TRUE(HasSignal(NormalizeLlmError("payment required", 402, false, false).facts,
                        LlmSignal::kCreditsExhausted));
  EXPECT_TRUE(HasSignal(NormalizeLlmError("slow down (2046)", 429, false, false).facts,
                        LlmSignal::kTpmRateLimit));
  // applyMessageSignals reads the TPM code from the text whatever the status: the 429 gate above is
  // the numeric signal, not this one.
  EXPECT_TRUE(HasSignal(NormalizeLlmError("slow down (2046)", 500, false, false).facts,
                        LlmSignal::kTpmRateLimit));
  // Only "request was aborted" is the user's intent; a bare "aborted" is read as a timeout, and
  // neither is a transport signal.
  EXPECT_TRUE(NormalizeLlmError("the request was aborted", 0, false, false).facts.explicit_abort);
  const NormalizedLlmError aborted =
      NormalizeLlmError("the stream aborted by the provider", 0, false, false);
  EXPECT_FALSE(aborted.facts.explicit_abort);
  EXPECT_TRUE(aborted.facts.timeout);
  EXPECT_FALSE(HasSignal(aborted.facts, LlmSignal::kNetwork));
  // The MiniMax server-side timeout code 2066 is a timeout without the English keyword.
  EXPECT_TRUE(NormalizeLlmError("请求处理超时，请稍后重试 (2066)", 500, false, false).facts.timeout);
}

TEST(LlmErrorClassifierTest, MetricKindsFollowTheReferenceOrder) {
  struct KindCase {
    std::string message;
    int status;
    bool aborted;
    bool length;
    LlmMetricKind kind;
  };
  const std::vector<KindCase> cases = {
      {"the client aborted", 0, true, false, LlmMetricKind::kAbort},
      {"stop_reason: refusal", 400, false, false, LlmMetricKind::kContentFilter},
      {"credits exhausted", 500, false, false, LlmMetricKind::kCreditsExhausted},
      {"usage limit reached", 500, false, false, LlmMetricKind::kUsageLimit},
      {"(2045)", 429, false, false, LlmMetricKind::kTpmRateLimited},
      {"overloaded_error", 529, false, false, LlmMetricKind::kOverloaded},
      {"request timed out", 0, false, false, LlmMetricKind::kTimeout},
      {"empty response", 500, false, false, LlmMetricKind::kEmptyResponse},
      {"", 200, false, true, LlmMetricKind::kLength},
      {"request timeout", 408, false, false, LlmMetricKind::kTimeout},
      {"rate limited", 429, false, false, LlmMetricKind::kRateLimited},
      {"bad key", 401, false, false, LlmMetricKind::kAuth},
      {"forbidden", 403, false, false, LlmMetricKind::kAuth},
      {"missing", 404, false, false, LlmMetricKind::kNotFound},
      {"unprocessable", 422, false, false, LlmMetricKind::kBadRequest},
      {"cluster overloaded", 529, false, false, LlmMetricKind::kOverloaded},
      {"ECONNRESET", 0, false, false, LlmMetricKind::kNetwork},
      {"internal", 500, false, false, LlmMetricKind::kServerError},
      {"something else", 0, false, false, LlmMetricKind::kUnknown},
  };
  for (const KindCase& test_case : cases) {
    const NormalizedLlmError normalized =
        NormalizeLlmError(test_case.message, test_case.status, test_case.aborted, test_case.length);
    EXPECT_EQ(ToMetricErrorKind(normalized.facts), test_case.kind) << test_case.message;
  }
}

TEST(LlmErrorClassifierTest, NonPlatformKindsAreTheOnesATurnReportsItself) {
  EXPECT_TRUE(IsNonPlatformFailureKind(LlmMetricKind::kReplyLoop));
  EXPECT_TRUE(IsNonPlatformFailureKind(LlmMetricKind::kContentFilter));
  EXPECT_TRUE(IsNonPlatformFailureKind(LlmMetricKind::kEmptyResponse));
  EXPECT_TRUE(IsNonPlatformFailureKind(LlmMetricKind::kLength));
  EXPECT_FALSE(IsNonPlatformFailureKind(LlmMetricKind::kServerError));
  EXPECT_STREQ(NonPlatformFailureKindName(LlmMetricKind::kReplyLoop), "reply_loop");
  EXPECT_EQ(NonPlatformFailureKindName(LlmMetricKind::kAuth), nullptr);
}

TEST(LlmErrorClassifierTest, MediaRejectionReadsTheMiniMaxWording) {
  EXPECT_TRUE(IsMediaContentRejectionMessage("invalid params, 400 (2013)"));
  EXPECT_TRUE(
      IsMediaContentRejectionMessage("invalid param: video format \".webm\" not allowed (2013)"));
  // A media count limit, a size rejection and a context overflow are not one block's rejection.
  EXPECT_FALSE(IsMediaContentRejectionMessage(
      "invalid params, the num of video is larger than the limit:  20 (2013)"));
  EXPECT_FALSE(IsMediaContentRejectionMessage("invalid params, 413 (2013)"));
  EXPECT_FALSE(IsMediaContentRejectionMessage("invalid params, context window exceeds limit (2013)"));
}

TEST(LlmErrorClassifierTest, TheMessageIsBoundedLikeTheReference) {
  const std::string long_text(5000, 'x');
  EXPECT_EQ(NormalizeLlmError(long_text, 500, false, false).message.size(), 4096u);
}

}  // namespace
}  // namespace mcode::agent_core
