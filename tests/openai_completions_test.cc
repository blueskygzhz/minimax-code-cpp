#include <atomic>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "agent-runtime/openai_completions.h"

namespace mcode::agent_runtime {
namespace {

using json = nlohmann::json;

ModelConfig TestModel() {
  ModelConfig model;
  model.id = "MiniMax-M3.1-Flash";
  model.provider_id = "minimax";
  model.api = Api::kOpenAICompletions;
  model.base_url = "https://api.minimax.io/v1/";
  model.api_key = "test-key";
  model.max_tokens = 1024;
  return model;
}

AssistantMessage Feed(const std::vector<std::string>& data_lines,
                      StreamCallbacks callbacks = {}) {
  auto sink = MakeOpenAICompletionsSink(TestModel(), callbacks);
  for (const std::string& data : data_lines) sink->OnEvent("", data);
  return sink->Finish(200);
}

TEST(OpenAICompletionsBodyTest, ConvertsConversationAndTools) {
  Context context;
  context.system_prompt = "be brief";
  context.messages.push_back(UserMessage{"read a.txt", 0});

  AssistantMessage assistant;
  assistant.content.push_back(ToolCallBlock{"call_1", "read", json{{"path", "a.txt"}}});
  context.messages.push_back(assistant);
  context.messages.push_back(ToolResultMessage{"call_1", "read", "hello", false, 0});
  context.tools.push_back(ToolSpec{"read", "Read a file", json{{"type", "object"}}});

  json body = BuildOpenAICompletionsBody(TestModel(), context);
  EXPECT_EQ(body["model"], "MiniMax-M3.1-Flash");
  EXPECT_EQ(body["stream"], true);
  EXPECT_EQ(body["max_completion_tokens"], 1024);
  EXPECT_FALSE(body.contains("max_tokens"));
  EXPECT_EQ(body["stream_options"]["include_usage"], true);

  ASSERT_EQ(body["messages"].size(), 4u);
  EXPECT_EQ(body["messages"][0]["role"], "system");
  EXPECT_EQ(body["messages"][1]["role"], "user");
  EXPECT_TRUE(body["messages"][2]["content"].is_null());
  EXPECT_EQ(body["messages"][2]["tool_calls"][0]["id"], "call_1");
  EXPECT_EQ(body["messages"][2]["tool_calls"][0]["function"]["arguments"], "{\"path\":\"a.txt\"}");
  EXPECT_EQ(body["messages"][3]["role"], "tool");
  EXPECT_EQ(body["tools"][0]["function"]["name"], "read");
}

TEST(OpenAICompletionsBodyTest, SendsReasoningEffortOnlyWhenRequested) {
  Context context;
  ModelConfig model = TestModel();
  model.effort = "high";

  json body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["reasoning_effort"], "high");

  model.effort.clear();
  body = BuildOpenAICompletionsBody(model, context);
  EXPECT_FALSE(body.contains("reasoning_effort"));
}

TEST(OpenAICompletionsBodyTest, DetectsProviderCompatibilityFromBaseUrl) {
  Context context;
  ModelConfig model = TestModel();
  model.provider_id = "custom-moonshot-proxy";
  model.base_url = "https://api.moonshot.ai/v1";
  model.effort = "high";

  json body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["max_tokens"], 1024);
  EXPECT_FALSE(body.contains("max_completion_tokens"));
  EXPECT_FALSE(body.contains("reasoning_effort"));
  EXPECT_EQ(body["stream_options"]["include_usage"], true);
}

TEST(OpenAICompletionsBodyTest, ExplicitCompatOverridesDetectedProviderDefaults) {
  Context context;
  ModelConfig model = TestModel();
  model.provider_id = "mistral";
  model.base_url = "https://api.mistral.ai/v1";
  model.max_tokens_field = "max_completion_tokens";
  model.supports_usage_in_streaming = true;
  model.supports_reasoning_effort = true;
  model.effort = "medium";

  const json body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["max_completion_tokens"], 1024);
  EXPECT_FALSE(body.contains("max_tokens"));
  EXPECT_EQ(body["stream_options"]["include_usage"], true);
  EXPECT_EQ(body["reasoning_effort"], "medium");

  model.thinking_format = "qwen";
  const json model_format_body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(model_format_body["enable_thinking"], true);
  EXPECT_FALSE(model_format_body.contains("reasoning_effort"));
}

TEST(OpenAICompletionsBodyTest, MistralOmitsUnsupportedStreamingUsageByDefault) {
  Context context;
  ModelConfig model = TestModel();
  model.provider_id = "mistral";
  model.base_url = "https://api.mistral.ai/v1";

  const json body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["max_tokens"], 1024);
  EXPECT_FALSE(body.contains("stream_options"));
}

TEST(OpenAICompletionsBodyTest, EncodesAllThinkingFormatsAndEffortMappings) {
  Context context;
  auto make_model = [] {
    ModelConfig model = TestModel();
    model.effort = "high";
    model.thinking_level_map["high"] = "mapped-high";
    model.supports_reasoning_effort = true;
    return model;
  };

  ModelConfig model = make_model();
  model.thinking_format = "openai";
  EXPECT_EQ(BuildOpenAICompletionsBody(model, context)["reasoning_effort"], "mapped-high");

  model = make_model();
  model.thinking_format = "openrouter";
  EXPECT_EQ(BuildOpenAICompletionsBody(model, context)["reasoning"]["effort"], "mapped-high");

  model = make_model();
  model.thinking_format = "together";
  json body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["reasoning"]["enabled"], true);
  EXPECT_EQ(body["reasoning_effort"], "mapped-high");

  model = make_model();
  model.thinking_format = "deepseek";
  body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["thinking"]["type"], "enabled");
  EXPECT_EQ(body["reasoning_effort"], "mapped-high");

  model = make_model();
  model.thinking_format = "zai";
  EXPECT_EQ(BuildOpenAICompletionsBody(model, context)["thinking"]["type"], "enabled");

  model = make_model();
  model.thinking_format = "qwen";
  EXPECT_EQ(BuildOpenAICompletionsBody(model, context)["enable_thinking"], true);

  model = make_model();
  model.thinking_format = "qwen-chat-template";
  body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["chat_template_kwargs"]["enable_thinking"], true);
  EXPECT_EQ(body["chat_template_kwargs"]["preserve_thinking"], true);

  model = make_model();
  model.thinking_format = "string-thinking";
  EXPECT_EQ(BuildOpenAICompletionsBody(model, context)["thinking"], "mapped-high");

  model = make_model();
  model.thinking_format = "ant-ling";
  EXPECT_EQ(BuildOpenAICompletionsBody(model, context)["reasoning"]["effort"], "mapped-high");
}

TEST(OpenAICompletionsBodyTest, EncodesThinkingOffAndUnmappedEffortSemantics) {
  Context context;
  ModelConfig model = TestModel();
  model.thinking_format = "openrouter";
  model.thinking_level_map["off"] = "disabled";
  json body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["reasoning"]["effort"], "disabled");
  model.thinking_level_map["off"] = std::nullopt;
  body = BuildOpenAICompletionsBody(model, context);
  EXPECT_FALSE(body.contains("reasoning"));

  model.thinking_format = "string-thinking";
  model.thinking_level_map.erase("off");
  body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["thinking"], "none");
  model.thinking_level_map["off"] = std::nullopt;
  body = BuildOpenAICompletionsBody(model, context);
  EXPECT_FALSE(body.contains("thinking"));

  model.thinking_format = "openai";
  model.supports_reasoning_effort = true;
  model.thinking_level_map["off"] = "disabled";
  body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["reasoning_effort"], "disabled");
  model.thinking_level_map["off"] = std::nullopt;
  body = BuildOpenAICompletionsBody(model, context);
  EXPECT_FALSE(body.contains("reasoning_effort"));

  model.thinking_format = "deepseek";
  body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["thinking"]["type"], "disabled");
  EXPECT_FALSE(body.contains("reasoning_effort"));
  model.thinking_format = "zai";
  EXPECT_EQ(BuildOpenAICompletionsBody(model, context)["thinking"]["type"], "disabled");
  model.thinking_format = "qwen";
  EXPECT_FALSE(BuildOpenAICompletionsBody(model, context)["enable_thinking"]);
  model.thinking_format = "qwen-chat-template";
  EXPECT_FALSE(BuildOpenAICompletionsBody(model, context)["chat_template_kwargs"]["enable_thinking"]);
  model.thinking_format = "together";
  EXPECT_FALSE(BuildOpenAICompletionsBody(model, context)["reasoning"]["enabled"]);
  model.thinking_format = "ant-ling";
  EXPECT_FALSE(BuildOpenAICompletionsBody(model, context).contains("reasoning"));
}

TEST(OpenAICompletionsBodyTest, DetectsThinkingFormatsFromProviderAndBaseUrl) {
  Context context;
  auto expect_format = [&](const std::string& provider, const std::string& url,
                           const std::string& format) {
    ModelConfig model = TestModel();
    model.provider_id = provider;
    model.base_url = url;
    model.effort = "high";
    model.thinking_level_map["high"] = "HIGH";
    const json body = BuildOpenAICompletionsBody(model, context);
    if (format == "deepseek") {
      EXPECT_EQ(body["thinking"]["type"], "enabled");
      EXPECT_EQ(body["reasoning_effort"], "HIGH");
    } else if (format == "openrouter") {
      EXPECT_EQ(body["reasoning"]["effort"], "HIGH");
    } else if (format == "zai") {
      EXPECT_EQ(body["thinking"]["type"], "enabled");
    } else if (format == "together") {
      EXPECT_EQ(body["reasoning"]["enabled"], true);
    } else if (format == "ant-ling") {
      EXPECT_EQ(body["reasoning"]["effort"], "HIGH");
    }
  };

  expect_format("custom", "https://api.deepseek.com/v1", "deepseek");
  expect_format("openrouter", "https://openrouter.ai/api/v1", "openrouter");
  expect_format("custom", "https://api.z.ai/api/paas/v4", "zai");
  expect_format("together", "https://api.together.ai/v1", "together");
  expect_format("ant-ling", "https://api.ant-ling.com/v1", "ant-ling");
}

TEST(OpenAICompletionsBodyTest, MatchesReferenceProviderAndUrlDetectionRules) {
  Context context;
  ModelConfig model = TestModel();
  model.provider_id = "custom";
  model.base_url = "https://proxy.invalid/v1/api.together.ai";
  model.effort = "high";
  json body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["max_tokens"], 1024);
  EXPECT_EQ(body["reasoning"]["enabled"], true);
  EXPECT_FALSE(body.contains("reasoning_effort"));

  model.provider_id = "Together";
  model.base_url = "https://proxy.invalid/v1";
  body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["reasoning_effort"], "high");
  EXPECT_FALSE(body.contains("reasoning"));

  model.provider_id = "custom";
  model.base_url = "https://proxy.invalid/v1/openrouter.ai";
  body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["reasoning"]["effort"], "high");

  model.base_url = "https://proxy.integrate.api.nvidia.com/v1";
  body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["max_tokens"], 1024);
  EXPECT_FALSE(body.contains("reasoning_effort"));
  EXPECT_FALSE(body["store"].is_boolean());

  model.base_url = "https://api.siliconflow.cn.evil/v1";
  body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["max_completion_tokens"], 1024);
  EXPECT_EQ(body["reasoning_effort"], "high");
}

TEST(OpenAICompletionsBodyTest, SerializesResolvedCompatibilityFields) {
  Context context;
  context.system_prompt = "system";
  AssistantMessage assistant;
  assistant.content.push_back(ThinkingBlock{"private reasoning", std::string("reasoning_content")});
  assistant.content.push_back(TextBlock{"answer"});
  assistant.content.push_back(ToolCallBlock{"c1", "read", json::object()});
  context.messages.push_back(assistant);
  context.messages.push_back(ToolResultMessage{"c1", "read", "result", false, 1});
  context.messages.push_back(UserMessage{"continue", 2});
  context.tools.push_back(ToolSpec{"read", "Read a file", json{{"type", "object"}}});

  ModelConfig model = TestModel();
  model.provider_id = "deepseek";
  model.reasoning = true;
  model.requires_tool_result_name = true;
  model.requires_assistant_after_tool_result = true;
  model.requires_thinking_as_text = true;
  model.zai_tool_stream = true;
  model.cache_control_format = "anthropic";
  model.cache_retention = "long";

  const json body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["store"], false);
  EXPECT_EQ(body["tool_stream"], true);
  EXPECT_EQ(body["prompt_cache_retention"], "24h");
  EXPECT_EQ(body["messages"][0]["role"], "developer");
  EXPECT_EQ(body["messages"][0]["content"][0]["cache_control"]["ttl"], "1h");
  EXPECT_EQ(body["messages"][1]["content"][0]["text"], "private reasoning");
  EXPECT_EQ(body["messages"][1]["content"][1]["text"], "answer");
  EXPECT_EQ(body["messages"][1]["reasoning_content"], "");
  EXPECT_EQ(body["tools"][0]["function"]["strict"], false);
  EXPECT_EQ(body["messages"][2]["name"], "read");
  EXPECT_EQ(body["messages"][3]["content"], "I have processed the tool results.");
  EXPECT_EQ(body["messages"][4]["role"], "user");
}

TEST(OpenAICompletionsBodyTest, AppliesConfiguredOpenRouterAndVercelRouting) {
  Context context;
  ModelConfig model = TestModel();
  model.openrouter_routing = json{{"only", json::array({"provider-a"})}};
  model.vercel_gateway_routing = json{{"order", json::array({"provider-b"})}};
  model.base_url = "https://ai-gateway.vercel.sh/v1";

  const json body = BuildOpenAICompletionsBody(model, context);
  EXPECT_EQ(body["provider"]["only"][0], "provider-a");
  EXPECT_EQ(body["providerOptions"]["gateway"]["order"][0], "provider-b");
}

TEST(OpenAICompletionsBodyTest, RequestUsesBearerAuthAndRelativePath) {
  Context context;
  HttpRequest request = BuildOpenAICompletionsRequest(TestModel(), context);
  EXPECT_EQ(request.url, "https://api.minimax.io/v1/chat/completions");
  bool has_auth = false;
  for (const auto& header : request.headers) {
    if (header.first == "Authorization") {
      EXPECT_EQ(header.second, "Bearer test-key");
      has_auth = true;
    }
  }
  EXPECT_TRUE(has_auth);
}

TEST(OpenAICompletionsBodyTest, AddsPromptCacheKeyAndAffinityHeadersForSharedSessions) {
  Context context;
  ModelConfig model = TestModel();
  model.base_url = "https://api.openai.com/v1";
  model.session_id = std::string(70, 's');
  model.send_session_affinity_headers = true;

  const HttpRequest request = BuildOpenAICompletionsRequest(model, context);
  const json body = json::parse(request.body);
  EXPECT_EQ(body["prompt_cache_key"], std::string(64, 's'));
  std::size_t affinity_headers = 0;
  for (const auto& header : request.headers) {
    if (header.first == "session_id" || header.first == "x-client-request-id" ||
        header.first == "x-session-affinity") {
      EXPECT_EQ(header.second, model.session_id);
      ++affinity_headers;
    }
  }
  EXPECT_EQ(affinity_headers, 3u);
}

TEST(OpenAICompletionsStreamTest, AssemblesTextThinkingToolCallsAndUsage) {
  std::string text;
  std::string thinking;
  StreamCallbacks callbacks;
  callbacks.on_text_delta = [&](const std::string& delta) { text += delta; };
  callbacks.on_thinking_delta = [&](const std::string& delta) { thinking += delta; };

  auto choice = [](json delta, json finish = nullptr) {
    json item = {{"index", 0}, {"delta", std::move(delta)}};
    if (!finish.is_null()) item["finish_reason"] = finish;
    return json{{"choices", json::array({item})}};
  };
  json tool_delta_a = {{"tool_calls",
                        json::array({{{"index", 0},
                                      {"id", "c1"},
                                      {"function", {{"name", "read"}, {"arguments", "{\"path\":"}}}}})}};
  json tool_delta_b = {{"tool_calls",
                        json::array({{{"index", 0},
                                      {"function", {{"arguments", "\"a\"}"}}}}})}};
  json usage = {{"choices", json::array()},
                {"usage", {{"prompt_tokens", 10},
                           {"completion_tokens", 5},
                           {"total_tokens", 15},
                           {"prompt_tokens_details", {{"cached_tokens", 2}}},
                           {"completion_tokens_details", {{"reasoning_tokens", 3}}}}}};

  AssistantMessage message = Feed({
      choice({{"content", "Hel"}}).dump(),
      choice({{"content", "lo"}}).dump(),
      choice({{"reasoning_content", "think"}}).dump(),
      choice(tool_delta_a).dump(),
      choice(tool_delta_b, "tool_calls").dump(),
      usage.dump(),
      "[DONE]",
  }, callbacks);
  EXPECT_EQ(text, "Hello");
  EXPECT_EQ(thinking, "think");
  ASSERT_EQ(message.stop_reason, StopReason::kToolUse);
  ASSERT_EQ(message.content.size(), 3u);
  EXPECT_EQ(message.usage.input, 8);
  EXPECT_EQ(message.usage.cache_read, 2);
  EXPECT_EQ(message.usage.output, 5);
  EXPECT_EQ(message.usage.reasoning, 3);
  const auto calls = ToolCalls(message);
  ASSERT_EQ(calls.size(), 1u);
  EXPECT_EQ(calls[0]->id, "c1");
  EXPECT_EQ(calls[0]->name, "read");
  EXPECT_EQ(calls[0]->arguments["path"], "a");
}

TEST(OpenAICompletionsStreamTest, ReasoningFieldsUseFirstNonEmptySupportedField) {
  std::string thinking;
  StreamCallbacks callbacks;
  callbacks.on_thinking_delta = [&](const std::string& delta) { thinking += delta; };

  AssistantMessage message = Feed({
      R"({"choices":[{"delta":{"reasoning_content":"primary","reasoning":"duplicate","reasoning_text":"duplicate"}}]})",
      R"({"choices":[{"delta":{"reasoning":"fallback"}}]})",
      R"({"choices":[{"delta":{"reasoning_text":"last fallback"}}]})",
      R"({"choices":[{"delta":{},"finish_reason":"stop"}]})",
      "[DONE]",
  }, callbacks);

  EXPECT_EQ(thinking, "primaryfallbacklast fallback");
  ASSERT_EQ(message.content.size(), 1u);
  EXPECT_EQ(std::get<ThinkingBlock>(message.content[0]).thinking, thinking);
}

TEST(OpenAICompletionsStreamTest, UsesPromptCacheHitTokensFallback) {
  AssistantMessage message = Feed({
      R"({"choices":[],"usage":{"prompt_tokens":10,"completion_tokens":4,"prompt_cache_hit_tokens":3,"prompt_tokens_details":{"cached_tokens":null}}})",
      "[DONE]",
  });

  EXPECT_EQ(message.usage.input, 7);
  EXPECT_EQ(message.usage.cache_read, 3);
  EXPECT_EQ(message.usage.cache_write, 0);
  EXPECT_EQ(message.usage.output, 4);
  EXPECT_EQ(message.usage.total_tokens, 14);
}

TEST(OpenAICompletionsStreamTest, PromptTokenDetailsOverrideCacheFallbackAndSubtractWrites) {
  AssistantMessage message = Feed({
      R"({"choices":[],"usage":{"prompt_tokens":10,"completion_tokens":4,"prompt_cache_hit_tokens":2,"prompt_tokens_details":{"cached_tokens":4,"cache_write_tokens":3}}})",
      "[DONE]",
  });

  EXPECT_EQ(message.usage.input, 3);
  EXPECT_EQ(message.usage.cache_read, 4);
  EXPECT_EQ(message.usage.cache_write, 3);
  EXPECT_EQ(message.usage.output, 4);
  EXPECT_EQ(message.usage.total_tokens, 14);
}

TEST(OpenAICompletionsStreamTest, ReportsProviderErrorChunks) {
  AssistantMessage message = Feed({"{\"error\":{\"message\":\"bad key\"}}"});
  EXPECT_EQ(message.stop_reason, StopReason::kError);
  EXPECT_EQ(message.error_message.value_or(""), "bad key");
}

TEST(OpenAICompletionsStreamTest, MissingFinishReasonIsAnError) {
  AssistantMessage message = Feed({"{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"x\"}}]}"});
  EXPECT_EQ(message.stop_reason, StopReason::kError);
}

TEST(OpenAICompletionsStreamTest, AbortFlagStopsParsing) {
  std::atomic<bool> abort{true};
  StreamCallbacks callbacks;
  callbacks.abort = &abort;
  auto sink = MakeOpenAICompletionsSink(TestModel(), callbacks);
  EXPECT_TRUE(sink->ShouldAbort());
}

}  // namespace
}  // namespace mcode::agent_runtime
