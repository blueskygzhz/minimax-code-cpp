#pragma once

// The segment compaction profile (spec 10, 11): background segment rebuilds that run beside the
// Turn, prefix-replacement commits at the Turn start and at a hard-line request, a bounded wait for
// a rebuild only over the input limit, and a hand-over to the default compaction otherwise. Mirrors
// packages/local-runtime-v2/src/service/turn-system/compaction/segment/coordinator/*.ts.
//
// Process memory only: a result is dropped when the process ends (spec 11.7). The emergency
// rebuild, context reset, manual compaction and idle trace are ported in reduced form: the rebuild
// makes no model call and has no per-level replacement (applyRebuildLevel/fit.ts are not ported),
// and the idle trace is traced when the host asks for it rather than by a timer of its own.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "agent-modules/segment-compaction/budget.h"
#include "agent-modules/segment-compaction/rebuild.h"
#include "agent-runtime/provider.h"
#include "agent-runtime/types.h"

namespace mcode::agent_modules::segment_compaction {

// The model a segment rebuild calls: the Turn's model and the provider that serves it. The
// provider is shared because a background rebuild outlives the call that started it.
struct SegmentRoute {
  agent_runtime::ModelConfig model;
  std::shared_ptr<agent_runtime::Provider> provider;
  // Only routes whose host explicitly allows sharing may reuse the main request prefix.
  bool shared_prefix_allowed = false;
};

// One model call the profile decides about: the Turn, its context as the call sees it, and what
// the provider said about the previous request.
struct SegmentCall {
  std::string session_id;
  std::string turn_id;
  const agent_runtime::Context* context = nullptr;
  SegmentRoute route;
  // The provider rejected the previous request for its size (recovery, spec 10.5).
  bool recovery = false;
  // Set by the user (stop) or the host; ends a bounded wait early.
  const std::atomic<bool>* cancel = nullptr;
  // EndTurn only: the Turn completed (not stopped or failed); a completed Turn ends the limit of an
  // emergency rebuild's segment (spec 3.5).
  bool turn_completed = false;
};

enum class SegmentOutcomeKind {
  // Send the request now (with the replaced history when `replaced`).
  kContinue,
  // Hand the request to the default compaction (spec 10.5); it runs on `messages`.
  kDefault,
};

struct SegmentOutcome {
  SegmentOutcomeKind kind = SegmentOutcomeKind::kContinue;
  // A segment commit replaced the history of this call; `messages` is the new history.
  bool replaced = false;
  std::vector<agent_runtime::Message> messages;
  // Why the default compaction runs (kDefault), as traced.
  std::string reason;
  // What is left of the foreground limit for the default compaction (kDefault).
  std::optional<std::int64_t> time_limit_ms;
  // Token estimates of the replacement (replaced only).
  std::int64_t tokens_before = 0;
  std::int64_t tokens_after = 0;
};

// One trace event of the profile (the payload the reference traces as bunny.compaction).
struct SegmentTraceEvent {
  std::string session_id;
  std::string turn_id;
  std::string trigger;
  std::string outcome;
  std::string reason;
  bool background = false;
  std::optional<std::size_t> covered_count;
  std::optional<std::int64_t> failure_count;
  std::optional<std::int64_t> duration_ms;
  // Emergency records only (spec 12.1, 12.3): the handling, its failure class and level, what it
  // ended as, and why it could not be made. `event` is the reference's trace name; the profile's own
  // steps carry "bunny.compaction", an emergency handling "bunny.emergency".
  std::string event = "bunny.compaction";
  std::string action;
  std::string category;
  std::string level;
  std::string result;
  std::string failure_reason;
  std::optional<int> error_code;
  bool affinity_rotated = false;
};

// One product metric of a handling (spec 12.3): `bunny_emergency_rebuild_total`, whose labels are
// enums only. The host counts it; this port keeps no registry.
struct SegmentMetricEvent {
  std::string name;
  std::string session_id;
  std::string turn_id;
  std::string category;
  std::string action;
  std::string level;
  std::string result;
};

// A manual compaction (spec 12): the whole active history rebuilt as one segment at once.
struct ManualCompaction {
  std::vector<agent_runtime::Message> messages;
  std::int64_t tokens_before = 0;
  std::int64_t tokens_after = 0;
};

// A user's context reset (context reset spec 4 to 7): the history becomes one handoff header.
struct ContextReset {
  std::vector<agent_runtime::Message> messages;
  std::size_t messages_before = 0;
  std::int64_t tokens_before = 0;
  std::int64_t tokens_after = 0;
};

// A provider error that is about to end a Turn (the turn-failure hook of the Turn).
//
// `kind` is Pi's `PiTurnFailure`: a provider error, an afterLlmCall hook's `fail`, or a hook that
// threw. Every kind but the first carries no provider status; its words name the failure.
enum class SegmentFailureKind { kProviderError, kResponseRejected, kHookError };

struct SegmentFailure {
  std::string session_id;
  std::string turn_id;
  SegmentFailureKind kind = SegmentFailureKind::kProviderError;
  // The failed response (provider error).
  const agent_runtime::AssistantMessage* message = nullptr;
  // The transport failed before a status line (HTTP status 0), which the reference reads as a
  // network failure (`APICallError` without `statusCode`). A reply-loop trip is not one.
  bool transport_failure = false;
  // kResponseRejected: the stable reason the hook failed the response with.
  // kHookError: the error text.
  std::string reason;
  // False when a recovery would be refused: the Turn used up its recoveries.
  bool recoverable = true;
  // Set by the user (stop) or the host: a stopped Turn takes its failure as it is.
  const std::atomic<bool>* cancel = nullptr;
};

// One idle state change of a Session (bunny.idle, spec 17): `idle` once the Session stays without
// a Turn for idle_trace_ms, `resumed` when the next Turn begins after that.
struct SegmentIdleEvent {
  std::string session_id;
  std::string phase;  // "idle" or "resumed"
  std::int64_t idle_ms = 0;
  std::optional<std::int64_t> segment_growth_tokens;
  std::optional<std::int64_t> segment_growth_messages;
  bool continued = false;
};

// The failure classes the emergency rebuild handles (spec 2.4), one per row of the reference's
// table (turn-failure-classification.ts PROVIDER_CATEGORIES, plus the host's own rows).
enum class FailureCategory {
  kSafety,
  kContextOverflow,
  kImageLimit,
  kRequestTooLarge,
  kIncompleteStream,
  kEmptyResponse,
  kBadRequest,
  kServerError,
  kUnknown,
  // The host's own steps around a model request (an afterLlmCall rejection or a hook that threw).
  kHostInternal,
  kOutputLimitExhausted,
};

// What the rebuild replaces (spec 4.4).
enum class RebuildLevel { kStandard, kImage, kTight, kSafety, kNone };

struct FailureClassification {
  FailureCategory category = FailureCategory::kUnknown;
  RebuildLevel level = RebuildLevel::kTight;
  // Resend the failed request once before rebuilding (spec 2.4, 3.4).
  bool resend_first = false;
  // At most 200 characters of the failure's own words (spec 5.1).
  std::string excerpt;
};

// The classification of a failed response, or nullopt when the emergency rebuild does not handle it:
// environmental failures (transport, auth, not found, rate limit, overload, spec 2.2) and every
// other failure, which end the Turn as they do today.
std::optional<FailureClassification> ClassifyFailure(const SegmentFailure& failure);

// The category as a trace names it (`server_error`, `context_overflow`, ...).
const char* FailureCategoryName(FailureCategory category);
// The level as a trace names it (`standard`, `image`, `tight`, `safety`).
const char* RebuildLevelName(RebuildLevel level);

struct CoordinatorOptions {
  // The host hands this Session over on the segment profile.
  bool profile_enabled = true;
  // The background-compaction switch (spec 13.1); off turns the profile off.
  bool background_compaction = true;
  // Clock in Unix ms; the wall clock when unset.
  std::function<std::int64_t()> now_ms;
  // After 1, 2 and 3 or more consecutive failures, the next background attempt waits this long.
  std::vector<std::int64_t> retry_delays_ms = {60000, 300000, 900000};
  // A Turn over the input limit waits this long for the rebuild, then hands over (spec 2.6).
  std::int64_t foreground_wait_ms = 120000;
  // The whole wait of such a Turn, the default compaction included.
  std::int64_t foreground_limit_ms = 180000;
  std::function<void(const SegmentTraceEvent&)> trace;
  // The product metric of each handling (spec 12.3), counted by the host.
  std::function<void(const SegmentMetricEvent&)> metric;
  // The emergency rebuild switch (spec 13.1). Once a Turn's request is rejected for its size, the
  // segment is rebuilt without a model call, once per Turn, before the default compaction is asked.
  bool emergency_rebuild = true;
  // The idle time after which `idle` is traced (background.ts IDLE_TRACE_MS).
  std::int64_t idle_trace_ms = 270000;
  std::function<void(const SegmentIdleEvent&)> idle_trace;
};

class SegmentCompactionCoordinator {
 public:
  explicit SegmentCompactionCoordinator(CoordinatorOptions options = {});
  // Aborts the background rebuilds still running and joins them.
  ~SegmentCompactionCoordinator();

  SegmentCompactionCoordinator(const SegmentCompactionCoordinator&) = delete;
  SegmentCompactionCoordinator& operator=(const SegmentCompactionCoordinator&) = delete;

  // The before-LLM decision (spec 11.5, 11.9, 2.6). nullopt when the profile is off for the
  // Session, in which case the default path decides alone.
  std::optional<SegmentOutcome> BeforeLlm(const SegmentCall& call);

  // What a failed request of a Turn does (onTurnFailing, spec 3.4 to 3.6). kResend repeats the
  // failed request as it was, once per Turn. kRebuild asks for the emergency rebuild: the next
  // call of the Turn makes it through BeforeLlm with `recovery` set. kRestore ends the Turn with
  // the failure the rebuild's recovery replaced, for a retry that failed for a reason of the
  // host's own. kContinue leaves the failure to end the Turn, as it does without the profile.
  enum class FailureAction { kContinue, kResend, kRebuild, kRestore };
  FailureAction OnTurnFailure(const SegmentFailure& failure);

  // The Turn ended: starts a background rebuild when the history is over the soft line, or when
  // old tool results are past the byte watermark (spec 11.1, 10.2).
  void EndTurn(const SegmentCall& call);

  // Drops the in-flight and ready results of the Session (spec 11.7).
  void DiscardPending(const std::string& session_id, const std::string& reason,
                      const std::string& turn_id = "");

  // Diagnostics of one Session.
  struct Inspection {
    std::int64_t failures = 0;
    bool retry_waiting = false;
    bool in_flight = false;
    bool ready = false;
    std::uint64_t generation = 0;
    std::string segment_id;
  };
  Inspection Inspect(const std::string& session_id);

  // Waits until the Session has no background rebuild in flight.
  void Settle(const std::string& session_id);

  // A user's context reset of the Session: the history of `call` becomes one header (no model call).
  // `unreplied` names the user messages no reply followed; nullopt when they cannot be read. The
  // host supplies the IDs and previews, which the port does not keep.
  ContextReset ResetContext(const SegmentCall& call,
                            const std::optional<std::vector<ResetUnrepliedMessage>>& unreplied);

  // Manual /compact (spec 12): the whole history of `call`, which must hold `expected_message_count`
  // records, is rebuilt at once and committed when it fits. nullopt when the profile is off, the
  // count differs, or the rebuild cannot be committed (the default compaction then runs).
  std::optional<ManualCompaction> CompactManual(const SegmentCall& call,
                                                std::size_t expected_message_count);

  // Traces `idle` for the Session when it has been without a Turn for idle_trace_ms. The host calls
  // it while idle: the port runs no timer of its own.
  void CheckIdle(const std::string& session_id);

  // E, S, B, G and the profile's hard line and input limit for a route and its system layer.
  SegmentCompactionTokenBudget Budget(const SegmentRoute& route, const std::string& system_prompt,
                                      const std::vector<agent_runtime::ToolSpec>& tools) const;

 private:
  struct Snapshot {
    std::string system_prompt;
    std::vector<agent_runtime::ToolSpec> tools;
  };

  // A rebuilt segment, ready to be committed at a commit point.
  struct Generated {
    std::string segment_id;
    std::string prior_segment_id;
    std::string trigger;
    std::size_t covered_count = 0;
    std::string covered_digest;
    // The replacement of the covered range: the header, then the retained recent turns.
    std::vector<agent_runtime::Message> prefix;
  };

  struct GenerateInput {
    std::string session_id;
    std::vector<agent_runtime::Message> covered;
    SegmentRoute route;
    // Captured main request snapshot; absent unless a main request context was observed.
    std::optional<Snapshot> shared_snapshot;
    std::string trigger;
    std::int64_t summary_budget = 0;
    std::int64_t recent_budget = 0;
    std::int64_t started_ms = 0;
  };

  struct Job {
    std::string session_id;
    std::string turn_id;
    std::string trigger;
    GenerateInput input;
    bool force = false;
    std::uint64_t generation = 0;
    std::string prior_segment_id;
    std::atomic<bool> abort{false};
    bool done = false;  // guarded by the coordinator's mutex
  };

  struct State {
    std::string segment_id;  // empty before the first commit of this process
    std::int64_t failures = 0;
    std::optional<std::int64_t> retry_at_ms;
    std::uint64_t generation = 0;
    std::shared_ptr<Job> in_flight;
    std::optional<Generated> ready;
    std::optional<SegmentRoute> last_route;
    // System prompt and tools captured from the latest BeforeLlm main request.
    std::optional<Snapshot> captured_snapshot;
    std::string current_turn;
    // Index of the running Turn's first record in the active history.
    std::size_t turn_start = 0;
    std::string turn_start_replaced;
    // Records at the head of the active history the last commit wrote (header and retained text).
    std::size_t segment_prefix_length = 0;
    // The idle trace (10.3): armed when a Turn ends, traced once, ended when the next Turn begins.
    std::optional<std::int64_t> last_turn_ended_ms;
    bool idle_armed = false;
    bool idle_traced = false;
    std::optional<std::pair<std::int64_t, std::int64_t>> idle_growth;  // tokens, messages
    // The segment an emergency rebuild opened while no Turn has succeeded since (3.5), and the Turn
    // whose one emergency rebuild was made or refused (3.5).
    std::string emergency_segment_id;
    std::string emergency_turn;
    // Where the Turn's handling stands (turn.ts Phase). `kUnmade` is a rebuild the Turn's request
    // could not make: its retry fails on purpose, and the Turn reports the failure it replaced.
    enum class EmergencyPhase { kIdle, kRebuilding, kUnmade, kRebuilt };
    EmergencyPhase emergency_phase = EmergencyPhase::kIdle;
    // The handling the Turn's failure asked for, traced once its result is known (12.1): a rebuild
    // settles with the Turn, a resend the moment the repeated request starts.
    bool emergency_open = false;
    std::int64_t emergency_started_ms = 0;
    FailureCategory emergency_category = FailureCategory::kUnknown;
    RebuildLevel emergency_level = RebuildLevel::kTight;
    // A rebuild that committed rotated the session identifier the provider sees (9.1).
    bool emergency_affinity_rotated = false;
    // The Turn whose one resend of a failed request was asked for (3.4).
    std::string resent_turn;
    // That resend has not been accounted for yet: the next request the profile is asked about that
    // does not repeat the failure means it recovered (12.1).
    bool resend_pending = false;
  };

  struct Decision {
    bool hand_over = false;
    std::string reason;
    std::optional<std::int64_t> time_limit_ms;
  };

  enum class CommitState { kNone, kReplaced, kRejected };

  struct Prepared {
    enum class Kind { kReady, kRejected, kDeferred };
    Kind kind = Kind::kRejected;
    std::string reason;
    std::vector<agent_runtime::Message> messages;
  };

  bool ProfileOn() const;
  std::int64_t Now() const;
  State& StateOf(const std::string& session_id);
  void Trace(const std::string& session_id, const std::string& turn_id, const std::string& trigger,
             const std::string& outcome, const std::string& reason, bool background,
             std::optional<std::size_t> covered_count = std::nullopt,
             std::optional<std::int64_t> failure_count = std::nullopt,
             std::optional<std::int64_t> duration_ms = std::nullopt);

  std::int64_t Measure(const std::vector<agent_runtime::Message>& messages,
                       const Snapshot& snapshot) const;

  bool RetryWaiting(const State& state) const;
  void RecordFailure(State& state);
  void ClearFailures(State& state) const;

  void StartBackground(const std::string& session_id, State& state, const std::string& turn_id,
                       const std::string& trigger, const SegmentRoute& route, bool cover_before,
                       bool force, const std::vector<agent_runtime::Message>& history,
                       const Snapshot& snapshot);
  void RunJob(std::shared_ptr<Job> job);
  void FinishJob(State& state, const std::shared_ptr<Job>& job);
  void ReapFinished();

  void DiscardLocked(State& state, const std::string& session_id, const std::string& reason,
                     const std::string& turn_id);
  // Commits a segment rebuilt without a model call over the call's history (emergency rebuild, 4).
  // False, with `reason` set, when the rebuild is not made; `history` is replaced only when true.
  bool EmergencyRebuild(State& state, const SegmentCall& call, const Snapshot& snapshot,
                        std::vector<agent_runtime::Message>& history, std::string& reason);
  // One handling as it is traced and counted (EmergencyRecord, spec 12.1).
  struct EmergencyRecord {
    std::string action;
    FailureCategory category = FailureCategory::kUnknown;
    RebuildLevel level = RebuildLevel::kTight;
    std::optional<int> error_code;
    std::int64_t started_ms = 0;
    bool affinity_rotated = false;
    std::string result;
    std::string failure_reason;
  };
  // Traces the record and counts its metric; every field is an enum, never provider text.
  void Report(const std::string& session_id, const std::string& turn_id,
              const EmergencyRecord& record);

  void EmitIdle(const SegmentIdleEvent& event) const;
  // Ends the idle trace when the Session's next Turn begins; traces `resumed` if it was traced idle.
  void EndIdleTrace(State& state, const std::string& session_id);
  void RejectPending(State& state, const std::string& session_id, const std::string& reason,
                     const std::string& turn_id);

  // The checkpoint request of one covered range and its answer (checkpoint-request.ts). Runs
  // without the mutex: it blocks on the model.
  static Generated Generate(const GenerateInput& input, const std::atomic<bool>* abort);
  Generated GenerateUnlocked(std::unique_lock<std::mutex>& lock, const GenerateInput& input,
                             const std::atomic<bool>* abort);

  // Whether the covered prefix of `active` is still the one `generated` was built from.
  std::optional<std::string> PrefixConflict(const Generated& generated, const State& state,
                                            const std::vector<agent_runtime::Message>& active) const;

  // The size and fit checks of a candidate replacement (commit.ts prepareCommit). `limit` is the
  // synchronous limit; without it the background rules apply (80% of S, no growth).
  Prepared PrepareCommit(const Generated& generated,
                         const std::vector<agent_runtime::Message>& active,
                         std::int64_t extra_tokens, const SegmentRoute& route,
                         const Snapshot& snapshot, std::optional<std::int64_t> limit,
                         bool commit_tail_over_soft_line,
                         std::optional<std::int64_t> current_tokens) const;
  void CommitDone(State& state, const std::string& session_id, const std::string& turn_id,
                  const Generated& generated, bool background);
  void ReplaceHistory(State& state, std::vector<agent_runtime::Message>& history,
                      std::vector<agent_runtime::Message> replacement) const;

  bool TurnStartCommit(State& state, const std::string& session_id, const std::string& turn_id,
                       const SegmentRoute& route, const Snapshot& snapshot,
                       std::vector<agent_runtime::Message>& history);
  CommitState CommitReadyInTurn(State& state, const std::string& session_id,
                                const std::string& turn_id, const SegmentRoute& route,
                                const Snapshot& snapshot,
                                std::vector<agent_runtime::Message>& history,
                                std::int64_t hard_line);
  Decision OverHardLine(State& state, const SegmentCall& call, const Snapshot& snapshot,
                        const std::string& trigger, bool initial,
                        std::vector<agent_runtime::Message>& history, bool& replaced,
                        const SegmentCompactionTokenBudget& budget);
  Decision OverInputLimit(std::unique_lock<std::mutex>& lock, State& state, const SegmentCall& call,
                          const Snapshot& snapshot, const std::string& trigger,
                          std::vector<agent_runtime::Message>& history, bool& replaced,
                          const SegmentCompactionTokenBudget& budget);
  std::optional<Decision> MergeReadyIntoHardLine(std::unique_lock<std::mutex>& lock, State& state,
                                                 const SegmentCall& call, const Snapshot& snapshot,
                                                 const std::string& trigger,
                                                 std::vector<agent_runtime::Message>& history,
                                                 bool& replaced, std::int64_t started_ms,
                                                 const SegmentCompactionTokenBudget& budget);
  Decision HandOverAfterWait(const SegmentCall& call, const std::string& trigger,
                             std::int64_t started_ms, const std::string& reason);
  void WaitForRebuild(std::unique_lock<std::mutex>& lock, State& state,
                      const std::atomic<bool>* cancel, std::int64_t ms);
  std::int64_t WaitLeft(std::int64_t started_ms) const;

  CoordinatorOptions options_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::map<std::string, State> sessions_;
  std::vector<std::pair<std::thread, std::shared_ptr<Job>>> threads_;
};

}  // namespace mcode::agent_modules::segment_compaction
