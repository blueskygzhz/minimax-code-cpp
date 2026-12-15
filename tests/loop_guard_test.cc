#include <string>

#include <gtest/gtest.h>

#include "agent-core/loop_guard.h"

namespace mcode::agent_core {
namespace {

TEST(LoopGuardTest, TripsOnRepeatedLines) {
  LoopGuard guard;
  std::optional<LoopTrip> trip;
  for (int i = 0; i < 80 && !trip; ++i) {
    trip = guard.Feed("Let me write the file.\n", false);
  }
  ASSERT_TRUE(trip.has_value());
  EXPECT_FALSE(trip->reasoning);
  EXPECT_FALSE(trip->run_on);
  EXPECT_GE(trip->window, kLoopMinUnits);
  EXPECT_NE(LoopMessage(*trip).find("stuck in a loop"), std::string::npos);
}

TEST(LoopGuardTest, IgnoresVariedOutput) {
  LoopGuard guard;
  for (int i = 0; i < 300; ++i) {
    const std::string line = "line " + std::to_string(i) + " with distinct content\n";
    EXPECT_FALSE(guard.Feed(line, false).has_value());
  }
}

TEST(LoopGuardTest, ReadsReasoningAndTextSeparately) {
  LoopGuard guard;
  for (int i = 0; i < 80; ++i) {
    if (guard.Feed("Now.\n", true)) break;
    EXPECT_FALSE(guard.Feed("answer " + std::to_string(i) + "\n", false).has_value());
  }
  EXPECT_TRUE(guard.Feed("Now.\n", true).has_value());
}

TEST(LoopGuardTest, DetectsRunOnRepeatedWords) {
  LoopGuard guard;
  std::optional<LoopTrip> trip;
  for (int unit = 0; unit < 3 && !trip; ++unit) {
    std::string block;
    while (block.size() < kUnitMost) block += "mcp ";
    block.resize(kUnitMost);
    trip = guard.Feed(block, false);
  }
  ASSERT_TRUE(trip.has_value());
  EXPECT_TRUE(trip->run_on);
}

}  // namespace
}  // namespace mcode::agent_core
