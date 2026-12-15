#include "protocol/runtime.h"

#include "shared/strings.h"

namespace mcode::protocol {

const char* PermissionModeName(PermissionMode mode) {
  switch (mode) {
    case PermissionMode::kSmart:
      return "smart";
    case PermissionMode::kFull:
      return "full";
    case PermissionMode::kOff:
      return "off";
  }
  return "smart";
}

bool ParsePermissionMode(const std::string& text, PermissionMode& out) {
  if (text == "smart") {
    out = PermissionMode::kSmart;
    return true;
  }
  if (text == "full") {
    out = PermissionMode::kFull;
    return true;
  }
  if (text == "off") {
    out = PermissionMode::kOff;
    return true;
  }
  return false;
}

const char* ThinkingLevelName(ThinkingLevel level) {
  switch (level) {
    case ThinkingLevel::kOff:
      return "off";
    case ThinkingLevel::kMinimal:
      return "minimal";
    case ThinkingLevel::kLow:
      return "low";
    case ThinkingLevel::kMedium:
      return "medium";
    case ThinkingLevel::kHigh:
      return "high";
    case ThinkingLevel::kXHigh:
      return "xhigh";
  }
  return "off";
}

const char* HookEventName(HookEvent event) {
  switch (event) {
    case HookEvent::kSessionStart:
      return "SessionStart";
    case HookEvent::kSessionEnd:
      return "SessionEnd";
    case HookEvent::kUserPromptSubmit:
      return "UserPromptSubmit";
    case HookEvent::kPreToolUse:
      return "PreToolUse";
    case HookEvent::kPostToolUse:
      return "PostToolUse";
    case HookEvent::kMessageComplete:
      return "MessageComplete";
    case HookEvent::kStreamChunk:
      return "StreamChunk";
    case HookEvent::kStreamChunkThreshold:
      return "StreamChunkThreshold";
  }
  return "SessionStart";
}

bool ParseHookEvent(const std::string& text, HookEvent& out) {
  const std::string lower = shared::ToLower(text);
  if (lower == "sessionstart" || lower == "session_start") {
    out = HookEvent::kSessionStart;
    return true;
  }
  if (lower == "sessionend" || lower == "session_end" || lower == "stop") {
    out = HookEvent::kSessionEnd;
    return true;
  }
  if (lower == "userpromptsubmit" || lower == "user_prompt_submit") {
    out = HookEvent::kUserPromptSubmit;
    return true;
  }
  if (lower == "pretooluse" || lower == "pre_tool_use") {
    out = HookEvent::kPreToolUse;
    return true;
  }
  if (lower == "posttooluse" || lower == "post_tool_use") {
    out = HookEvent::kPostToolUse;
    return true;
  }
  if (lower == "messagecomplete" || lower == "message_complete") {
    out = HookEvent::kMessageComplete;
    return true;
  }
  if (lower == "streamchunk" || lower == "stream_chunk") {
    out = HookEvent::kStreamChunk;
    return true;
  }
  if (lower == "streamchunkthreshold" || lower == "stream_chunk_threshold") {
    out = HookEvent::kStreamChunkThreshold;
    return true;
  }
  return false;
}

const char* ProtocolErrorCodeName(ProtocolErrorCode code) {
  switch (code) {
    case ProtocolErrorCode::kInvalidRequest:
      return "INVALID_REQUEST";
    case ProtocolErrorCode::kNotFound:
      return "NOT_FOUND";
    case ProtocolErrorCode::kPermissionDenied:
      return "PERMISSION_DENIED";
    case ProtocolErrorCode::kConflict:
      return "CONFLICT";
    case ProtocolErrorCode::kTimeout:
      return "TIMEOUT";
    case ProtocolErrorCode::kAborted:
      return "ABORTED";
    case ProtocolErrorCode::kRuntimeUnavailable:
      return "RUNTIME_UNAVAILABLE";
    case ProtocolErrorCode::kInternal:
      return "INTERNAL";
    case ProtocolErrorCode::kUsageLimitExceeded:
      return "USAGE_LIMIT_EXCEEDED";
    case ProtocolErrorCode::kInternalError:
      return "INTERNAL_ERROR";
    case ProtocolErrorCode::kLlmCreditsExhausted:
      return "LLM_CREDITS_EXHAUSTED";
    case ProtocolErrorCode::kLlmRateLimited:
      return "LLM_RATE_LIMITED";
    case ProtocolErrorCode::kLlmAuthError:
      return "LLM_AUTH_ERROR";
    case ProtocolErrorCode::kLlmUpstreamError:
      return "LLM_UPSTREAM_ERROR";
    case ProtocolErrorCode::kLlmMigrationError:
      return "LLM_MIGRATION_ERROR";
    case ProtocolErrorCode::kSafetyUnavailable:
      return "SAFETY_UNAVAILABLE";
    case ProtocolErrorCode::kSafetySensitive:
      return "SAFETY_SENSITIVE";
    case ProtocolErrorCode::kCorruptedThinking:
      return "CORRUPTED_THINKING";
  }
  return "INTERNAL";
}

bool IsKnownEffort(const std::string& text) {
  return text == "default" || text == "low" || text == "medium" || text == "high" ||
         text == "xhigh" || text == "max";
}

}  // namespace mcode::protocol
