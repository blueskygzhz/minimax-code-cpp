#include <stdexcept>
#include <string>

#include <gtest/gtest.h>

#include "agent-extension/miniapp.h"
#include "agent-extension/miniapp_diagnostics.h"

namespace mcode::agent_extension {

namespace {

std::string Validate(const nlohmann::json& input) {
  std::string error;
  if (ValidateMiniAppInput(input, error)) return "";
  return error;
}

}  // namespace

TEST(MiniAppTest, AcceptsTheReferenceActionShape) {
  EXPECT_EQ(Validate({{"action", "list"}}), "");
  EXPECT_EQ(Validate({{"action", "init"}, {"pluginId", "demo-app"}}), "");
  EXPECT_EQ(Validate({{"action", "open"}, {"pluginId", "demo-app"}, {"path", "/items/42?tab=1"}}), "");
  EXPECT_EQ(Validate({{"action", "publish"}, {"pluginId", "a.b"}, {"sourcePath", "/tmp/pkg"}}), "");
}

TEST(MiniAppTest, RejectsUnknownActionsAndMismatchedFields) {
  EXPECT_NE(Validate({{"action", "bogus"}}).find("unknown action"), std::string::npos);
  EXPECT_FALSE(Validate({{"action", "list"}, {"pluginId", "demo"}}).empty());
  EXPECT_FALSE(Validate({{"action", "init"}}).empty());
  EXPECT_FALSE(Validate({{"action", "init"}, {"pluginId", "Demo"}}).empty());
  EXPECT_FALSE(Validate({{"action", "stop"}, {"pluginId", "demo"}, {"path", "/x"}}).empty());
  EXPECT_FALSE(Validate({{"action", "stop"}, {"pluginId", "demo"}, {"sourcePath", "/x"}}).empty());
  EXPECT_FALSE(Validate({{"action", "open"}, {"pluginId", "demo"}, {"path", "//evil"}}).empty());
  EXPECT_FALSE(Validate({{"action", "open"}, {"pluginId", "demo"}, {"path", "/a b"}}).empty());
  EXPECT_FALSE(Validate({{"action", "list"}, {"extra", 1}}).empty());
}

TEST(MiniAppTest, DispatchesToTheLifecycle) {
  MiniAppExtensionOptions options;
  options.lifecycle.list = [](const MiniAppActionContext& context) {
    return nlohmann::json{{"apps", nlohmann::json::array()}, {"session", context.session_id}};
  };
  options.lifecycle.open = [](const MiniAppOpenActionContext& context) {
    return nlohmann::json{{"pluginId", context.plugin_id}, {"path", context.path}};
  };
  ExtensionSet set;
  set.Add(MiniAppExtension(options));
  auto tools = set.Tools(TurnCtx{"s1", "t1"});
  ASSERT_EQ(tools.size(), 1u);

  const agent_core::ToolResult listed = tools[0]->Execute({{"action", "list"}});
  EXPECT_FALSE(listed.is_error);
  EXPECT_EQ(nlohmann::json::parse(listed.text)["ok"], true);
  EXPECT_EQ(nlohmann::json::parse(listed.text)["action"], "list");
  EXPECT_EQ(nlohmann::json::parse(listed.text)["result"]["session"], "s1");

  const agent_core::ToolResult opened =
      tools[0]->Execute({{"action", "open"}, {"pluginId", "demo"}, {"path", "/x"}});
  EXPECT_EQ(nlohmann::json::parse(opened.text)["result"]["path"], "/x");
}

TEST(MiniAppTest, MissingLifecycleAnswersNotEnabled) {
  ExtensionSet set;
  set.Add(MiniAppExtension({}));
  auto tools = set.Tools(TurnCtx{});
  ASSERT_EQ(tools.size(), 1u);
  const agent_core::ToolResult result = tools[0]->Execute({{"action", "list"}});
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(nlohmann::json::parse(result.text)["error"]["code"], kMiniAppNotEnabled);
}

TEST(MiniAppTest, LifecycleFailuresAreClassified) {
  MiniAppExtensionOptions options;
  options.lifecycle.stop = [](const MiniAppTargetActionContext&) -> nlohmann::json {
    throw std::runtime_error("no such app");
  };
  options.classify_error = [](const std::string&) {
    return MiniAppFailure{kMiniAppNotFound, "no such app"};
  };
  ExtensionSet set;
  set.Add(MiniAppExtension(options));
  auto tools = set.Tools(TurnCtx{});
  const agent_core::ToolResult result = tools[0]->Execute({{"action", "stop"}, {"pluginId", "x"}});
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(nlohmann::json::parse(result.text)["error"]["code"], kMiniAppNotFound);
}

TEST(MiniAppTest, DisabledHidesTheTool) {
  MiniAppExtensionOptions options;
  options.enabled = [] { return false; };
  ExtensionSet set;
  set.Add(MiniAppExtension(options));
  EXPECT_TRUE(set.Tools(TurnCtx{}).empty());
}

TEST(MiniAppTest, FailuresProjectTheCatalogAndKeepTheReferenceEnvelope) {
  MiniAppExtensionOptions options;
  options.lifecycle.publish = [](const MiniAppPublishActionContext&) -> nlohmann::json {
    throw std::runtime_error("bad package");
  };
  options.classify_error = [](const std::string&) {
    MiniAppFailure failure{"PREPARATION_FAILED", "internal detail", false};
    failure.diagnostic_reason = "MINIAPP_SOURCE_INVALID";
    return failure;
  };
  ExtensionSet set;
  set.Add(MiniAppExtension(options));
  auto tools = set.Tools(TurnCtx{});
  const agent_core::ToolResult result =
      tools[0]->Execute({{"action", "publish"}, {"pluginId", "demo"}, {"sourcePath", "/tmp/x"}});
  EXPECT_TRUE(result.is_error);
  const nlohmann::json body = nlohmann::json::parse(result.text);
  EXPECT_EQ(body["ok"], false);
  EXPECT_EQ(body["action"], "publish");
  EXPECT_EQ(body["error"]["code"], "PREPARATION_FAILED");
  EXPECT_EQ(body["error"]["message"],
            "The supplied source is not a valid, complete Mini App package.");
  EXPECT_EQ(body["error"]["retryable"], false);
  EXPECT_EQ(body["error"]["diagnostic"]["stage"], "workspace");
  EXPECT_EQ(body["error"]["diagnostic"]["reasonCode"], "MINIAPP_SOURCE_INVALID");
  EXPECT_EQ(body["error"]["diagnostic"]["recovery"], "user_action");
}

TEST(MiniAppTest, RetryabilityAndInternalDiagnosticsFollowTheReference) {
  MiniAppExtensionOptions options;
  options.lifecycle.restart = [](const MiniAppTargetActionContext&) -> nlohmann::json {
    throw std::runtime_error("busy");
  };
  options.lifecycle.stop = [](const MiniAppTargetActionContext&) -> nlohmann::json {
    throw std::runtime_error("boom");
  };
  options.classify_error = [](const std::string& what) {
    if (what == "busy") return MiniAppFailure{kMiniAppBusy, "operation busy", false};
    MiniAppFailure failure{kMiniAppInternalError, "raw text", false};
    failure.diagnostic_id = "miniapp_1";
    failure.last_good_available = true;
    return failure;
  };
  ExtensionSet set;
  set.Add(MiniAppExtension(options));
  auto tools = set.Tools(TurnCtx{});

  const nlohmann::json busy = nlohmann::json::parse(
      tools[0]->Execute({{"action", "restart"}, {"pluginId", "demo"}}).text);
  EXPECT_EQ(busy["error"]["message"], "Mini App is busy.");
  EXPECT_EQ(busy["error"]["retryable"], true);

  const nlohmann::json internal = nlohmann::json::parse(
      tools[0]->Execute({{"action", "stop"}, {"pluginId", "demo"}}).text);
  EXPECT_EQ(internal["error"]["code"], "INTERNAL_ERROR");
  EXPECT_EQ(internal["error"]["message"],
            "The Mini App Host could not complete this action. A diagnostic ID was created "
            "automatically.");
  EXPECT_EQ(internal["error"]["diagnosticId"], "miniapp_1");
  EXPECT_EQ(internal["error"]["lastGoodAvailable"], true);
  EXPECT_EQ(internal["error"].contains("diagnostic"), false);
}

TEST(MiniAppTest, InvalidArgumentsAnswerTheEnvelopeWithTheRequestedAction) {
  ExtensionSet set;
  set.Add(MiniAppExtension(MiniAppExtensionOptions{}));
  auto tools = set.Tools(TurnCtx{});
  const nlohmann::json bogus =
      nlohmann::json::parse(tools[0]->Execute({{"action", "bogus"}}).text);
  EXPECT_EQ(bogus["ok"], false);
  EXPECT_EQ(bogus["action"], "unknown");
  EXPECT_EQ(bogus["error"]["code"], "INVALID_ARGUMENTS");
  EXPECT_NE(bogus["error"]["message"].get<std::string>().find("unknown action"),
            std::string::npos);
}

TEST(MiniAppDiagnosticsTest, ProjectionNeedsTheLifecycleCodeThatTheCatalogEntryNames) {
  const auto projected = ProjectMiniAppFailure("PREPARATION_FAILED", "RUNTIME_NOT_READY");
  ASSERT_TRUE(projected.has_value());
  EXPECT_EQ(projected->diagnostic.stage, "runtime");
  EXPECT_EQ(projected->diagnostic.recovery, "edit_workspace");
  EXPECT_FALSE(ProjectMiniAppFailure("NOT_FOUND", "RUNTIME_NOT_READY").has_value());
  EXPECT_FALSE(ProjectMiniAppFailure("PREPARATION_FAILED", "NO_SUCH_REASON").has_value());
  EXPECT_FALSE(ProjectMiniAppFailure("PREPARATION_FAILED", std::nullopt).has_value());
  const auto retry = ProjectMiniAppFailure("PREPARATION_FAILED", "WORKSPACE_CHANGED");
  ASSERT_TRUE(retry.has_value());
  EXPECT_TRUE(retry->retryable);
}

TEST(MiniAppDiagnosticsTest, HostViewIsBoundedAndExcludesPluginEvents) {
  MiniAppDiagnosticsLog log(2);
  log.AppendHost("PUBLISH_FAILED", "first", 1);
  log.OmitPluginEvent();
  log.AppendHost("RESTART", "second", 2);
  log.OmitPluginEvent();
  log.OmitPluginEvent();
  log.AppendHost("STOP", "third", 3);
  const nlohmann::json view = log.View();
  EXPECT_EQ(view["scope"], "host");
  EXPECT_EQ(view["retention"], "runtime-memory");
  EXPECT_EQ(view["logs"]["truncated"], true);
  EXPECT_EQ(view["logs"]["omittedCount"], 3);
  ASSERT_EQ(view["logs"]["entries"].size(), 2u);
  EXPECT_EQ(view["logs"]["entries"][0]["sequence"], 2);
  EXPECT_EQ(view["logs"]["entries"][0]["code"], "RESTART");
  EXPECT_EQ(view["logs"]["entries"][1]["atMs"], 3);
  EXPECT_EQ(view["logs"]["entries"][1]["message"], "third");

  MiniAppDiagnosticsLog empty(0);
  EXPECT_EQ(empty.View()["logs"]["truncated"], false);
}

}  // namespace mcode::agent_extension
