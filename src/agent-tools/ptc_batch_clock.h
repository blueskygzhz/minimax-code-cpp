#pragma once

// The program wall clock shared by the run_code calls of one assistant reply. Mirrors upstream
// packages/agent-core/src/pi-turn-runner/ptc-tool-executor.ts (BatchClock, getClock, deadlineOf,
// pauseClockDuringAdmission, extendForChildTimeout). Every method takes the reading of the clock
// it needs, so the clock is deterministic under an injected time.

#include <cstdint>
#include <mutex>
#include <optional>

namespace mcode::agent_tools {

// Upstream PTC_MAX_WALL_CLOCK_MS: a batch never runs longer than this, counted from its start
// with admission pauses left out.
inline constexpr std::int64_t kPtcMaxWallClockMs = 3'600'000;
// Upstream CHILD_TIMEOUT_MARGIN_MS: room after a foreground Bash child's own timeout.
inline constexpr std::int64_t kPtcChildTimeoutMarginMs = 5'000;

// What a foreground Bash child extended the batch deadline by.
struct PtcWallClockExtension {
  std::int64_t remaining_ms = 0;           // time left before the extension
  std::int64_t extended_remaining_ms = 0;  // time left after it
  bool capped = false;                     // the one-hour maximum applied
};

class PtcBatchClock {
 public:
  // The batch starts at `started_ms` with the wall clock of the call that started it.
  PtcBatchClock(std::int64_t started_ms, std::int64_t wall_clock_ms);

  // A later run_code of the batch raises the wall clock to the larger value; it never restarts
  // the clock, so splitting work across calls in one reply gains no time.
  void Raise(std::int64_t wall_clock_ms);

  // Deadline = started + wall clock + admission pauses (ended ones and one in progress).
  std::int64_t DeadlineAtMs(std::int64_t now_ms) const;
  // Admission time so far, ended pauses plus the one in progress.
  std::int64_t PausedMs(std::int64_t now_ms) const;
  // True while an admission pause is open.
  bool Paused() const;

  // Starts one admission pause. Returns false, and pauses nothing, when the batch has already
  // expired: a late admission does not revive the program. Each true return needs one EndPause.
  bool BeginPause(std::int64_t now_ms);
  void EndPause(std::int64_t now_ms);

  // A foreground Bash child asked for `timeout_ms`, longer than the program has left: the deadline
  // moves to now + timeout + margin, never past one hour from the start (admission pauses
  // excluded). An expired program is not revived. Returns the extension, or nothing when the
  // deadline did not move.
  std::optional<PtcWallClockExtension> ExtendForChildTimeout(std::int64_t now_ms,
                                                             std::int64_t timeout_ms);

 private:
  std::int64_t PausedMsLocked(std::int64_t now_ms) const;

  mutable std::mutex mutex_;  // a Bash child extends the clock on a worker thread
  const std::int64_t started_ms_;
  std::int64_t wall_clock_ms_;
  int pause_count_ = 0;
  std::optional<std::int64_t> paused_since_ms_;
  std::int64_t paused_ms_ = 0;  // ended pauses
};

}  // namespace mcode::agent_tools
