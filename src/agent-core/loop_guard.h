#pragma once

// Reply loop guard: a model can repeat the same few lines or words until the
// output limit. The guard reads reasoning and text as they stream and reports
// a loop once the last window is nearly all the same units. Ported in shape
// from packages/agent-core/src/pi-turn-runner/llm-reply-loop-guard.ts.

#include <deque>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mcode::agent_core {

inline constexpr std::size_t kLoopWindow = 256;
inline constexpr std::size_t kLoopDistinct = 16;
inline constexpr std::size_t kLoopMinUnits = 64;
inline constexpr std::size_t kUnitMost = 4096;
inline constexpr std::size_t kRunOnUnits = 3;
inline constexpr std::size_t kRunOnDistinct = 8;

struct LoopTrip {
  bool reasoning = false;
  bool run_on = false;
  std::vector<std::string> units;  // the different units, most frequent first
  std::size_t window = 0;
};

std::string LoopMessage(const LoopTrip& trip);

class LoopGuard {
 public:
  // Feeds one streamed delta. Returns a trip when this delta completed a loop.
  std::optional<LoopTrip> Feed(const std::string& delta, bool reasoning);

 private:
  struct Channel {
    std::string current;
    bool stop = false;
    bool lettered = false;
    std::deque<std::string> ring;
    std::map<std::string, std::size_t> counts;
    std::size_t run_on = 0;
    std::deque<std::vector<std::string>> run_on_words;

    std::optional<LoopTrip> Add(const std::string& delta, bool reasoning);
    std::optional<LoopTrip> EndUnit(bool reasoning);
    void ResetUnit();
  };

  Channel thinking_;
  Channel text_;
};

}  // namespace mcode::agent_core
