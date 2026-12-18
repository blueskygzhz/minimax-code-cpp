#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "agent-tools/tool_search.h"

namespace mcode::agent_tools {
namespace {

using json = nlohmann::json;

// A deferred tool stand-in that counts how often it runs.
class FakeTool : public agent_core::Tool {
 public:
  FakeTool(std::string name, std::string description, std::atomic<int>* runs = nullptr)
      : runs_(runs) {
    definition_.name = std::move(name);
    definition_.description = std::move(description);
    definition_.schema = {{"type", "object"}, {"properties", {{"city", {{"type", "string"}}}}}};
  }
  const agent_core::ToolDefinition& Definition() const override { return definition_; }
  agent_core::ToolResult Execute(const json&) override {
    if (runs_ != nullptr) ++*runs_;
    return {definition_.name, "ran", false, false, {}};
  }

 private:
  agent_core::ToolDefinition definition_;
  std::atomic<int>* runs_;
};

std::vector<std::unique_ptr<FakeTool>> Pool() {
  std::vector<std::unique_ptr<FakeTool>> tools;
  tools.push_back(std::make_unique<FakeTool>("weather__get_weather",
                                             "Get the current weather for a city"));
  tools.push_back(std::make_unique<FakeTool>("github__create_issue",
                                             "Open a new issue in a repository"));
  tools.push_back(std::make_unique<FakeTool>("calendar__list_events",
                                             "List calendar events in a date range"));
  return tools;
}

std::vector<const agent_core::Tool*> AsConst(const std::vector<std::unique_ptr<FakeTool>>& pool) {
  std::vector<const agent_core::Tool*> out;
  for (const auto& tool : pool) out.push_back(tool.get());
  return out;
}

std::vector<agent_core::Tool*> AsMutable(const std::vector<std::unique_ptr<FakeTool>>& pool) {
  std::vector<agent_core::Tool*> out;
  for (const auto& tool : pool) out.push_back(tool.get());
  return out;
}

std::string RunSearch(const std::vector<std::unique_ptr<FakeTool>>& pool, const json& args) {
  auto tool = MakeToolSearchTool(AsMutable(pool), ToolSearchSettings{});
  return tool->Execute(args).text;
}

TEST(ToolSearchTest, EstimatesAsciiFourPerTokenAndOnePerOtherCodePoint) {
  agent_core::ToolDefinition ascii;
  ascii.name = "a";
  ascii.description = "";
  ascii.schema = json::object();
  const std::size_t bytes = json{{"name", "a"}, {"description", ""}, {"schema", json::object()}}.dump().size();
  EXPECT_EQ(EstimateToolDefinitionTokens(ascii), static_cast<std::int64_t>((bytes + 3) / 4));

  // Two Chinese characters are two code points: one extra token each, the ASCII part unchanged.
  agent_core::ToolDefinition cjk = ascii;
  cjk.description = "天气";
  EXPECT_EQ(EstimateToolDefinitionTokens(cjk) - EstimateToolDefinitionTokens(ascii), 2);
}

TEST(ToolSearchTest, DefersWhenMoreThanSixtyFourMcpToolsAreConfigured) {
  std::vector<std::unique_ptr<FakeTool>> many;
  for (int i = 0; i < 65; ++i) many.push_back(std::make_unique<FakeTool>("s__t" + std::to_string(i), "x"));
  EXPECT_TRUE(ShouldDeferMcpTools(AsConst(many), 1000000, ToolSearchSettings{}));
  many.pop_back();
  EXPECT_FALSE(ShouldDeferMcpTools(AsConst(many), 1000000, ToolSearchSettings{}));
}

TEST(ToolSearchTest, FixedBudgetAndWindowRatioDecideTheDeferral) {
  // Ten short definitions come to roughly 300 tokens in all.
  std::vector<std::unique_ptr<FakeTool>> small;
  for (int i = 0; i < 10; ++i) small.push_back(std::make_unique<FakeTool>("s__small" + std::to_string(i), "short"));
  // A window of 1,000 tokens caps the threshold at 15% = 150; the ten tools exceed it.
  EXPECT_TRUE(ShouldDeferMcpTools(AsConst(small), 1000, ToolSearchSettings{}));
  // A window of 10,000 tokens leaves the threshold at 1,500: the same tools fit.
  EXPECT_FALSE(ShouldDeferMcpTools(AsConst(small), 10000, ToolSearchSettings{}));
  // An unknown window keeps the fixed 27,500-token budget, which they also fit.
  EXPECT_FALSE(ShouldDeferMcpTools(AsConst(small), 0, ToolSearchSettings{}));

  std::vector<std::unique_ptr<FakeTool>> large;
  const std::string long_text(4000, 'd');
  for (int i = 0; i < 30; ++i) large.push_back(std::make_unique<FakeTool>("s__big" + std::to_string(i), long_text));
  // Thirty ~1,000-token definitions exceed the fixed budget even with the window unknown.
  EXPECT_TRUE(ShouldDeferMcpTools(AsConst(large), 0, ToolSearchSettings{}));
}

TEST(ToolSearchTest, RespectsEnabledAndMinimumCount) {
  auto pool = Pool();
  ToolSearchSettings off;
  off.enabled = false;
  EXPECT_FALSE(ShouldDeferMcpTools(AsConst(pool), 1000000, off));
  ToolSearchSettings needs_four;
  needs_four.min_defer_count = 4;
  EXPECT_FALSE(ShouldDeferMcpTools(AsConst(pool), 1000000, needs_four));
  EXPECT_FALSE(ShouldDeferMcpTools({}, 1000000, ToolSearchSettings{}));
}

TEST(ToolSearchTest, KeywordSearchRanksTheMatchingToolFirst) {
  auto pool = Pool();
  // Every fixture schema has a `city` property, so the query uses a word only one tool carries.
  const std::string text = RunSearch(pool, json{{"query", "weather"}});
  ASSERT_EQ(text.rfind("name: weather__get_weather\n", 0), 0u) << text;
  EXPECT_EQ(text.find("calendar__list_events"), std::string::npos);
}

TEST(ToolSearchTest, ChineseQueryMatchesChineseDescriptions) {
  std::vector<std::unique_ptr<FakeTool>> pool;
  pool.push_back(std::make_unique<FakeTool>("s__weather", "查询城市的天气预报"));
  pool.push_back(std::make_unique<FakeTool>("s__mail", "发送电子邮件"));
  const std::string text = RunSearch(pool, json{{"query", "天气"}});
  EXPECT_EQ(text.rfind("name: s__weather\n", 0), 0u) << text;
}

TEST(ToolSearchTest, RegexFilterAndNoMatch) {
  auto pool = Pool();
  const std::string filtered = RunSearch(pool, json{{"regex", "^github__"}});
  EXPECT_EQ(filtered.rfind("name: github__create_issue\n", 0), 0u) << filtered;
  EXPECT_EQ(RunSearch(pool, json{{"query", "spaceship"}}), "No deferred tools matched.");
}

TEST(ToolSearchTest, RejectsMissingFilterAndBadRegex) {
  auto pool = Pool();
  auto tool = MakeToolSearchTool(AsMutable(pool), ToolSearchSettings{});
  const auto empty = tool->Execute(json::object());
  EXPECT_TRUE(empty.is_error);
  EXPECT_EQ(empty.text, "Provide at least one of `query` or `regex`.");
  const auto bad = tool->Execute(json{{"regex", "("}});
  EXPECT_TRUE(bad.is_error);
}

TEST(ToolSearchTest, TopKIsCappedAtTheMaximum) {
  std::vector<std::unique_ptr<FakeTool>> pool;
  for (int i = 0; i < 30; ++i) pool.push_back(std::make_unique<FakeTool>("s__tool" + std::to_string(i), "shared keyword"));
  const std::string text = RunSearch(pool, json{{"query", "keyword"}, {"top_k", 99}});
  int names = 0;
  for (std::size_t at = text.find("name: "); at != std::string::npos; at = text.find("name: ", at + 1)) ++names;
  EXPECT_EQ(names, 20);
  const std::string small = RunSearch(pool, json{{"query", "keyword"}, {"top_k", 2}});
  names = 0;
  for (std::size_t at = small.find("name: "); at != std::string::npos; at = small.find("name: ", at + 1)) ++names;
  EXPECT_EQ(names, 2);
}

TEST(ToolSearchTest, ResolvesTheTargetWithObjectOrJsonArguments) {
  auto pool = Pool();
  const std::vector<agent_core::Tool*> deferred = AsMutable(pool);
  std::string error;
  const auto object = ResolveMcpInvoke(
      json{{"tool_name", "weather__get_weather"}, {"arguments", {{"city", "北京"}}}}, deferred, error);
  ASSERT_TRUE(object.has_value()) << error;
  EXPECT_EQ(object->name, "weather__get_weather");
  EXPECT_EQ(object->arguments["city"], "北京");

  const auto encoded = ResolveMcpInvoke(
      json{{"tool_name", "weather__get_weather"}, {"arguments_json", "{\"city\":\"上海\"}"}}, deferred, error);
  ASSERT_TRUE(encoded.has_value()) << error;
  EXPECT_EQ(encoded->arguments["city"], "上海");

  const auto none = ResolveMcpInvoke(json{{"tool_name", "weather__get_weather"}}, deferred, error);
  ASSERT_TRUE(none.has_value()) << error;
  EXPECT_TRUE(none->arguments.is_object());
}

TEST(ToolSearchTest, RefusesUnknownTargetsAndAmbiguousArguments) {
  auto pool = Pool();
  const std::vector<agent_core::Tool*> deferred = AsMutable(pool);
  std::string error;
  EXPECT_FALSE(ResolveMcpInvoke(json{{"tool_name", "rm_everything"}}, deferred, error).has_value());
  EXPECT_NE(error.find("is not a deferred tool"), std::string::npos);
  EXPECT_FALSE(ResolveMcpInvoke(json{{"arguments", json::object()}}, deferred, error).has_value());
  EXPECT_FALSE(ResolveMcpInvoke(json{{"tool_name", "weather__get_weather"},
                                     {"arguments", json::object()},
                                     {"arguments_json", "{}"}},
                                deferred, error)
                   .has_value());
  EXPECT_NE(error.find("never both"), std::string::npos);
  EXPECT_FALSE(ResolveMcpInvoke(json{{"tool_name", "weather__get_weather"},
                                     {"arguments_json", "[1,2]"}},
                                deferred, error)
                   .has_value());
}

TEST(ToolSearchTest, McpInvokeNeverRunsItsTargetItself) {
  std::atomic<int> runs{0};
  std::vector<std::unique_ptr<FakeTool>> pool;
  pool.push_back(std::make_unique<FakeTool>("weather__get_weather", "weather", &runs));
  auto gateway = MakeMcpInvokeTool(AsMutable(pool));
  const agent_core::ToolResult result =
      gateway->Execute(json{{"tool_name", "weather__get_weather"}});
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(runs.load(), 0);
}

TEST(ToolSearchTest, CatalogListsDeferredNamesOnly) {
  EXPECT_EQ(RenderDeferredToolCatalog({}), "");
  auto pool = Pool();
  const std::string catalog = RenderDeferredToolCatalog(AsConst(pool));
  EXPECT_NE(catalog.find("<deferred-tool-catalog>"), std::string::npos);
  EXPECT_NE(catalog.find("- weather__get_weather\n"), std::string::npos);
  EXPECT_NE(catalog.find("call `mcp_invoke`"), std::string::npos);
  // Descriptions are not part of the catalog: tool_search returns them.
  EXPECT_EQ(catalog.find("Get the current weather"), std::string::npos);
}

}  // namespace
}  // namespace mcode::agent_tools
