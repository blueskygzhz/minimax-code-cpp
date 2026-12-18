#include "agent-tools/ptc_scheduler.h"

#include <utility>

namespace mcode::agent_tools {

using agent_core::ToolExecutionMode;

SubcallScheduler::SubcallScheduler(std::size_t max_parallel)
    : max_parallel_(max_parallel == 0 ? 1 : max_parallel) {}

SubcallScheduler::~SubcallScheduler() {
  for (std::thread& thread : threads_) {
    if (thread.joinable()) thread.join();
  }
}

void SubcallScheduler::Submit(ToolExecutionMode mode, Job job) {
  queue_.push_back(Queued{mode, std::move(job)});
  Pump();
}

void SubcallScheduler::Finished(ToolExecutionMode mode) {
  if (active_ > 0) --active_;
  if (mode == ToolExecutionMode::kSequential) sequential_active_ = false;
  Pump();
}

std::size_t SubcallScheduler::Drop() {
  const std::size_t dropped = queue_.size();
  queue_.clear();
  return dropped;
}

void SubcallScheduler::Pump() {
  while (!queue_.empty()) {
    // A running sequential job is alone: nothing else starts until it finishes.
    if (sequential_active_) return;
    Queued& head = queue_.front();
    if (head.mode == ToolExecutionMode::kSequential) {
      if (active_ > 0) return;
      sequential_active_ = true;
    } else if (active_ >= max_parallel_) {
      return;
    }
    Job job = std::move(head.job);
    queue_.pop_front();
    ++active_;
    threads_.emplace_back(std::move(job));
  }
}

}  // namespace mcode::agent_tools
