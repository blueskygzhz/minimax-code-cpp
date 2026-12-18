#pragma once

// Delegated agents: the status vocabulary, snapshot and stop receipt the ACP
// `mcode/session/delegation/*` surface reports, plus the transcript page the
// `transcript` method projects. Mirrors packages/tui/src/runtime/port.ts
// (TuiDelegatedAgent, TuiDelegationSnapshot, TuiDelegationStopReceipt) and the
// normalisation of packages/tui/src/runtime/delegation.ts.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent-runtime/types.h"

namespace mcode::agent_modules::subagent {

// TuiDelegatedAgentStatus
enum class AgentStatus {
  kQueued,
  kRunning,
  kWaiting,
  kCompleted,
  kFailed,
  kStopped,
  kUnknown,
};

const char* StatusName(AgentStatus status);

// Which user decision a delegated Session is blocked on
// (TuiDelegatedWaitingReason); `waiting` only ever carries one.
enum class WaitingReason { kNone, kQuestionnaire, kPermission };

const char* WaitingReasonName(WaitingReason reason);

// `normalizeDelegatedAgentStatus`: the Session status string of the Runtime,
// folded onto the seven reportable states.
AgentStatus NormalizeStatus(const std::string& status);

// `isActiveTuiDelegatedAgent`: queued, running or waiting.
bool IsActiveStatus(AgentStatus status);

// `isIdleTuiDelegatedAgentStatus`: a derived status an idle Session produces.
bool IsIdleStatus(AgentStatus status);

// TuiDelegatedAgent
struct Member {
  std::string session_id;
  std::string parent_session_id;
  std::string agent_name;
  std::string task;
  AgentStatus status = AgentStatus::kUnknown;
  WaitingReason waiting_reason = WaitingReason::kNone;
  std::int64_t created_at_ms = 0;
  std::int64_t updated_at_ms = 0;
  std::string error_message;
};

nlohmann::json MemberJson(const Member& member);

// TuiDelegationStopReceipt
struct StopReceipt {
  std::string root_session_id;
  std::optional<std::string> target_session_id;
  bool root_stopped = false;
  std::vector<std::string> stopped_session_ids;
  std::vector<std::string> active_session_ids;
  std::vector<std::string> failed_session_ids;
};

nlohmann::json ReceiptJson(const StopReceipt& receipt);

// One page of a Session's messages, newest window first-then-ascending as the
// reference's message repository returns it (messages/repo/drizzle.ts).
struct Page {
  std::vector<agent_runtime::Message> messages;
  bool has_more = false;
  std::string next_cursor;
};

// The id a message at `index` is addressed by, for a history whose records carry
// no stored ids: `<prefix><index>`.
std::string MessageId(std::size_t index, const std::string& prefix = "m");

// `listMessagePage`: the newest `limit` messages that end before `before` (an
// empty `before` reads the newest page), ascending. A `before` that names no
// message yields an empty page, as a missing query anchor does in the reference.
Page SliceMessages(const std::vector<agent_runtime::Message>& messages, std::size_t limit,
                   const std::string& before);

// The same window over records addressed by their own ids: `before` names a
// message id, and the page's cursor is the id of its oldest message.
struct EntryWindow {
  std::size_t first = 0;  // first index of the page in the history
  std::size_t last = 0;   // one past its last index
  bool has_more = false;
  std::string next_cursor;
};

EntryWindow SliceEntries(const std::vector<std::string>& ids, std::size_t limit,
                         const std::string& before);

// The role of a delegated Session, from the `agent_name` the task named:
// "explore", "worker", "verifier", or "other" for the primary aliases (main, mavis).
std::string RoleOf(const std::string& agent_name);

// Where a child Agent's model came from, in the order ChooseChildModel applies them.
enum class ModelSource { kTask, kSubagentModel, kParent };

// The reportable name: "task", "subagentModel" or "parent".
const char* ModelSourceName(ModelSource source);

struct ChildModelChoice {
  std::string model;  // "provider/model", or "" when the parent has no model either
  ModelSource source = ModelSource::kParent;
};

// task model > config `subagentModel` > parent model. `subagentModel` only applies to the
// worker role; explore and verifier children keep the parent's model unless the task names one.
// Empty strings count as "not given".
ChildModelChoice ChooseChildModel(const std::string& role, const std::string& task_model,
                                  const std::string& subagent_model,
                                  const std::string& parent_model);

// One Turn's usage, attributed to the role of its Session: "coordinator" for a root Session,
// "worker" for a delegated child Session. `tokens` is the Turn's total token count.
struct TokenUsageRecord {
  std::string role;
  std::int64_t tokens = 0;
};

// Totals of one delegation tree. worker_share = worker / (coordinator + worker), 0 when both are 0.
struct DelegationTokens {
  std::int64_t coordinator_tokens = 0;
  std::int64_t worker_tokens = 0;
  double worker_share = 0.0;
};

DelegationTokens SummarizeDelegationTokens(const std::vector<TokenUsageRecord>& records);

}  // namespace mcode::agent_modules::subagent
