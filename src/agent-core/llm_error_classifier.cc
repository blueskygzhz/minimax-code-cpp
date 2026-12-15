#include "agent-core/llm_error_classifier.h"

#include <algorithm>
#include <optional>
#include <regex>
#include <vector>

namespace mcode::agent_core {
namespace {

// `sanitizeMessage`: the text the reference keeps.
constexpr std::size_t kMaxMessageChars = 4096;
// `LLM_TIMEOUT_UPSTREAM_STATUS_CODE` and the TPM provider codes of the numeric signals.
constexpr int kTimeoutUpstreamStatusCode = 2066;
constexpr int kTpmProviderCodes[] = {2045, 2046, 2047, 1039, 1041};

bool Search(const std::regex& pattern, const std::string& text) {
  try {
    return std::regex_search(text, pattern);
  } catch (const std::regex_error&) {
    return false;
  }
}

bool SearchAny(const std::vector<std::regex>& patterns, const std::string& text) {
  for (const std::regex& pattern : patterns) {
    if (Search(pattern, text)) return true;
  }
  return false;
}

std::regex CaseInsensitive(const char* pattern) {
  return std::regex(pattern, std::regex::ECMAScript | std::regex::icase);
}

std::regex CaseSensitive(const char* pattern) {
  return std::regex(pattern, std::regex::ECMAScript);
}

// PROVIDER_REFUSAL_MESSAGE_RES: provider safety refusals, which must not be retried.
const std::vector<std::regex>& RefusalPatterns() {
  static const std::vector<std::regex> patterns = {
      CaseInsensitive(R"re(\bstop_reason:\s*refusal\b)re"),
      CaseInsensitive(R"re(\bflagged as potentially violating our usage policy\b)re"),
      CaseInsensitive(
          R"re(["'](?:code|type)["']\s*:\s*["'](?:invalid_prompt|content_policy_violation)["'])re"),
      CaseInsensitive(
          R"re(^(?:(?:\[Error\]|Error:)\s*)?(?:[45]\d\d[: ]\s*)?(?:invalid_prompt|content_policy_violation)(?:\s*:|\s*$))re"),
      CaseInsensitive(R"re(\bcontent_policy_rejected\b)re"),
      CaseInsensitive(
          R"re(\brefused this request\b[\s\S]{0,200}?\b(?:safety|policy|moderation|content[_ ]?filter)\b)re"),
      CaseInsensitive(R"re(\bblocked by\b[\s\S]{0,80}?\busage policy\b)re"),
  };
  return patterns;
}

// INCOMPLETE_STREAM_GUARD_MESSAGE_RE.
const std::regex& IncompleteStreamPattern() {
  static const std::regex pattern =
      CaseSensitive(R"re(\bstream ended (?:without (?:stop_reason|message_start)|before message_stop)\b)re");
  return pattern;
}

// LLM_OVERLOADED_MESSAGE_RE.
const std::regex& OverloadedPattern() {
  static const std::regex pattern = CaseInsensitive(
      R"re(\b529\b|cluster\s+overload|\boverloaded_error\b|\bserver_is_overloaded\b|\boverloaded\b)re");
  return pattern;
}

// LLM_TRANSIENT_SERVER_ERROR_TYPE_RE.
const std::regex& TransientServerErrorTypePattern() {
  static const std::regex pattern = CaseInsensitive(
      R"re(["'](?:type|code)["']\s*:\s*["'](?:api_error|server_error|internal_error|internal_server_error|service_unavailable|slow_down)["']|\b(?:ServiceUnavailableException|InternalServerException|ModelStreamErrorException)\b)re");
  return pattern;
}

// LLM_IMAGE_LIMIT_MESSAGE_RE.
const std::regex& ImageLimitPattern() {
  static const std::regex pattern = CaseInsensitive(
      R"re(\btoo many images\b|\b(?:max|maximum) (?:number of |of \d+ )?images\b|\bnumber of images\b[^.]{0,40}\bexceed|\bimages? (?:count |limit )?exceed(?:s|ed)?\b|\bat most \d+ images?\b|\bImageCountLimitExceeded)re");
  return pattern;
}

// LLM_MEDIA_CONTENT_REJECTION_MESSAGE_RES.
const std::vector<std::regex>& MediaContentRejectionPatterns() {
  static const std::vector<std::regex> patterns = {
      CaseInsensitive(R"re(\binvalid params?,\s*\d{3}\s*\(2013\))re"),
      CaseInsensitive(
          R"re(\binvalid params?\b[^()]{0,300}?\b(?:video|image)(?:'s|s)?\b[^()]{0,300}?\(2013\))re"),
  };
  return patterns;
}

// LLM_MEDIA_COUNT_LIMIT_MESSAGE_RE.
const std::regex& MediaCountLimitPattern() {
  static const std::regex pattern =
      CaseInsensitive(R"re(\bthe num of (video|image)s? is larger than the limit:\s*(\d+))re");
  return pattern;
}

// LLM_INVALID_REQUEST_MESSAGE_RE.
const std::regex& InvalidRequestPattern() {
  static const std::regex pattern = CaseInsensitive(R"re(\binvalid_request_error\b)re");
  return pattern;
}

// LLM_INVALID_ARGUMENT_MESSAGE_RE.
const std::regex& InvalidArgumentPattern() {
  static const std::regex pattern = CaseInsensitive(
      R"re(\binvalid_argument\b|\bthere is an issue with this request\b)re");
  return pattern;
}

// LLM_REQUEST_TOO_LARGE_MESSAGE_RES.
const std::vector<std::regex>& RequestTooLargePatterns() {
  static const std::vector<std::regex> patterns = {
      CaseInsensitive(
          R"re(\brequest_too_large\b|\bREQUEST_BODY_TOO_LARGE\b|\bpayload_too_large\b|\bimage_too_large\b)re"),
      CaseInsensitive(R"re(\brequest entity too large\b|\bpayload too large\b)re"),
      CaseInsensitive(R"re(\binput is too long\b)re"),
      CaseInsensitive(R"re(\b(?:request|body)(?: body)? (?:is )?too large\b)re"),
      CaseInsensitive(
          R"re(\bexceeds? (?:the )?max(?:imum)? (?:allowed )?(?:request |body |payload )?size\b)re"),
      CaseInsensitive(R"re(\blength limit exceeded\b)re"),
      CaseInsensitive(R"re(\brequest payload size exceeds the limit\b)re"),
      CaseInsensitive(R"re(\bRequestSizeLimitExceeded\b|\brequest size exceeds? max\b)re"),
      CaseInsensitive(R"re(\btotal message size \d+ exceeds limit\b)re"),
      CaseInsensitive(R"re(\binvalid '(?:messages|input)\b[^']*': string too long\b)re"),
      CaseSensitive(R"re(\b413\b)re"),
      CaseInsensitive(R"re(\bimages? (?:exceeds?|is too large|too large)\b)re"),
      CaseInsensitive(R"re(\bimage dimensions? exceeds?\b)re"),
      CaseInsensitive(
          R"re(\bexceeded limit on max bytes per data-uri item\b|\bmultimodal file size is too large\b)re"),
      CaseInsensitive(
          R"re(\bimage size must be greater than zero and cannot exceed\b|\bimage is below \d+ ?MB\b)re"),
      CaseInsensitive(R"re(\bmaximum of \d+ PDF pages\b)re"),
  };
  return patterns;
}

// LLM_CONTEXT_OVERFLOW_MESSAGE_RES.
const std::vector<std::regex>& ContextOverflowPatterns() {
  static const std::vector<std::regex> patterns = {
      CaseInsensitive(R"re(\bprompt is too long\b|\bexceeds? (?:the )?context limit\b)re"),
      CaseInsensitive(R"re(\bcontext window exceeds limit\b)re"),
      CaseInsensitive(
          R"re(\bexceeds the context window\b|\binput tokens exceed the configured limit\b)re"),
      CaseInsensitive(R"re(\bmaximum context length\b|\bmodel'?s maximum context limit\b)re"),
      CaseInsensitive(
          R"re(\binput is too long for requested model\b|\bprompt tokens \(\d+\) exceed model maximum\b)re"),
      CaseInsensitive(R"re(\bcontext[_ ]length[_ ]exceeded\b|\bmodel_context_window_exceeded\b)re"),
      CaseInsensitive(
          R"re(\bexceeds the maximum number of tokens allowed\b|\binput token count is \d+ but model only supports up to\b)re"),
      CaseInsensitive(
          R"re(\bexceeded model token limit\b|\bsupports only \d+k context\b|\bmodel max length exceeded\b)re"),
      CaseInsensitive(
          R"re(\bprompt exceeds max(?:imum)? length\b|prompt\s*超长|\btokens in request more than max tokens allowed\b)re"),
      CaseInsensitive(
          R"re(\brange of input length should be\b|\btotal message token length exceeds? model limit\b)re"),
      CaseInsensitive(
          R"re(\bis longer than the model'?s context length\b|\bexceeds the available context size\b)re"),
  };
  return patterns;
}

// ABORT_MESSAGE_RE.
const std::regex& AbortPattern() {
  static const std::regex pattern = CaseInsensitive(R"re(\babort(?:ed|ing)?\b)re");
  return pattern;
}

// TRANSIENT_TIMEOUT_MESSAGE_RE.
const std::regex& TransientTimeoutPattern() {
  static const std::regex pattern = CaseInsensitive(
      R"re(\b(?:timed?\s*out|timeout|ETIMEDOUT|ESOCKETTIMEDOUT|ECONNABORTED|UND_ERR_(?:CONNECT|HEADERS|BODY)_TIMEOUT)\b)re");
  return pattern;
}

// TRANSIENT_NETWORK_MESSAGE_RE.
const std::regex& TransientNetworkPattern() {
  static const std::regex pattern = CaseInsensitive(
      R"re(\b(?:ECONNREFUSED|ECONNRESET|EPIPE|ENOTFOUND|EAI_AGAIN|ENETUNREACH|EHOSTUNREACH|ENETDOWN|EADDRNOTAVAIL|fetch failed|network(?:_error)?)\b)re");
  return pattern;
}

// CHROMIUM_NETWORK_MESSAGE_RE.
const std::regex& ChromiumNetworkPattern() {
  static const std::regex pattern = CaseInsensitive(
      R"re(\bnet::ERR_(?:CONNECTION_(?:RESET|CLOSED|REFUSED)|NETWORK_IO_SUSPENDED|NETWORK_CHANGED|NAME_NOT_RESOLVED|INTERNET_DISCONNECTED|ADDRESS_UNREACHABLE|PROXY_CONNECTION_FAILED|HTTP2_(?:PROTOCOL|STREAM)_ERROR|SSL_BAD_RECORD_MAC_ALERT)\b)re");
  return pattern;
}

// CHROMIUM_TIMEOUT_MESSAGE_RE.
const std::regex& ChromiumTimeoutPattern() {
  static const std::regex pattern =
      CaseInsensitive(R"re(\bnet::ERR_(?:TIMED_OUT|CONNECTION_TIMED_OUT)\b)re");
  return pattern;
}

// STREAM_DISCONNECT_MESSAGE_RE.
const std::regex& StreamDisconnectPattern() {
  static const std::regex pattern = CaseInsensitive(
      R"re(\b(?:UND_ERR_SOCKET|ERR_STREAM_PREMATURE_CLOSE|socket hang up|NGHTTP2_(?:INTERNAL_ERROR|REFUSED_STREAM|CANCEL)|HTTP2(?:StreamReset|RefusedStream))\b|\bstream ended without any message events\b|\bStream ended without (?:a finish reason|finish_reason)\b|\bstream closed before a (?:finish_reason|terminal response event)\b|\bCodex stream ended before terminal completion event\b|\bWebSocket stream closed before response\.completed\b|\bhttp2 request did not get a response\b|\bupstream connect error or disconnect\/reset before headers\b|\bother side closed\b|\bunexpected end of file\b|\bProvider finish_reason:\s*network_error\b)re");
  return pattern;
}

// CONNECTION_ERROR_MESSAGE_RE.
const std::regex& ConnectionErrorPattern() {
  static const std::regex pattern = CaseInsensitive(R"re(Connection error\.?)re");
  return pattern;
}

// LLM_STREAM_INTERVAL_TIMEOUT_MESSAGE_RE.
const std::regex& StreamIntervalTimeoutPattern() {
  static const std::regex pattern =
      CaseInsensitive(R"re(\bunknown error,\s*715\b|\boutput chunk interval timeout\b)re");
  return pattern;
}

// `/\bempty.?response/i`.
const std::regex& EmptyResponsePattern() {
  static const std::regex pattern = CaseInsensitive(R"re(\bempty.?response)re");
  return pattern;
}

// `/\b429\b/u` and `/rate[_\s-]?limit(?:ed)?/i` of applyMessageSignals.
const std::regex& RateLimitStatusPattern() {
  static const std::regex pattern = CaseSensitive(R"re(\b429\b)re");
  return pattern;
}

const std::regex& RateLimitWordPattern() {
  static const std::regex pattern = CaseInsensitive(R"re(rate[_\s-]?limit(?:ed)?)re");
  return pattern;
}

// `/\b(?:2045|2046|2047|1039|1041)\b/u`.
const std::regex& TpmCodePattern() {
  static const std::regex pattern = CaseSensitive(R"re(\b(?:2045|2046|2047|1039|1041)\b)re");
  return pattern;
}

// LLM_USAGE_LIMIT_UPSTREAM_STATUS_CODE_RE and the message-only usage patterns.
const std::regex& UsageLimitCodePattern() {
  static const std::regex pattern = CaseSensitive(R"re(\b(?:2056|2067)\b)re");
  return pattern;
}

const std::regex& UsageLimitWordPattern() {
  static const std::regex pattern =
      CaseInsensitive(R"re(usage[_\s-](?:limit[_\s-])?(?:reached|exceeded|not[_\s-]included))re");
  return pattern;
}

// `/\b(?:1400010161|1008)\b/u` and the credits wording.
const std::regex& CreditsCodePattern() {
  static const std::regex pattern = CaseSensitive(R"re(\b(?:1400010161|1008)\b)re");
  return pattern;
}

const std::regex& CreditsWordPattern() {
  static const std::regex pattern = CaseInsensitive(R"re(credits?\s+exhausted|insufficient\s+balance)re");
  return pattern;
}

// LLM_TIMEOUT_UPSTREAM_STATUS_CODE_RE.
const std::regex& TimeoutCodePattern() {
  static const std::regex pattern = CaseSensitive(R"re(\b2066\b)re");
  return pattern;
}

// The content-filter wording of applyMessageSignals.
const std::regex& ContentFilterPattern() {
  static const std::regex pattern =
      CaseInsensitive(R"re(\b(content.?filter|content.?policy|safety|blocked)\b)re");
  return pattern;
}

// `/\brequest was aborted\b/i`.
const std::regex& RequestAbortedPattern() {
  static const std::regex pattern = CaseInsensitive(R"re(\brequest was aborted\b)re");
  return pattern;
}

void ApplyMessageSignals(const std::string& message, LlmErrorFacts& facts) {
  if (message.empty()) return;
  std::set<LlmSignal>& signals = facts.signals;
  if (Search(RequestAbortedPattern(), message)) facts.explicit_abort = true;
  if (Search(RateLimitStatusPattern(), message) || Search(RateLimitWordPattern(), message)) {
    if (facts.http_status == 0) facts.http_status = 429;
  }
  if (Search(OverloadedPattern(), message)) {
    if (facts.http_status == 0) facts.http_status = 529;
    signals.insert(LlmSignal::kOverloaded);
  }
  if (Search(TransientServerErrorTypePattern(), message)) signals.insert(LlmSignal::kServerError);
  if (Search(TpmCodePattern(), message)) signals.insert(LlmSignal::kTpmRateLimit);
  if (Search(UsageLimitCodePattern(), message) || Search(UsageLimitWordPattern(), message)) {
    signals.insert(LlmSignal::kUsageLimit);
  }
  if (Search(CreditsCodePattern(), message) || Search(CreditsWordPattern(), message)) {
    signals.insert(LlmSignal::kCreditsExhausted);
  }
  if (Search(AbortPattern(), message) || Search(TransientTimeoutPattern(), message) ||
      Search(ChromiumTimeoutPattern(), message) || Search(TimeoutCodePattern(), message)) {
    facts.timeout = true;
  }
  if (Search(ConnectionErrorPattern(), message) || Search(TransientNetworkPattern(), message) ||
      Search(StreamDisconnectPattern(), message) || Search(ChromiumNetworkPattern(), message)) {
    signals.insert(LlmSignal::kNetwork);
  }
  if (Search(StreamIntervalTimeoutPattern(), message)) {
    signals.insert(LlmSignal::kStreamIntervalTimeout);
  }
  if (Search(EmptyResponsePattern(), message)) signals.insert(LlmSignal::kEmptyResponse);
  if (IsImageLimitMessage(message)) signals.insert(LlmSignal::kImageLimit);
  if (Search(InvalidRequestPattern(), message)) signals.insert(LlmSignal::kInvalidRequest);
  if (Search(InvalidArgumentPattern(), message)) signals.insert(LlmSignal::kInvalidArgument);
  if (IsRequestTooLargeMessage(message)) signals.insert(LlmSignal::kRequestTooLarge);
  if (IsContextOverflowMessage(message)) signals.insert(LlmSignal::kContextOverflow);
  const bool has_structured_error = facts.http_status != 0;
  if (!has_structured_error && Search(ContentFilterPattern(), message)) {
    signals.insert(LlmSignal::kContentFilter);
  }
}

std::string Sanitize(const std::string& message) {
  return message.size() > kMaxMessageChars ? message.substr(0, kMaxMessageChars) : message;
}

}  // namespace

bool IsProviderRefusalMessage(const std::string& message) {
  if (message.empty()) return false;
  return SearchAny(RefusalPatterns(), message);
}

bool IsIncompleteStreamMessage(const std::string& message) {
  return !message.empty() && Search(IncompleteStreamPattern(), message);
}

bool IsImageLimitMessage(const std::string& message) {
  return !message.empty() && Search(ImageLimitPattern(), message);
}

bool IsRequestTooLargeMessage(const std::string& message) {
  // The missing-stop_reason diagnostics are counts and timings; a count of 413 is not a 413.
  if (IsIncompleteStreamMessage(message)) return false;
  return !message.empty() && SearchAny(RequestTooLargePatterns(), message);
}

bool IsContextOverflowMessage(const std::string& message) {
  return !message.empty() && SearchAny(ContextOverflowPatterns(), message);
}

bool IsMediaContentRejectionMessage(const std::string& message) {
  if (message.empty()) return false;
  if (Search(MediaCountLimitPattern(), message)) return false;
  if (IsContextOverflowMessage(message)) return false;
  if (IsRequestTooLargeMessage(message)) return false;
  return SearchAny(MediaContentRejectionPatterns(), message);
}

NormalizedLlmError NormalizeLlmError(const std::string& message, int http_status, bool aborted,
                                     bool finish_reason_length) {
  NormalizedLlmError normalized;
  LlmErrorFacts& facts = normalized.facts;
  normalized.message = Sanitize(message);
  facts.explicit_abort = aborted;
  if (finish_reason_length) facts.signals.insert(LlmSignal::kLength);
  if (http_status >= 100 && http_status <= 599) facts.http_status = http_status;

  if (IsProviderRefusalMessage(normalized.message)) {
    facts.signals.insert(LlmSignal::kRefusal);
    facts.signals.insert(LlmSignal::kContentFilter);
    return normalized;
  }
  if (IsIncompleteStreamMessage(normalized.message)) {
    // Counts and millisecond timings in the diagnostics look like status codes (429, 1008, 2066,
    // ...); keep only the structural signal.
    facts.signals.insert(LlmSignal::kIncompleteStream);
    return normalized;
  }
  ApplyMessageSignals(normalized.message, facts);
  // applyNumericSignals: a 402 is an exhausted balance, and a 429 that names a TPM provider code is
  // a short-term throttle rather than quota exhaustion.
  if (facts.http_status == 402) facts.signals.insert(LlmSignal::kCreditsExhausted);
  if (facts.http_status == 429 && Search(TpmCodePattern(), normalized.message)) {
    facts.signals.insert(LlmSignal::kTpmRateLimit);
  }
  if (Search(TimeoutCodePattern(), normalized.message)) facts.timeout = true;
  return normalized;
}

bool HasSignal(const LlmErrorFacts& facts, LlmSignal signal) {
  return facts.signals.count(signal) != 0;
}

LlmMetricKind ToMetricErrorKind(const LlmErrorFacts& facts) {
  if (facts.explicit_abort) return LlmMetricKind::kAbort;
  if (HasSignal(facts, LlmSignal::kRefusal)) return LlmMetricKind::kContentFilter;
  if (HasSignal(facts, LlmSignal::kCreditsExhausted)) return LlmMetricKind::kCreditsExhausted;
  if (HasSignal(facts, LlmSignal::kUsageLimit)) return LlmMetricKind::kUsageLimit;
  if (HasSignal(facts, LlmSignal::kTpmRateLimit)) return LlmMetricKind::kTpmRateLimited;
  if (facts.timeout && facts.http_status == 529) return LlmMetricKind::kOverloaded;
  if (facts.timeout) return LlmMetricKind::kTimeout;
  if (HasSignal(facts, LlmSignal::kContentFilter)) return LlmMetricKind::kContentFilter;
  if (HasSignal(facts, LlmSignal::kEmptyResponse)) return LlmMetricKind::kEmptyResponse;
  if (HasSignal(facts, LlmSignal::kLength)) return LlmMetricKind::kLength;
  const int status = facts.http_status;
  if (status == 408) return LlmMetricKind::kTimeout;
  if (status == 429) return LlmMetricKind::kRateLimited;
  if (status == 401 || status == 403) return LlmMetricKind::kAuth;
  if (status == 404) return LlmMetricKind::kNotFound;
  if (status >= 400 && status < 500) return LlmMetricKind::kBadRequest;
  if (status == 529 || HasSignal(facts, LlmSignal::kOverloaded)) return LlmMetricKind::kOverloaded;
  if (HasSignal(facts, LlmSignal::kNetwork)) return LlmMetricKind::kNetwork;
  if (status >= 500 || HasSignal(facts, LlmSignal::kServerError)) {
    return LlmMetricKind::kServerError;
  }
  return LlmMetricKind::kUnknown;
}

const char* MetricKindName(LlmMetricKind kind) {
  switch (kind) {
    case LlmMetricKind::kAbort:
      return "abort";
    case LlmMetricKind::kTimeout:
      return "timeout";
    case LlmMetricKind::kRateLimited:
      return "rate_limited";
    case LlmMetricKind::kTpmRateLimited:
      return "tpm_rate_limited";
    case LlmMetricKind::kUsageLimit:
      return "usage_limit";
    case LlmMetricKind::kCreditsExhausted:
      return "credits_exhausted";
    case LlmMetricKind::kAuth:
      return "auth";
    case LlmMetricKind::kBadRequest:
      return "bad_request";
    case LlmMetricKind::kNotFound:
      return "not_found";
    case LlmMetricKind::kContentFilter:
      return "content_filter";
    case LlmMetricKind::kServerError:
      return "server_error";
    case LlmMetricKind::kOverloaded:
      return "overloaded";
    case LlmMetricKind::kNetwork:
      return "network";
    case LlmMetricKind::kEmptyResponse:
      return "empty_response";
    case LlmMetricKind::kReplyLoop:
      return "reply_loop";
    case LlmMetricKind::kLength:
      return "length";
    case LlmMetricKind::kUnknown:
      return "unknown";
  }
  return "unknown";
}

bool IsNonPlatformFailureKind(LlmMetricKind kind) {
  switch (kind) {
    case LlmMetricKind::kReplyLoop:
    case LlmMetricKind::kContentFilter:
    case LlmMetricKind::kEmptyResponse:
    case LlmMetricKind::kLength:
      return true;
    default:
      return false;
  }
}

const char* NonPlatformFailureKindName(LlmMetricKind kind) {
  return IsNonPlatformFailureKind(kind) ? MetricKindName(kind) : nullptr;
}

}  // namespace mcode::agent_core
