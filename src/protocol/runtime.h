#pragma once

// In-process agent configuration and event data. Mirrors
// packages/protocol/src/runtime.ts: permission policy, thinking levels, hook
// events and the protocol error codes. Event enum values stay stable for
// session replay.

#include <cstdint>
#include <string>
#include <vector>

namespace mcode::protocol {

enum class PermissionPolicyType {
  kAlwaysAllow = 1,
  kAlwaysAsk = 2,
  kDeny = 3,
};

// `mcode exec --permission`: smart maps to the auto classifier, full to
// bypassPermissions, off disables permission checks.
enum class PermissionMode { kSmart, kFull, kOff };

const char* PermissionModeName(PermissionMode mode);
bool ParsePermissionMode(const std::string& text, PermissionMode& out);

enum class ThinkingLevel {
  kOff = 1,
  kMinimal = 2,
  kLow = 3,
  kMedium = 4,
  kHigh = 5,
  kXHigh = 6,
};

const char* ThinkingLevelName(ThinkingLevel level);

enum class ThinkingMode {
  kSwitchable = 1,
  kForcedOn = 2,
};

enum class HookEvent {
  kSessionStart = 1,
  kSessionEnd = 2,
  kUserPromptSubmit = 3,
  kPreToolUse = 4,
  kPostToolUse = 5,
  kMessageComplete = 6,
  kStreamChunk = 7,
  kStreamChunkThreshold = 8,
};

enum class HookType {
  kScript = 1,
  kPrompt = 2,
};

const char* HookEventName(HookEvent event);
bool ParseHookEvent(const std::string& text, HookEvent& out);

enum class ProtocolErrorCode {
  kInvalidRequest = 1,
  kNotFound = 2,
  kPermissionDenied = 3,
  kConflict = 4,
  kTimeout = 5,
  kAborted = 6,
  kRuntimeUnavailable = 7,
  kInternal = 8,
  kUsageLimitExceeded = 42212,
  kInternalError = 50001,
  kLlmCreditsExhausted = 50110,
  kLlmRateLimited = 50111,
  kLlmAuthError = 50112,
  kLlmUpstreamError = 50113,
  kLlmMigrationError = 50114,
  kSafetyUnavailable = 50200,
  kSafetySensitive = 50201,
  kCorruptedThinking = 60001,
};

const char* ProtocolErrorCodeName(ProtocolErrorCode code);

// Effort levels understood by --effort; a model advertises the subset it
// supports (see config/model_catalog.h).
bool IsKnownEffort(const std::string& text);

}  // namespace mcode::protocol
