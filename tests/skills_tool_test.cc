#include <filesystem>
#include <fstream>
#include <set>
#include <string>

#include <gtest/gtest.h>
#include <unistd.h>

#include "agent-extension/skills.h"

namespace mcode::agent_extension {
namespace fs = std::filesystem;

namespace {

class SkillsToolTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::temp_directory_path() / ("mcode-skill-tool-" + std::to_string(getpid()));
    fs::remove_all(root_);
    fs::create_directories(root_ / "skills" / "pdf");
    std::ofstream(root_ / "skills" / "pdf" / "SKILL.md")
        << "---\nname: pdf\ndescription: reads pdfs\n---\nBody instructions\n";
    registry_ = std::make_unique<agent_modules::skills::Registry>(
        std::vector<agent_modules::skills::SourceRoot>{
            {"global", agent_modules::skills::SourceKind::kGlobal, root_, 0}});
    registry_->Refresh();
  }
  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }
  fs::path root_;
  std::unique_ptr<agent_modules::skills::Registry> registry_;
};

}  // namespace

TEST_F(SkillsToolTest, LoadsTheFullInstructionsAndRecordsTheUse) {
  auto loaded = std::make_shared<std::set<std::string>>();
  SkillsExtensionOptions options;
  options.registry = registry_.get();
  options.loaded_skills = loaded;
  ExtensionSet set;
  set.Add(SkillsExtension(options));

  auto tools = set.Tools(TurnCtx{});
  ASSERT_EQ(tools.size(), 1u);
  const agent_core::ToolResult result = tools[0]->Execute({{"name", "pdf"}});
  EXPECT_FALSE(result.is_error);
  EXPECT_EQ(result.text.rfind("# Skill: pdf\nLocation: ", 0), 0u);
  EXPECT_NE(result.text.find("Body instructions"), std::string::npos);
  EXPECT_TRUE(loaded->count("pdf") == 1);
}

TEST_F(SkillsToolTest, TrimsTheNameAndReportsAMissingSkill) {
  SkillsExtensionOptions options;
  options.registry = registry_.get();
  ExtensionSet set;
  set.Add(SkillsExtension(options));
  auto tools = set.Tools(TurnCtx{});
  ASSERT_EQ(tools.size(), 1u);
  EXPECT_FALSE(tools[0]->Execute({{"name", "  pdf  "}}).is_error);

  const agent_core::ToolResult missing = tools[0]->Execute({{"name", "nope"}});
  EXPECT_TRUE(missing.is_error);
  EXPECT_EQ(missing.text, "Local skill not found: nope");
  EXPECT_TRUE(tools[0]->Execute({{"name", "  "}}).is_error);
}

TEST_F(SkillsToolTest, ToolCanBeDisabled) {
  SkillsExtensionOptions options;
  options.registry = registry_.get();
  options.register_tool = false;
  ExtensionSet set;
  set.Add(SkillsExtension(options));
  EXPECT_TRUE(set.Tools(TurnCtx{}).empty());
}

}  // namespace mcode::agent_extension
