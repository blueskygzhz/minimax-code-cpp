#include "agent-tools/ptc_batch_clock.h"

#include <algorithm>

namespace mcode::agent_tools {

PtcBatchClock::PtcBatchClock(std::int64_t started_ms, std::int64_t wall_clock_ms)
    : started_ms_(started_ms), wall_clock_ms_(wall_clock_ms) {}

void PtcBatchClock::Raise(std::int64_t wall_clock_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  wall_clock_ms_ = std::max(wall_clock_ms_, wall_clock_ms);
}

std::int64_t PtcBatchClock::PausedMsLocked(std::int64_t now_ms) const {
  const std::int64_t ongoing_ms =
      paused_since_ms_ ? std::max<std::int64_t>(0, now_ms - *paused_since_ms_) : 0;
  return paused_ms_ + ongoing_ms;
}

std::int64_t PtcBatchClock::DeadlineAtMs(std::int64_t now_ms) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return started_ms_ + wall_clock_ms_ + PausedMsLocked(now_ms);
}

std::int64_t PtcBatchClock::PausedMs(std::int64_t now_ms) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return PausedMsLocked(now_ms);
}

bool PtcBatchClock::Paused() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return pause_count_ > 0;
}

bool PtcBatchClock::BeginPause(std::int64_t now_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  // Upstream beginPause: an expired batch is not paused, so its deadline stays where it is.
  if (now_ms >= started_ms_ + wall_clock_ms_ + PausedMsLocked(now_ms)) return false;
  // Several admissions may be open at once; the clock runs again only after the last one ends.
  if (pause_count_ == 0) paused_since_ms_ = now_ms;
  ++pause_count_;
  return true;
}

void PtcBatchClock::EndPause(std::int64_t now_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (pause_count_ == 0) return;
  --pause_count_;
  if (pause_count_ > 0 || !paused_since_ms_) return;
  paused_ms_ += std::max<std::int64_t>(0, now_ms - *paused_since_ms_);
  paused_since_ms_.reset();
}

std::optional<PtcWallClockExtension> PtcBatchClock::ExtendForChildTimeout(
    std::int64_t now_ms, std::int64_t timeout_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (timeout_ms <= 0) return std::nullopt;
  // Pauses sit inside the deadline, and the one-hour cap counts program time only, so the cap
  // moves by the pauses too. The pauses come out again when the new deadline is written into
  // wall_clock_ms_, so the deadline lands on now + timeout + margin rather than past it.
  const std::int64_t paused_ms = PausedMsLocked(now_ms);
  const std::int64_t deadline_ms = started_ms_ + wall_clock_ms_ + paused_ms;
  const std::int64_t remaining_ms = deadline_ms - now_ms;
  if (remaining_ms <= 0 || timeout_ms <= remaining_ms) return std::nullopt;
  const std::int64_t wanted_ms = now_ms + timeout_ms + kPtcChildTimeoutMarginMs;
  const std::int64_t max_ms = started_ms_ + kPtcMaxWallClockMs + paused_ms;
  const std::int64_t extended_ms = std::min(wanted_ms, max_ms);
  if (extended_ms <= deadline_ms) return std::nullopt;
  wall_clock_ms_ = extended_ms - started_ms_ - paused_ms;
  return PtcWallClockExtension{remaining_ms, extended_ms - now_ms, wanted_ms > max_ms};
}

}  // namespace mcode::agent_tools
