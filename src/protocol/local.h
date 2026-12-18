#pragma once

// Data model shared by the local CLI and its saved sessions. Mirrors
// packages/protocol/src/local.ts: no routes, clients or RPC envelopes, only the
// structures a headless Run reads and writes. Numeric enum values are kept so
// sessions written by the TypeScript runtime keep their meaning.

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

namespace mcode::protocol {

enum class SessionResultSyncState {
  kUnknown = 0,
  kReady = 1,
  kApproved = 2,
  kCompleted = 3,
  kFailed = 4,
};

enum class TurnContinuationState {
  kUnavailable = 0,
  kAvailable = 1,
  kRunning = 2,
  kWaitingForUser = 3,
};

enum class SessionActivityState {
  kIdle = 0,
  kRunning = 1,
  kWaitingForUser = 2,
  kScheduled = 3,
};

enum class SessionActivityKind {
  kTurn = 1,
  kQueuedMessages = 2,
  kBackgroundTask = 3,
  kTaskNotification = 4,
  kThreadGoal = 5,
  kTeamPlan = 6,
  kCronRun = 7,
  kCronSchedule = 8,
  kQuestionnaire = 9,
  kPermission = 10,
  kPausedQueue = 11,
};

enum class SessionTypeView {
  kBranch = 0,
  kRoot = 1,
};

enum class SessionStatusView {
  kIdle = 0,
  kStarted = 1,
  kError = 2,
  kAbort = 3,
};

enum class SessionInteractionModeView {
  kDefault = 0,
  kPlan = 1,
  kGoal = 2,
};

enum class SessionKind {
  kUnknown = 0,
  kConversation = 1,
  kTask = 2,
  kPeek = 3,
  kChannel = 4,
  kCron = 5,
};

// 'standard' | 'lightweight' — the two context modes of mcode.
enum class ContextMode { kStandard, kLightweight };

enum class PromptMode { kTui, kCoding, kWork };

// Terminal status of one exec Run. Mirrors ExecResultStatus in the headless
// contract.
enum class ExecStatus { kSucceeded, kFailed, kTimeout, kCancelled, kLimitExceeded };

const char* SessionStatusName(SessionStatusView value);
const char* SessionKindName(SessionKind value);
const char* ExecStatusName(ExecStatus value);
const char* ContextModeName(ContextMode value);
const char* PromptModeName(PromptMode value);

bool ParseContextMode(const std::string& text, ContextMode& out);
bool ParsePromptMode(const std::string& text, PromptMode& out);

struct ModelIdentity {
  std::string provider_id;
  std::string model_id;
  std::string variant;
};

// One saved Session. Persisted as `<session>/snapshot.json`.
struct SessionMetadata {
  int schema_version = 1;
  std::string session_id;
  std::string workspace_dir;
  std::string agent_name = "MiniMax Code";
  std::string title;
  SessionKind kind = SessionKind::kConversation;
  // Preserve absent kind metadata so lightweight root checks can fail closed;
  // the conversation default remains available to existing consumers.
  bool has_session_kind = true;
  SessionTypeView type = SessionTypeView::kRoot;
  SessionStatusView status = SessionStatusView::kStarted;
  SessionActivityState activity = SessionActivityState::kIdle;
  SessionInteractionModeView interaction_mode = SessionInteractionModeView::kDefault;
  ContextMode context_mode = ContextMode::kStandard;
  PromptMode prompt_mode = PromptMode::kTui;
  ModelIdentity model;
  std::int64_t created_at_ms = 0;
  std::int64_t updated_at_ms = 0;
  // Set for Sessions an ACP fork or side question created.
  std::string parent_session_id;
  // Delegated child Sessions only: where the child's model came from ("task", "subagentModel",
  // "parent") and the child's role ("explore", "worker", "verifier", "other"). Empty elsewhere.
  std::string model_source;
  std::string subagent_role;
};

nlohmann::json SessionMetadataToJson(const SessionMetadata& metadata);
bool SessionMetadataFromJson(const nlohmann::json& value, SessionMetadata& out,
                             std::string& error);

struct RunIds {
  std::string run_id;
  std::string session_id;
  std::string turn_id;
};

}  // namespace mcode::protocol
