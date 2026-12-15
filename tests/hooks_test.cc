#include <filesystem>
#include <fstream>
#include <string>

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include "agent-modules/plugin-hooks/coordinator.h"

namespace mcode::agent_modules::plugin_hooks {
namespace fs = std::filesystem;
namespace {

class HooksTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-hooks-" + std::to_string(getpid()));
    fs::create_directories(root_);
  }
  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  std::string Script(const std::string& name, const std::string& body) {
    fs::path path = root_ / name;
    std::ofstream out(path);
    out << "#!/bin/sh\n" << body << "\n";
    out.close();
    chmod(path.c_str(), 0755);
    return path.string();
  }

  fs::path root_;
};

TEST_F(HooksTest, BlockingDecisionStopsTheTool) {
  config::HookConfig hook;
  hook.event = "PreToolUse";
  hook.matcher = "bash";
  hook.command = Script("block.sh", "cat >/dev/null; printf '{\"decision\":\"block\",\"reason\":\"nope\"}'");
  Coordinator runner({hook});

  Outcome outcome = runner.Run(protocol::HookEvent::kPreToolUse, "bash",
                                   nlohmann::json{{"tool_name", "bash"}}, root_);
  EXPECT_TRUE(outcome.blocked);
  EXPECT_EQ(outcome.reason, "nope");
  EXPECT_TRUE(outcome.ran);
}

TEST_F(HooksTest, MatcherAndEventAreHonored) {
  config::HookConfig hook;
  hook.event = "PreToolUse";
  hook.matcher = "bash";
  hook.command = Script("block.sh", "printf '{\"decision\":\"block\",\"reason\":\"nope\"}'");
  Coordinator runner({hook});

  EXPECT_FALSE(runner.Run(protocol::HookEvent::kPreToolUse, "read", nlohmann::json(), root_)
                   .blocked);
  EXPECT_FALSE(runner.Run(protocol::HookEvent::kPostToolUse, "bash", nlohmann::json(), root_)
                   .blocked);
}

TEST_F(HooksTest, SystemMessageIsReadWithoutBlocking) {
  config::HookConfig hook;
  hook.event = "SessionStart";
  hook.command = Script("notice.sh", "cat >/dev/null; printf '{\"systemMessage\":\"hello\"}'");
  Coordinator runner({hook});
  Outcome outcome =
      runner.Run(protocol::HookEvent::kSessionStart, "", nlohmann::json(), root_);
  EXPECT_FALSE(outcome.blocked);
  EXPECT_EQ(outcome.system_message, "hello");
}

TEST_F(HooksTest, PayloadReachesStdin) {
  config::HookConfig hook;
  hook.event = "UserPromptSubmit";
  hook.command = Script("echo.sh", "read line; printf '{\"systemMessage\":\"seen\"}'");
  Coordinator runner({hook});
  nlohmann::json payload =
      Payload(protocol::HookEvent::kUserPromptSubmit, "s", "", nlohmann::json(), nlohmann::json(), "hi");
  Outcome outcome =
      runner.Run(protocol::HookEvent::kUserPromptSubmit, "", payload, root_);
  EXPECT_FALSE(outcome.blocked);
  EXPECT_EQ(outcome.system_message, "seen");
}

}  // namespace
}  // namespace mcode::agent_modules::plugin_hooks
