#pragma once

// Five-field cron expressions (`minute hour day-of-month month day-of-week`)
// with `*`, numbers, ranges, lists and steps. Mirrors the schedule handling of
// packages/agent-modules/cron/src/registry.ts for the headless subset.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mcode::agent_modules::cron {

struct Schedule {
  std::vector<int> minutes;
  std::vector<int> hours;
  std::vector<int> days;
  std::vector<int> months;
  std::vector<int> weekdays;  // 0 = Sunday
};

// Accepts an optional leading `cron:` prefix. Reports the offending field.
bool ParseSchedule(const std::string& expression, Schedule& out, std::string& error);

// True when `epoch_ms` (local time) falls on the schedule.
bool Matches(const Schedule& schedule, std::int64_t epoch_ms);

// First matching minute strictly after `epoch_ms`, searching up to one year.
std::optional<std::int64_t> NextRunAfter(const Schedule& schedule, std::int64_t epoch_ms);

}  // namespace mcode::agent_modules::cron
