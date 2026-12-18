#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "agent-tools/ptc_return_value.h"

namespace mcode::agent_tools {
namespace {

using json = nlohmann::json;

// Expected values were produced by packages/harness/.../execution/ptc/structured-return.ts
// (Node 22 source-text parsing, as in production) on the same inputs.

TEST(PtcReturnValueTest, FittingValueIsReturnedAsItIs) {
  const std::string value = R"({"small":[1,2,3]})";
  const PtcReturnShortenResult result = ShortenPtcReturnValue(value, 1000);
  EXPECT_EQ(result.report.mode, "none");
  EXPECT_EQ(result.text, value);
}

TEST(PtcReturnValueTest, LongStringKeepsItsStartAndEnd) {
  const std::string value = json{{"a", std::string(300, 'x') + "END"}, {"b", 1}}.dump();
  const PtcReturnShortenResult result = ShortenPtcReturnValue(value, 120);
  EXPECT_EQ(result.report.mode, "structured");
  EXPECT_EQ(result.report.phase, "strings");
  EXPECT_EQ(result.report.string_limit_bytes, 106);
  EXPECT_EQ(result.report.cut_strings, 1);
  EXPECT_EQ(result.report.cut_chars, 218);
  ASSERT_EQ(result.report.cut_string_paths.size(), 1u);
  EXPECT_EQ(result.report.cut_string_paths[0].path, "$.a");
  EXPECT_EQ(result.text.size(), 120u);
  EXPECT_NE(result.text.find("…[218 chars cut]…"), std::string::npos);
  EXPECT_EQ(result.text.substr(result.text.size() - 11), "END\",\"b\":1}");
}

TEST(PtcReturnValueTest, ArrayKeepsFirstAndLastItems) {
  json rows = json::array();
  for (int i = 0; i < 50; ++i) {
    std::string text;
    for (int k = 0; k < 20; ++k) text += "word ";
    rows.push_back(json{{"id", i}, {"text", text}});
  }
  const PtcReturnShortenResult result = ShortenPtcReturnValue(rows.dump(), 600);
  EXPECT_EQ(result.report.phase, "array_items");
  EXPECT_EQ(result.report.array_item_limit, 8);
  EXPECT_EQ(result.report.omitted_items, 42);
  ASSERT_EQ(result.report.omitted_item_paths.size(), 1u);
  EXPECT_EQ(result.report.omitted_item_paths[0].path, "$");
  EXPECT_EQ(result.report.cut_strings, 8);
  EXPECT_NE(result.text.find("\"…[42 items omitted: index 4–45]…\""), std::string::npos);
  EXPECT_LE(result.text.size(), 600u);
}

TEST(PtcReturnValueTest, ObjectKeepsFirstAndLastKeysAndMarksTheRest) {
  // Insertion order matters here: the return value keeps the order the guest produced.
  nlohmann::ordered_json object = nlohmann::ordered_json::object();
  for (int i = 0; i < 40; ++i) object["k" + std::to_string(i)] = i;
  const PtcReturnShortenResult result = ShortenPtcReturnValue(object.dump(), 200);
  EXPECT_EQ(result.report.phase, "object_keys");
  EXPECT_EQ(result.report.object_key_limit, 21);
  EXPECT_EQ(result.report.omitted_keys, 19);
  EXPECT_EQ(result.text,
            R"({"k0":0,"k1":1,"k2":2,"k3":3,"k4":4,"k5":5,"k6":6,"k7":7,"k8":8,"k9":9,"k10":10,)"
            R"("…":"[19 keys omitted]","k30":30,"k31":31,"k32":32,"k33":33,"k34":34,"k35":35,)"
            R"("k36":36,"k37":37,"k38":38,"k39":39})");
}

TEST(PtcReturnValueTest, DepthCollapsesDeepContainers) {
  const std::string value = R"({"a":{"b":{"c":{"d":[1,2,3,4,5,6,7,8,9,10]}}}})";
  const PtcReturnShortenResult result = ShortenPtcReturnValue(value, 40);
  EXPECT_EQ(result.report.phase, "depth");
  EXPECT_EQ(result.report.depth_limit, 3);
  EXPECT_EQ(result.report.collapsed_values, 1);
  ASSERT_EQ(result.report.collapsed_paths.size(), 1u);
  EXPECT_EQ(result.report.collapsed_paths[0].path, "$.a.b.c");
  EXPECT_EQ(result.text, R"({"a":{"b":{"c":"[object with 1 keys]"}}})");
}

TEST(PtcReturnValueTest, JsonInsideAStringIsShownParsedAndShortened) {
  json inner = json::object();
  json files = json::array();
  for (int i = 0; i < 30; ++i) {
    files.push_back(json{{"path", "src/f" + std::to_string(i) + ".ts"}, {"size", i * 10}});
  }
  inner["files"] = files;
  const json value{{"output", inner.dump()}};
  const PtcReturnShortenResult result = ShortenPtcReturnValue(value.dump(), 300);
  EXPECT_EQ(result.report.phase, "array_items");
  EXPECT_EQ(result.report.embedded_json, 1);
  EXPECT_EQ(result.report.omitted_items, 24);
  ASSERT_EQ(result.report.omitted_item_paths.size(), 1u);
  EXPECT_EQ(result.report.omitted_item_paths[0].path, "$.output<json>.files");
  EXPECT_EQ(result.text,
            R"({"output":"{\"files\":[{\"path\":\"src/f0.ts\",\"size\":0},{\"path\":\"src/f1.ts\",)"
            R"(\"size\":10},{\"path\":\"src/f2.ts\",\"size\":20},\"…[24 items omitted: index 3–26]…\",)"
            R"({\"path\":\"src/f27.ts\",\"size\":270},{\"path\":\"src/f28.ts\",\"size\":280},)"
            R"({\"path\":\"src/f29.ts\",\"size\":290}]}"})");
}

TEST(PtcReturnValueTest, InvalidJsonKeepsItsBeginning) {
  const std::string value = "not json not json not json not json";
  const PtcReturnShortenResult result = ShortenPtcReturnValue(value, 20);
  EXPECT_EQ(result.report.mode, "head");
  EXPECT_EQ(result.report.head_reason, "parse_failed");
  EXPECT_EQ(result.text, value.substr(0, 20));
}

TEST(PtcReturnValueTest, BudgetTooSmallForAnySkeletonKeepsTheBeginning) {
  const PtcReturnShortenResult result = ShortenPtcReturnValue(R"({"a":[1,2,3,4,5,6,7,8]})", 5);
  EXPECT_EQ(result.report.mode, "head");
  EXPECT_EQ(result.report.head_reason, "skeleton_over_budget");
  EXPECT_EQ(result.text, R"({"a":)");
}

TEST(PtcReturnValueTest, TooDeepValueKeepsItsBeginning) {
  json value = 1;
  for (int i = 0; i < 600; ++i) value = json::array({value});
  const PtcReturnShortenResult result = ShortenPtcReturnValue(value.dump(), 100);
  EXPECT_EQ(result.report.mode, "head");
  EXPECT_EQ(result.report.head_reason, "too_deep");
}

TEST(PtcReturnValueTest, NoticeNamesTheArtifactOrTheFailureAndTheCutParts) {
  PtcReturnShortenReport report;
  report.mode = "structured";
  report.phase = "array_items";
  report.cut_strings = 8;
  report.cut_string_paths = {{"$[*].text", 8}};
  report.omitted_items = 42;
  report.omitted_item_paths = {{"$", 42}};
  const PtcReturnSpill saved{"file:/data/reports/tool-output/call-abc.txt", ""};
  EXPECT_EQ(PtcReturnTruncationNotice(65000, 90000, &saved, &report),
            "[run_code result truncated: showing 65000 of 90000 bytes. Every key and the structure "
            "are kept. 8 long strings keep only their start and end, each marked "
            "\"…[N chars cut]…\" (at $[*].text). 42 array items are omitted, marked "
            "\"…[N items omitted: index a–b]…\" (at $). The full return value is saved as indented "
            "JSON at file:/data/reports/tool-output/call-abc.txt; read it with the read tool and "
            "continue with offset, or return a smaller value.]");

  const PtcReturnSpill failed{"", "write_failed"};
  EXPECT_NE(PtcReturnTruncationNotice(65000, 90000, &failed, &report)
                .find(" The full return value could not be saved (write_failed) and is unavailable.]"),
            std::string::npos);

  EXPECT_EQ(PtcReturnTruncationNotice(2048, 9000, nullptr, nullptr),
            "[run_code result truncated: showing 2048 of 9000 bytes. Return a smaller value or "
            "aggregate inside the code.]");
}

TEST(PtcReturnValueTest, TruncateKeepsWholeCharacters) {
  const std::string value = "é é";  // 2-byte characters
  EXPECT_EQ(TruncateUtf8(value, 2), "é");
  EXPECT_EQ(TruncateUtf8(value, 1), "");
  EXPECT_EQ(TruncateUtf8(value, 100), value);
}

// Golden cases generated from the upstream module by parity/gen-structured-return-golden.cjs.
// Runs when MCODE_PARITY_DIR points at parity/golden (the check program sets it).
json ReportAsGolden(const PtcReturnShortenResult& result) {
  const auto paths = [](const std::vector<PtcReturnPathCount>& list) {
    json out = json::array();
    for (const PtcReturnPathCount& entry : list) {
      out.push_back(json{{"path", entry.path}, {"count", entry.count}});
    }
    return out;
  };
  const auto text_or_null = [](const std::string& text) {
    return text.empty() ? json(nullptr) : json(text);
  };
  const auto int_or_null = [](const std::optional<std::int64_t>& value) {
    return value ? json(*value) : json(nullptr);
  };
  const PtcReturnShortenReport& report = result.report;
  return json{{"mode", report.mode},
              {"phase", text_or_null(report.phase)},
              {"headReason", text_or_null(report.head_reason)},
              {"stringLimitBytes", int_or_null(report.string_limit_bytes)},
              {"arrayItemLimit", int_or_null(report.array_item_limit)},
              {"objectKeyLimit", int_or_null(report.object_key_limit)},
              {"depthLimit", int_or_null(report.depth_limit)},
              {"cutStrings", report.cut_strings},
              {"cutChars", report.cut_chars},
              {"omittedItems", report.omitted_items},
              {"omittedKeys", report.omitted_keys},
              {"collapsedValues", report.collapsed_values},
              {"embeddedJson", report.embedded_json},
              {"cutStringPaths", paths(report.cut_string_paths)},
              {"omittedItemPaths", paths(report.omitted_item_paths)},
              {"omittedKeyPaths", paths(report.omitted_key_paths)},
              {"collapsedPaths", paths(report.collapsed_paths)},
              {"text", result.text}};
}

TEST(ParityGoldenTest, StructuredReturnMatchesUpstreamCases) {
  const char* dir = std::getenv("MCODE_PARITY_DIR");
  if (dir == nullptr || *dir == '\0') GTEST_SKIP() << "MCODE_PARITY_DIR not set";
  std::ifstream in(std::filesystem::path(dir) / "structured-return.json");
  ASSERT_TRUE(in) << "missing golden file under " << dir;
  const json golden = json::parse(in);
  ASSERT_TRUE(golden.contains("cases"));
  for (const json& item : golden.at("cases")) {
    const std::string name = item.at("name").get<std::string>();
    SCOPED_TRACE(name);
    const PtcReturnShortenResult result = ShortenPtcReturnValue(
        item.at("input").get<std::string>(), item.at("budget").get<std::int64_t>());
    EXPECT_EQ(ReportAsGolden(result), item.at("expect")) << "case " << name;
  }
}

}  // namespace
}  // namespace mcode::agent_tools
