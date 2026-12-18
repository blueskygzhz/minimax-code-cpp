#pragma once

// Sub-call scheduler of run_code (upstream packages/harness/src/agent-host/execution/ptc/child/
// subcall-scheduler.ts). A job runs on its own thread; at most `max_parallel` parallel jobs run at
// once, and a sequential job runs alone. A sequential job at the head of the queue holds back the
// jobs queued behind it, so reads cannot starve a write.
//
// Only the owner thread calls Submit, Finished and Drop. A job runs on its own thread and reports
// through a channel the owner reads, so the scheduler itself needs no lock.

#include <cstddef>
#include <deque>
#include <functional>
#include <thread>
#include <vector>

#include "agent-core/tools.h"

namespace mcode::agent_tools {

class SubcallScheduler {
 public:
  using Job = std::function<void()>;

  explicit SubcallScheduler(std::size_t max_parallel);
  // Joins every job that started. Jobs that have not started are dropped.
  ~SubcallScheduler();

  SubcallScheduler(const SubcallScheduler&) = delete;
  SubcallScheduler& operator=(const SubcallScheduler&) = delete;

  void Submit(agent_core::ToolExecutionMode mode, Job job);
  // Called by the owner once it has taken the completion of a started job of `mode`.
  void Finished(agent_core::ToolExecutionMode mode);
  // Removes the queued jobs that have not started; returns how many.
  std::size_t Drop();

  std::size_t active() const { return active_; }
  std::size_t queued() const { return queue_.size(); }

 private:
  void Pump();

  struct Queued {
    agent_core::ToolExecutionMode mode;
    Job job;
  };

  std::size_t max_parallel_;
  std::size_t active_ = 0;
  bool sequential_active_ = false;
  std::deque<Queued> queue_;
  std::vector<std::thread> threads_;
};

}  // namespace mcode::agent_tools
