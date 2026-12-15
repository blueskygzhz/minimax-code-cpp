#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "agent-runtime/sse.h"

namespace mcode::agent_runtime {
namespace {

std::vector<SseEvent> Decode(const std::vector<std::string>& chunks) {
  std::vector<SseEvent> events;
  SseDecoder decoder([&events](const SseEvent& event) { events.push_back(event); });
  for (const std::string& chunk : chunks) decoder.Feed(chunk.data(), chunk.size());
  decoder.Finish();
  return events;
}

TEST(SseDecoderTest, DispatchesDataEventsSeparatedByBlankLines) {
  auto events = Decode({"data: {\"a\":1}\n\ndata: [DONE]\n\n"});
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].data, "{\"a\":1}");
  EXPECT_EQ(events[1].data, "[DONE]");
}

TEST(SseDecoderTest, HandlesEventNamesAndMultilineData) {
  auto events = Decode({"event: message_start\ndata: line one\ndata: line two\n\n"});
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].event, "message_start");
  EXPECT_EQ(events[0].data, "line one\nline two");
}

TEST(SseDecoderTest, ReassemblesLinesSplitAcrossChunks) {
  auto events = Decode({"da", "ta: hel", "lo\r", "\n\r\n"});
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].data, "hello");
}

TEST(SseDecoderTest, IgnoresCommentsAndFlushesTrailingEvent) {
  auto events = Decode({": keep-alive\n", "data: tail"});
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].data, "tail");
}

}  // namespace
}  // namespace mcode::agent_runtime
