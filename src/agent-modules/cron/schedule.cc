#include "agent-modules/cron/schedule.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <sstream>

#include "shared/strings.h"

namespace mcode::agent_modules::cron {

namespace {

const char* const kFieldNames[5] = {"minute", "hour", "day-of-month", "month", "day-of-week"};

bool ParseInt(const std::string& text, int& out) {
  if (text.empty()) return false;
  for (char c : text) {
    if (!std::isdigit(static_cast<unsigned char>(c))) return false;
  }
  try {
    out = std::stoi(text);
  } catch (...) {
    return false;
  }
  return true;
}

// Parses one comma-separated term (`*`, `N`, `N-M`, each with an optional
// `/step`) into `out` within [min_value, max_value].
bool ParseField(const std::string& text, int min_value, int max_value, std::vector<int>& out,
                std::string& error) {
  out.clear();
  std::istringstream terms(text);
  std::string term;
  while (std::getline(terms, term, ',')) {
    if (term.empty()) continue;
    int step = 1;
    const std::size_t slash = term.find('/');
    if (slash != std::string::npos) {
      if (!ParseInt(term.substr(slash + 1), step) || step < 1) {
        error = "invalid step in \"" + term + "\"";
        return false;
      }
      term = term.substr(0, slash);
    }
    int first = min_value;
    int last = max_value;
    if (term != "*") {
      const std::size_t dash = term.find('-');
      if (dash != std::string::npos) {
        if (!ParseInt(term.substr(0, dash), first) || !ParseInt(term.substr(dash + 1), last)) {
          error = "invalid range \"" + term + "\"";
          return false;
        }
      } else {
        if (!ParseInt(term, first)) {
          error = "invalid value \"" + term + "\"";
          return false;
        }
        last = slash == std::string::npos ? first : max_value;
      }
    }
    if (first < min_value || last > max_value || first > last) {
      error = "value out of range in \"" + term + "\"";
      return false;
    }
    for (int value = first; value <= last; value += step) out.push_back(value);
  }
  if (out.empty()) {
    error = "empty field";
    return false;
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return true;
}

bool Contains(const std::vector<int>& values, int value) {
  return std::find(values.begin(), values.end(), value) != values.end();
}

std::tm LocalTime(std::int64_t epoch_ms) {
  const std::time_t seconds = static_cast<std::time_t>(epoch_ms / 1000);
  std::tm local{};
  localtime_r(&seconds, &local);
  return local;
}

}  // namespace

bool ParseSchedule(const std::string& expression, Schedule& out, std::string& error) {
  std::string text = shared::Trim(expression);
  if (text.rfind("cron:", 0) == 0) text = shared::Trim(text.substr(5));
  std::istringstream fields(text);
  std::vector<std::string> parts;
  std::string part;
  while (fields >> part) parts.push_back(part);
  if (parts.size() != 5) {
    error = "a cron expression needs five fields: minute hour day-of-month month day-of-week";
    return false;
  }
  const int minimums[5] = {0, 0, 1, 1, 0};
  const int maximums[5] = {59, 23, 31, 12, 7};
  std::vector<int>* targets[5] = {&out.minutes, &out.hours, &out.days, &out.months,
                                  &out.weekdays};
  for (int i = 0; i < 5; ++i) {
    std::string field_error;
    if (!ParseField(parts[i], minimums[i], maximums[i], *targets[i], field_error)) {
      error = std::string(kFieldNames[i]) + ": " + field_error;
      return false;
    }
  }
  // 7 is an alias for Sunday.
  if (Contains(out.weekdays, 7)) {
    out.weekdays.push_back(0);
    out.weekdays.erase(std::remove(out.weekdays.begin(), out.weekdays.end(), 7),
                       out.weekdays.end());
    std::sort(out.weekdays.begin(), out.weekdays.end());
  }
  return true;
}

bool Matches(const Schedule& schedule, std::int64_t epoch_ms) {
  const std::tm local = LocalTime(epoch_ms);
  if (!Contains(schedule.minutes, local.tm_min)) return false;
  if (!Contains(schedule.hours, local.tm_hour)) return false;
  if (!Contains(schedule.months, local.tm_mon + 1)) return false;
  const bool dom_any = schedule.days.size() == 31;
  const bool dow_any = schedule.weekdays.size() == 7;
  const bool dom_match = Contains(schedule.days, local.tm_mday);
  const bool dow_match = Contains(schedule.weekdays, local.tm_wday);
  // Classic cron semantics: when both day fields are restricted, either matches.
  if (dom_any && dow_any) return true;
  if (!dom_any && !dow_any) return dom_match || dow_match;
  return dom_any ? dow_match : dom_match;
}

std::optional<std::int64_t> NextRunAfter(const Schedule& schedule, std::int64_t epoch_ms) {
  constexpr std::int64_t kMinute = 60 * 1000;
  std::int64_t candidate = (epoch_ms / kMinute + 1) * kMinute;
  const std::int64_t limit = candidate + 366LL * 24 * 60 * kMinute;
  for (; candidate <= limit; candidate += kMinute) {
    if (Matches(schedule, candidate)) return candidate;
  }
  return std::nullopt;
}

}  // namespace mcode::agent_modules::cron
