#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "agent-runtime/anthropic_messages.h"

namespace mcode::agent_runtime {
namespace {

using json = nlohmann::json;

ModelConfig TestModel() {
  ModelConfig model;
  model.id = "MiniMax-M3.1-Flash";
  model.provider_id = "minimax-anthropic";
  model.api = Api::kAnthropicMessages;
  model.base_url = "https://api.minimax.io/anthropic";
  model.api_key = "test-key";
  model.max_tokens = 2048;
  return model;
}

AssistantMessage Feed(const std::vector<std::pair<std::string, std::string>>& events,
                      StreamCallbacks callbacks = {}) {
  auto sink = MakeAnthropicMessagesSink(TestModel(), callbacks);
  for (const auto& item : events) sink->OnEvent(item.first, item.second);
  return sink->Finish(200);
}

TEST(AnthropicMessagesBodyTest, MergesConsecutiveToolResults) {
  Context context;
  context.system_prompt = "system text";
  context.messages.push_back(UserMessage{"do two things", 0});

  AssistantMessage assistant;
  assistant.content.push_back(TextBlock{"working"});
  assistant.content.push_back(ToolCallBlock{"t1", "grep", json{{"pattern", "x"}}});
  assistant.content.push_back(ToolCallBlock{"t2", "read", json{{"path", "a"}}});
  context.messages.push_back(assistant);
  context.messages.push_back(ToolResultMessage{"t1", "grep", "a\nb", false, 0});
  context.messages.push_back(ToolResultMessage{"t2", "read", "boom", true, 0});
  context.tools.push_back(ToolSpec{"read", "Read", json{{"type", "object"}}});

  json body = BuildAnthropicMessagesBody(TestModel(), context);
  EXPECT_EQ(body["system"], "system text");
  EXPECT_EQ(body["max_tokens"], 2048);
  EXPECT_EQ(body["stream"], true);
  EXPECT_EQ(body["tools"][0]["input_schema"]["type"], "object");

  ASSERT_EQ(body["messages"].size(), 3u);
  EXPECT_EQ(body["messages"][1]["content"][1]["type"], "tool_use");
  const json& results = body["messages"][2]["content"];
  ASSERT_EQ(results.size(), 2u);
  EXPECT_EQ(results[0]["tool_use_id"], "t1");
  EXPECT_EQ(results[1]["is_error"], true);
}

TEST(AnthropicMessagesBodyTest, OmitsEmptyAssistantTurns) {
  Context context;
  AssistantMessage empty;
  context.messages.push_back(empty);
  json body = BuildAnthropicMessagesBody(TestModel(), context);
  EXPECT_TRUE(body["messages"].empty());
}

TEST(AnthropicMessagesStreamTest, AssemblesBlocksAndStopReason) {
  std::string text;
  StreamCallbacks callbacks;
  callbacks.on_text_delta = [&](const std::string& delta) { text += delta; };

  AssistantMessage message = Feed(
      {
          {"message_start",
           "{\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":7,"
           "\"cache_read_input_tokens\":2}}}"},
          {"content_block_start",
           "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\","
           "\"text\":\"\"}}"},
          {"content_block_delta",
           "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\","
           "\"text\":\"Hi\"}}"},
          {"content_block_start",
           "{\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\","
           "\"id\":\"tu\",\"name\":\"bash\"}}"},
          {"content_block_delta",
           "{\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":"
           "\"input_json_delta\",\"partial_json\":\"{\\\"command\\\":\\\"ls\\\"}\"}}"},
          {"message_delta",
           "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},"
           "\"usage\":{\"output_tokens\":4}}"},
          {"message_stop", "{\"type\":\"message_stop\"}"},
      },
      callbacks);
  EXPECT_EQ(text, "Hi");
  EXPECT_EQ(message.stop_reason, StopReason::kToolUse);
  EXPECT_EQ(message.usage.input, 7);
  EXPECT_EQ(message.usage.cache_read, 2);
  EXPECT_EQ(message.usage.output, 4);
  const auto calls = ToolCalls(message);
  ASSERT_EQ(calls.size(), 1u);
  EXPECT_EQ(calls[0]->id, "tu");
  EXPECT_EQ(calls[0]->arguments["command"], "ls");
}

TEST(AnthropicMessagesStreamTest, TruncatedStreamIsAnError) {
  AssistantMessage message = Feed({{"message_start", "{\"type\":\"message_start\"}"}});
  EXPECT_EQ(message.stop_reason, StopReason::kError);
}

TEST(AnthropicMessagesStreamTest, RefusalIsAnError) {
  AssistantMessage message = Feed({
      {"message_start", "{\"type\":\"message_start\"}"},
      {"message_delta",
       "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"refusal\"}}"},
      {"message_stop", "{\"type\":\"message_stop\"}"},
  });
  EXPECT_EQ(message.stop_reason, StopReason::kError);
  EXPECT_FALSE(message.error_message.value_or("").empty());
}

TEST(AnthropicMessagesStreamTest, RequestUsesApiKeyHeaderAndVersion) {
  Context context;
  HttpRequest request = BuildAnthropicMessagesRequest(TestModel(), context);
  EXPECT_EQ(request.url, "https://api.minimax.io/anthropic/v1/messages");
  bool has_version = false;
  for (const auto& header : request.headers) {
    if (header.first == "anthropic-version") {
      EXPECT_EQ(header.second, "2023-06-01");
      has_version = true;
    }
  }
  EXPECT_TRUE(has_version);
}

}  // namespace
}  // namespace mcode::agent_runtime
