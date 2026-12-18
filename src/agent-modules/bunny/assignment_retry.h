#pragma once

// Bounded retries of the assignment write-backs: the final move of a finished task
// (AssignmentQueue::FinishRun) and its completion event (AssignmentReportService::
// OnAssignmentFinishedWithRetry). The default is one attempt, then one retry after each pause of
// 50, 100, 200, 400 and 800 ms: six attempts in all, the last failure is final.
//
// The pauses are injectable, so tests run the same schedule with no real waiting. No lock is held
// while a pause runs: the callers take their own mutex for each attempt only.

#include <chrono>
#include <functional>
#include <thread>
#include <vector>

namespace mcode::agent_modules::bunny {

struct RetryPolicy {
  // The pause before retry i (0-based). Its size is the number of retries.
  std::vector<std::chrono::milliseconds> pauses = {
      std::chrono::milliseconds(50), std::chrono::milliseconds(100),
      std::chrono::milliseconds(200), std::chrono::milliseconds(400),
      std::chrono::milliseconds(800)};
  // Waits for one pause. Production sleeps; tests replace it.
  std::function<void(std::chrono::milliseconds)> pause = [](std::chrono::milliseconds delay) {
    std::this_thread::sleep_for(delay);
  };
};

}  // namespace mcode::agent_modules::bunny
