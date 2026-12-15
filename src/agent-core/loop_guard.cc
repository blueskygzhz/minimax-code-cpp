#include "agent-core/loop_guard.h"

#include <algorithm>
#include <cctype>
#include <cstdint>

#include "shared/strings.h"

namespace mcode::agent_core {
namespace {

bool IsSpace(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool HasWord(const std::string& unit) {
  for (unsigned char c : unit) {
    if (std::isalnum(c) != 0 || c >= 0x80) return true;
  }
  return false;
}

// Tokens are runs of letters/digits/underscore or a single non-ASCII byte
// (roughly an emoji or CJK character). Used only for run-on detection.
std::vector<std::string> Words(const std::string& unit) {
  std::vector<std::string> words;
  std::string current;
  for (unsigned char c : unit) {
    if (std::isalnum(c) != 0 || c == '_' || c >= 0x80) {
      current.push_back(static_cast<char>(c));
    } else if (!current.empty()) {
      words.push_back(current);
      current.clear();
    }
  }
  if (!current.empty()) words.push_back(current);
  return words;
}

std::string UnitKey(const std::string& raw) {
  std::string unit = shared::Trim(raw);
  if (unit.size() > 256) unit.resize(256);
  if (!HasWord(unit)) return "";
  return unit;
}

std::optional<LoopTrip> CheckWindow(const std::deque<std::string>& ring,
                                    const std::map<std::string, std::size_t>& counts,
                                    bool reasoning) {
  if (ring.size() < kLoopMinUnits || counts.size() > kLoopDistinct) return std::nullopt;
  std::vector<std::pair<std::size_t, std::string>> ordered;
  ordered.reserve(counts.size());
  for (const auto& entry : counts) ordered.emplace_back(entry.second, entry.first);
  std::sort(ordered.begin(), ordered.end(),
            [](const std::pair<std::size_t, std::string>& a,
               const std::pair<std::size_t, std::string>& b) {
              if (a.first != b.first) return a.first > b.first;
              return a.second < b.second;
            });
  LoopTrip trip;
  trip.reasoning = reasoning;
  trip.window = ring.size();
  for (std::size_t i = 0; i < ordered.size() && i < 6; ++i) {
    trip.units.push_back(ordered[i].second);
  }
  return trip;
}

}  // namespace

std::string LoopMessage(const LoopTrip& trip) {
  const char* what = trip.reasoning ? "reasoning" : "text";
  std::string quoted;
  for (std::size_t i = 0; i < trip.units.size() && i < 6; ++i) {
    if (!quoted.empty()) quoted += ' ';
    quoted += "\"" + trip.units[i] + "\"";
  }
  if (trip.run_on) {
    return std::string("The reply was stopped: the model's ") + what +
           " was stuck in a loop, its last " + std::to_string(trip.window) +
           " characters the same few words over and over without a break (" + quoted +
           "), and would have run on to its output limit. Ask again.";
  }
  return std::string("The reply was stopped: the model's ") + what +
         " was stuck in a loop, its last " + std::to_string(trip.window) +
         " lines and sentences all among the same " + std::to_string(trip.units.size()) +
         " (" + quoted + "), and would have run on to its output limit. Ask again.";
}

void LoopGuard::Channel::ResetUnit() {
  current.clear();
  stop = false;
  lettered = false;
}

std::optional<LoopTrip> LoopGuard::Channel::EndUnit(bool reasoning) {
  const std::string raw = current;
  ResetUnit();
  const std::string key = UnitKey(raw);
  if (key.empty()) return std::nullopt;

  ring.push_back(key);
  counts[key] += 1;
  if (ring.size() > kLoopWindow) {
    const std::string oldest = ring.front();
    ring.pop_front();
    auto it = counts.find(oldest);
    if (it != counts.end()) {
      if (--it->second == 0) counts.erase(it);
    }
  }
  return CheckWindow(ring, counts, reasoning);
}

std::optional<LoopTrip> LoopGuard::Channel::Add(const std::string& delta, bool reasoning) {
  for (char c : delta) {
    if (c == '\n' || (stop && IsSpace(c))) {
      if (auto trip = EndUnit(reasoning)) return trip;
      continue;
    }
    current.push_back(c);
    if (c == '.' || c == '!' || c == '?') {
      stop = lettered;
    } else {
      stop = false;
      if (std::isalpha(static_cast<unsigned char>(c)) != 0) lettered = true;
    }
    if (current.size() >= kUnitMost) {
      std::vector<std::string> words = Words(current);
      std::vector<std::string> unique = words;
      std::sort(unique.begin(), unique.end());
      unique.erase(std::unique(unique.begin(), unique.end()), unique.end());
      if (words.size() >= 3 && unique.size() <= kRunOnDistinct) {
        ++run_on;
        run_on_words.push_back(words);
        if (run_on_words.size() > kRunOnUnits) run_on_words.pop_front();
        if (run_on >= kRunOnUnits) {
          LoopTrip trip;
          trip.reasoning = reasoning;
          trip.run_on = true;
          trip.window = run_on * kUnitMost;
          std::vector<std::string> all;
          for (const auto& run : run_on_words) all.insert(all.end(), run.begin(), run.end());
          std::sort(all.begin(), all.end());
          all.erase(std::unique(all.begin(), all.end()), all.end());
          for (std::size_t i = 0; i < all.size() && trip.units.size() < 6; ++i) {
            trip.units.push_back(all[i]);
          }
          return trip;
        }
      } else {
        run_on = 0;
        run_on_words.clear();
      }
      if (auto trip = EndUnit(reasoning)) return trip;
    }
  }
  return std::nullopt;
}

std::optional<LoopTrip> LoopGuard::Feed(const std::string& delta, bool reasoning) {
  if (reasoning) return thinking_.Add(delta, true);
  return text_.Add(delta, false);
}

}  // namespace mcode::agent_core
