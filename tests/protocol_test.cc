#include <string>

#include <gtest/gtest.h>

#include "protocol/local.h"
#include "protocol/runtime.h"

namespace mcode::protocol {
namespace {

TEST(SessionMetadataTest, RoundTripsThroughJson) {
  SessionMetadata metadata;
  metadata.session_id = "s-1";
  metadata.workspace_dir = "/tmp/ws";
  metadata.title = "Fix the build";
  metadata.kind = SessionKind::kTask;
  metadata.status = SessionStatusView::kError;
  metadata.context_mode = ContextMode::kLightweight;
  metadata.prompt_mode = PromptMode::kCoding;
  metadata.model.provider_id = "minimax";
  metadata.model.model_id = "MiniMax-M3.1-Flash";
  metadata.model.variant = "thinking";
  metadata.created_at_ms = 1000;
  metadata.updated_at_ms = 2000;

  const nlohmann::json value = SessionMetadataToJson(metadata);
  EXPECT_EQ(value["kind"], 2);
  EXPECT_EQ(value["status"], 2);
  EXPECT_EQ(value["contextMode"], "lightweight");
  EXPECT_EQ(value["promptMode"], "coding");

  SessionMetadata parsed;
  std::string error;
  ASSERT_TRUE(SessionMetadataFromJson(value, parsed, error)) << error;
  EXPECT_EQ(parsed.session_id, "s-1");
  EXPECT_EQ(parsed.workspace_dir, "/tmp/ws");
  EXPECT_EQ(parsed.kind, SessionKind::kTask);
  EXPECT_EQ(parsed.status, SessionStatusView::kError);
  EXPECT_EQ(parsed.context_mode, ContextMode::kLightweight);
  EXPECT_EQ(parsed.prompt_mode, PromptMode::kCoding);
  EXPECT_EQ(parsed.model.variant, "thinking");
  EXPECT_EQ(parsed.updated_at_ms, 2000);
}

TEST(SessionMetadataTest, RejectsMissingId) {
  SessionMetadata parsed;
  std::string error;
  EXPECT_FALSE(SessionMetadataFromJson(nlohmann::json::object(), parsed, error));
  EXPECT_FALSE(error.empty());
}

TEST(PermissionModeTest, ParsesTheThreePolicies) {
  PermissionMode mode = PermissionMode::kFull;
  ASSERT_TRUE(ParsePermissionMode("smart", mode));
  EXPECT_EQ(mode, PermissionMode::kSmart);
  ASSERT_TRUE(ParsePermissionMode("off", mode));
  EXPECT_EQ(mode, PermissionMode::kOff);
  EXPECT_FALSE(ParsePermissionMode("ask", mode));
  EXPECT_STREQ(PermissionModeName(PermissionMode::kFull), "full");
}

TEST(HookEventTest, ParsesCanonicalAndSnakeCaseNames) {
  HookEvent event;
  ASSERT_TRUE(ParseHookEvent("PreToolUse", event));
  EXPECT_EQ(event, HookEvent::kPreToolUse);
  ASSERT_TRUE(ParseHookEvent("post_tool_use", event));
  EXPECT_EQ(event, HookEvent::kPostToolUse);
  EXPECT_FALSE(ParseHookEvent("Nope", event));
  EXPECT_STREQ(HookEventName(HookEvent::kSessionStart), "SessionStart");
}

TEST(ProtocolTest, EffortLevels) {
  EXPECT_TRUE(IsKnownEffort("default"));
  EXPECT_TRUE(IsKnownEffort("max"));
  EXPECT_FALSE(IsKnownEffort("ultra"));
  EXPECT_STREQ(ProtocolErrorCodeName(ProtocolErrorCode::kLlmRateLimited), "LLM_RATE_LIMITED");
}

TEST(ProtocolTest, ExecStatusNames) {
  EXPECT_STREQ(ExecStatusName(ExecStatus::kLimitExceeded), "limit_exceeded");
  EXPECT_STREQ(ExecStatusName(ExecStatus::kSucceeded), "succeeded");
}

}  // namespace
}  // namespace mcode::protocol
