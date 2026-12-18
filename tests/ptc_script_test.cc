#include <gtest/gtest.h>
#include <openssl/sha.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent-core/tools.h"
#include "agent-tools/ptc_script.h"
#include "agent-tools/ptc_tool.h"
#include "config/config.h"

namespace mcode::agent_tools {
namespace fs = std::filesystem;
namespace {

using json = nlohmann::json;

constexpr std::size_t kLimit = 256 * 1024;

class ScopedEnv {
 public:
  explicit ScopedEnv(std::string name) : name_(std::move(name)) {
    if (const char* value = std::getenv(name_.c_str()); value != nullptr) {
      had_previous_ = true;
      previous_ = value;
    }
  }
  ~ScopedEnv() {
    if (had_previous_) {
      setenv(name_.c_str(), previous_.c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
  }
  void Set(const std::string& value) { setenv(name_.c_str(), value.c_str(), 1); }

 private:
  std::string name_;
  std::string previous_;
  bool had_previous_ = false;
};

std::string Sha256Hex(const std::string& bytes) {
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest);
  std::string hex;
  char pair[3];
  for (unsigned char byte : digest) {
    std::snprintf(pair, sizeof(pair), "%02x", byte);
    hex += pair;
  }
  return hex;
}

std::string ReadFile(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Each test gets a scratch tree: scripts/ is an allowed root, outside/ is not, workspace/ is where
// relative specifiers start, and session/ptc-scripts is the saved-script directory.
class PtcScriptFixture : public ::testing::Test {
 protected:
  void SetUp() override {
    static int counter = 0;
    root_ = fs::temp_directory_path() /
            ("mcode-ptc-script-" + std::to_string(getpid()) + "-" + std::to_string(++counter));
    scripts_ = root_ / "scripts";
    outside_ = root_ / "outside";
    workspace_ = root_ / "workspace";
    saved_ = root_ / "session" / "ptc-scripts";
    fs::create_directories(scripts_ / "a");
    fs::create_directories(outside_);
    fs::create_directories(workspace_);
  }
  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  void Write(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << text;
  }

  fs::path root_, scripts_, outside_, workspace_, saved_;
};

// --- Path rules (pure C++: the host checks every import) --------------------------------------

TEST_F(PtcScriptFixture, ResolvesAFileInsideARootAndHashesIt) {
  Write(scripts_ / "a" / "b.js", "abc");
  const PtcScriptReadResult read = ReadPtcScript(scripts_ / "a" / "b.js", {scripts_});
  ASSERT_TRUE(read.ok) << read.error;
  EXPECT_EQ(read.script.path, fs::canonical(scripts_ / "a" / "b.js").string());
  EXPECT_EQ(read.script.source, "abc");
  // SHA-256 of "abc", the FIPS 180-2 test vector.
  EXPECT_EQ(read.script.sha256,
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST_F(PtcScriptFixture, AcceptsAnMjsFileAndAPathThatLeavesAndReentersTheRoot) {
  Write(scripts_ / "a" / "b.mjs", "export const v = 1;");
  const PtcScriptReadResult read =
      ReadPtcScript(scripts_ / "a" / ".." / "a" / "b.mjs", {scripts_});
  ASSERT_TRUE(read.ok) << read.error;
  EXPECT_EQ(read.script.source, "export const v = 1;");

  // The extension is matched without regard to case, as the reference loader does.
  Write(scripts_ / "Upper.JS", "export {};");
  EXPECT_TRUE(ReadPtcScript(scripts_ / "Upper.JS", {scripts_}).ok);
}

TEST_F(PtcScriptFixture, RefusesAParentDirectoryEscapeOutOfTheRoot) {
  Write(outside_ / "x.js", "export const x = 1;");
  const PtcScriptReadResult read = ReadPtcScript(scripts_ / ".." / "outside" / "x.js", {scripts_});
  EXPECT_FALSE(read.ok);
  EXPECT_NE(read.error.find("outside the allowed directories"), std::string::npos) << read.error;
  EXPECT_NE(read.error.find("Allowed directories: " + scripts_.string()), std::string::npos)
      << read.error;
}

TEST_F(PtcScriptFixture, RefusesAnAbsolutePathOutsideTheRoot) {
  Write(outside_ / "x.js", "export const x = 1;");
  const PtcScriptReadResult read = ReadPtcScript(outside_ / "x.js", {scripts_});
  EXPECT_FALSE(read.ok);
  EXPECT_NE(read.error.find("outside the allowed directories"), std::string::npos) << read.error;
}

TEST_F(PtcScriptFixture, RefusesASymlinkThatPointsOutsideTheRoot) {
  Write(outside_ / "x.js", "export const x = 1;");
  fs::create_symlink(outside_ / "x.js", scripts_ / "link.js");
  fs::create_symlink(outside_, scripts_ / "out");
  const PtcScriptReadResult file_link = ReadPtcScript(scripts_ / "link.js", {scripts_});
  EXPECT_FALSE(file_link.ok);
  EXPECT_NE(file_link.error.find("outside the allowed directories"), std::string::npos)
      << file_link.error;
  // A symlinked directory is followed too: the file is reached through it, outside the root.
  const PtcScriptReadResult dir_link = ReadPtcScript(scripts_ / "out" / "x.js", {scripts_});
  EXPECT_FALSE(dir_link.ok);
  EXPECT_NE(dir_link.error.find("outside the allowed directories"), std::string::npos)
      << dir_link.error;
}

TEST_F(PtcScriptFixture, AcceptsASymlinkThatStaysInsideTheRoot) {
  Write(scripts_ / "a" / "b.js", "abc");
  fs::create_symlink(scripts_ / "a" / "b.js", scripts_ / "alias.js");
  const PtcScriptReadResult read = ReadPtcScript(scripts_ / "alias.js", {scripts_});
  ASSERT_TRUE(read.ok) << read.error;
  EXPECT_EQ(read.script.path, fs::canonical(scripts_ / "a" / "b.js").string());
}

TEST_F(PtcScriptFixture, RefusesAMissingFileANonScriptFileAndAFifo) {
  Write(scripts_ / "data.json", "{}");
  const PtcScriptReadResult missing = ReadPtcScript(scripts_ / "missing.js", {scripts_});
  EXPECT_FALSE(missing.ok);
  EXPECT_NE(missing.error.find("was not found"), std::string::npos) << missing.error;

  const PtcScriptReadResult not_script = ReadPtcScript(scripts_ / "data.json", {scripts_});
  EXPECT_FALSE(not_script.ok);
  EXPECT_NE(not_script.error.find("must be a .mjs or .js file"), std::string::npos)
      << not_script.error;

  // A FIFO is refused without blocking the host on a writer that never comes.
  ASSERT_EQ(mkfifo((scripts_ / "pipe.js").c_str(), 0600), 0);
  const PtcScriptReadResult fifo = ReadPtcScript(scripts_ / "pipe.js", {scripts_});
  EXPECT_FALSE(fifo.ok);
  EXPECT_NE(fifo.error.find("is not a regular file"), std::string::npos) << fifo.error;
}

TEST_F(PtcScriptFixture, RefusesNoRootsAtAll) {
  Write(scripts_ / "a" / "b.js", "abc");
  const PtcScriptReadResult read = ReadPtcScript(scripts_ / "a" / "b.js", {});
  EXPECT_FALSE(read.ok);
  EXPECT_NE(read.error.find("outside the allowed directories"), std::string::npos) << read.error;
}

// --- Size and encoding ------------------------------------------------------------------------

TEST_F(PtcScriptFixture, AcceptsTheLimitAndRefusesOneByteMore) {
  Write(scripts_ / "at-limit.js", std::string(kLimit, 'a'));
  Write(scripts_ / "over.js", std::string(kLimit + 1, 'a'));

  const PtcScriptReadResult at = ReadPtcScript(scripts_ / "at-limit.js", {scripts_});
  ASSERT_TRUE(at.ok) << at.error;
  EXPECT_EQ(at.script.source.size(), kLimit);

  const PtcScriptReadResult over = ReadPtcScript(scripts_ / "over.js", {scripts_});
  EXPECT_FALSE(over.ok);
  EXPECT_NE(over.error.find("over the 262144-byte limit"), std::string::npos) << over.error;
}

TEST_F(PtcScriptFixture, RefusesAScriptThatIsNotUtf8) {
  Write(scripts_ / "bad.js", std::string("\xff\xfe", 2));
  const PtcScriptReadResult read = ReadPtcScript(scripts_ / "bad.js", {scripts_});
  EXPECT_FALSE(read.ok);
  EXPECT_NE(read.error.find("not valid UTF-8"), std::string::npos) << read.error;
}

// --- save_run_code_script ---------------------------------------------------------------------

agent_core::ToolResult SaveWith(const fs::path& dir, const std::string& name,
                                const std::string& code) {
  auto tool = MakeSaveRunCodeScriptTool(dir);
  return tool->Execute(json{{"name", name}, {"code", code}});
}

TEST_F(PtcScriptFixture, SaveWritesTheFileWholeAndLeavesNoTemporaryFile) {
  const std::string code = "export default async function (args) { return args.n; }\n";
  const agent_core::ToolResult result = SaveWith(saved_, "session-stats", code);
  ASSERT_FALSE(result.is_error) << result.text;
  EXPECT_EQ(ReadFile(saved_ / "session-stats.js"), code);
  EXPECT_NE(result.text.find(Sha256Hex(code)), std::string::npos) << result.text;
  EXPECT_NE(result.text.find("await import(" + json((saved_ / "session-stats.js").string()).dump()),
            std::string::npos)
      << result.text;
  std::size_t entries = 0;
  for (const fs::directory_entry& entry : fs::directory_iterator(saved_)) {
    EXPECT_EQ(entry.path().filename().string(), "session-stats.js");
    ++entries;
  }
  EXPECT_EQ(entries, 1u);
}

TEST_F(PtcScriptFixture, SaveOfAnExistingNameReturnsExistsAndKeepsTheOriginalBytes) {
  const std::string first = "export const v = 1;\n";
  ASSERT_FALSE(SaveWith(saved_, "stable", first).is_error);

  const agent_core::ToolResult again = SaveWith(saved_, "stable", "export const v = 2;\n");
  EXPECT_TRUE(again.is_error);
  EXPECT_EQ(again.error_code, "PTC_SCRIPT_SAVE_EXISTS");
  EXPECT_NE(again.text.find("already exists"), std::string::npos) << again.text;
  EXPECT_EQ(ReadFile(saved_ / "stable.js"), first);
}

TEST_F(PtcScriptFixture, SaveRefusesIllegalNamesAndWritesNothing) {
  const std::vector<std::string> names = {
      "",       "../escape", "a/b",  "a.b",   "a b",
      "..",     ".hidden",   "naïve", std::string(65, 'a'),
  };
  for (const std::string& name : names) {
    const agent_core::ToolResult result = SaveWith(saved_, name, "export {};");
    EXPECT_TRUE(result.is_error) << "name: " << name;
    EXPECT_EQ(result.error_code, "PTC_SCRIPT_SAVE_FAILED") << "name: " << name;
  }
  EXPECT_FALSE(fs::exists(saved_ / "escape.js"));
  EXPECT_FALSE(fs::exists(root_ / "escape.js"));
  EXPECT_FALSE(fs::exists(saved_) && !fs::is_empty(saved_));
}

TEST_F(PtcScriptFixture, SaveAcceptsTheAllowedNameCharactersAndTheLengthLimit) {
  EXPECT_TRUE(IsValidPtcScriptName("Session_stats-2"));
  EXPECT_TRUE(IsValidPtcScriptName(std::string(64, 'z')));
  EXPECT_FALSE(IsValidPtcScriptName(std::string(65, 'z')));
  const agent_core::ToolResult result = SaveWith(saved_, std::string(64, 'z'), "export {};");
  EXPECT_FALSE(result.is_error) << result.text;
  EXPECT_TRUE(fs::exists(saved_ / (std::string(64, 'z') + ".js")));
}

TEST_F(PtcScriptFixture, SaveRefusesEmptyAndOversizedCode) {
  const agent_core::ToolResult empty = SaveWith(saved_, "empty", "");
  EXPECT_TRUE(empty.is_error);
  EXPECT_EQ(empty.error_code, "PTC_SCRIPT_SAVE_FAILED");
  EXPECT_FALSE(fs::exists(saved_ / "empty.js"));

  const agent_core::ToolResult over = SaveWith(saved_, "over", std::string(kLimit + 1, ' '));
  EXPECT_TRUE(over.is_error);
  EXPECT_FALSE(fs::exists(saved_ / "over.js"));

  const agent_core::ToolResult at = SaveWith(saved_, "at", std::string(kLimit, ' '));
  EXPECT_FALSE(at.is_error) << at.text;
  EXPECT_EQ(ReadFile(saved_ / "at.js").size(), kLimit);
}

TEST_F(PtcScriptFixture, SaveToolRefusesArgumentsThatAreNotStrings) {
  auto tool = MakeSaveRunCodeScriptTool(saved_);
  const agent_core::ToolResult result = tool->Execute(json{{"name", 3}, {"code", "x"}});
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.error_code, "PTC_INVALID_ARGUMENT");
  EXPECT_FALSE(fs::exists(saved_));
}

TEST_F(PtcScriptFixture, SaveToolIsADirectToolNotARunCodeChild) {
  EXPECT_EQ(MakeSaveRunCodeScriptTool(saved_)->Definition().name, "save_run_code_script");
  EXPECT_TRUE(IsPtcDirectOnlyToolName("save_run_code_script"));
  auto run_code = MakeRunCodeTool(workspace_, {"read", "save_run_code_script"});
  const std::string& description = run_code->Definition().description;
  EXPECT_NE(description.find("Available child tools: read."), std::string::npos) << description;
  EXPECT_EQ(description.find("save_run_code_script"), std::string::npos) << description;
}

// --- Config: ptcScripts -----------------------------------------------------------------------

TEST_F(PtcScriptFixture, ConfigReadsPtcScriptsAndResolvesRelativeEntries) {
  EXPECT_TRUE(config::DefaultConfig().ptc_scripts.empty());

  Write(root_ / "config.json",
        R"({"ptcScripts": ["/abs/scripts", "rel/scripts"]})");
  config::Config loaded;
  std::string error;
  ASSERT_TRUE(config::LoadConfigFile(root_ / "config.json", loaded, error)) << error;
  ASSERT_EQ(loaded.ptc_scripts.size(), 2u);
  EXPECT_EQ(loaded.ptc_scripts[0], "/abs/scripts");
  EXPECT_EQ(loaded.ptc_scripts[1], (root_ / "rel" / "scripts").lexically_normal().string());

  Write(root_ / "bad.json", R"({"ptcScripts": "scripts"})");
  config::Config rejected;
  EXPECT_FALSE(config::LoadConfigFile(root_ / "bad.json", rejected, error));
  EXPECT_NE(error.find("ptcScripts must be a list"), std::string::npos) << error;
}

// --- Real worker end to end (MCODE_PTC_E2E_NODE) ----------------------------------------------
//
// These run the real QuickJS worker under a Node.js >=16 binary. Set MCODE_PTC_E2E_NODE to that
// binary (dependencies installed with `npm ci`); without it they are skipped, not passed.

#define REQUIRE_PTC_E2E_NODE()                                                  \
  const char* e2e_node = std::getenv("MCODE_PTC_E2E_NODE");                     \
  if (e2e_node == nullptr || *e2e_node == '\0') {                               \
    GTEST_SKIP() << "MCODE_PTC_E2E_NODE not set: the real worker was not run";  \
  }                                                                             \
  ScopedEnv node_env("MINIMAX_NODE");                                           \
  node_env.Set(e2e_node)

agent_core::ToolResult RunProgram(const fs::path& workspace, const std::vector<fs::path>& roots,
                                  const std::string& code) {
  auto tool = MakeRunCodeTool(workspace, {"read", "save_run_code_script"}, nullptr, nullptr,
                              nullptr, nullptr, nullptr, roots);
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  if (nested != nullptr) {
    nested->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });
  }
  return tool->Execute(json{{"code", code}, {"description", "script import test"}});
}

bool EndsWith(const std::string& text, const std::string& suffix) {
  return text.size() >= suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// A JavaScript string literal for a path.
std::string Literal(const fs::path& path) { return json(path.string()).dump(); }

// The record line the host writes for one import (path, scope and digest).
std::string RecordLine(const fs::path& real_path, const std::string& source) {
  return json{{"path", real_path.string()}, {"scope", "ptc-script"}, {"sha256", Sha256Hex(source)}}
      .dump();
}

TEST_F(PtcScriptFixture, RunCodeImportsAHelperFromAnAllowedRootAndRecordsIt) {
  REQUIRE_PTC_E2E_NODE();
  const std::string helper = "export function double(x) { return x * 2; }\n";
  Write(scripts_ / "helper.mjs", helper);

  const agent_core::ToolResult result =
      RunProgram(workspace_, {scripts_},
                 "const helper = await import(" + Literal(scripts_ / "helper.mjs") +
                     "); return helper.double(21);");
  EXPECT_FALSE(result.is_error) << result.text;
  const std::string record = RecordLine(fs::canonical(scripts_ / "helper.mjs"), helper);
  EXPECT_EQ(result.text, "<ptc_script_imports>\n" + record + "\n</ptc_script_imports>\n42")
      << result.text;
}

TEST_F(PtcScriptFixture, RunCodeResolvesAModuleItImportsRelativeToItself) {
  REQUIRE_PTC_E2E_NODE();
  const std::string math = "export function add(a, b) { return a + b; }\n";
  const std::string helper =
      "import { add } from './lib/math.mjs';\nexport const sum = (a, b) => add(a, b);\n";
  Write(scripts_ / "lib" / "math.mjs", math);
  Write(scripts_ / "helper.mjs", helper);

  const agent_core::ToolResult result =
      RunProgram(workspace_, {scripts_},
                 "const helper = await import(" + Literal(scripts_ / "helper.mjs") +
                     "); return helper.sum(2, 3);");
  EXPECT_FALSE(result.is_error) << result.text;
  EXPECT_NE(result.text.find(RecordLine(fs::canonical(scripts_ / "helper.mjs"), helper)),
            std::string::npos)
      << result.text;
  EXPECT_NE(result.text.find(RecordLine(fs::canonical(scripts_ / "lib" / "math.mjs"), math)),
            std::string::npos)
      << result.text;
  EXPECT_TRUE(EndsWith(result.text, "\n5")) << result.text;
}

TEST_F(PtcScriptFixture, RunCodeCatchesAFailedImportAsAnOrdinaryError) {
  REQUIRE_PTC_E2E_NODE();
  const agent_core::ToolResult result = RunProgram(
      workspace_, {scripts_},
      "let caught = 'none';"
      "try { await import(" + Literal(scripts_ / "missing.mjs") + "); }"
      "catch (error) { caught = 'caught: ' + error.message; }"
      "return caught;");
  EXPECT_FALSE(result.is_error) << result.text;
  EXPECT_NE(result.text.find("caught: run_code script was not found:"), std::string::npos)
      << result.text;
  EXPECT_NE(result.text.find("Allowed directories: " + scripts_.string()), std::string::npos)
      << result.text;
  // Nothing was imported, so the result carries no import record.
  EXPECT_EQ(result.text.find("ptc_script_imports"), std::string::npos) << result.text;
}

TEST_F(PtcScriptFixture, RunCodeCatchesEveryRefusedSpecifierKind) {
  REQUIRE_PTC_E2E_NODE();
  Write(outside_ / "x.mjs", "export const x = 1;");
  fs::create_symlink(outside_ / "x.mjs", scripts_ / "link.mjs");
  const agent_core::ToolResult result = RunProgram(
      workspace_, {scripts_},
      "const refused = [];"
      "for (const specifier of [" +
          Literal(scripts_ / ".." / "outside" / "x.mjs") + ", " +
          Literal(scripts_ / "link.mjs") + ", 'node:fs', 'fs', 'https://example.com/x.mjs']) {"
      "  try { await import(specifier); refused.push('loaded:' + specifier); }"
      "  catch (error) { refused.push(error.message); }"
      "}"
      "return refused;");
  EXPECT_FALSE(result.is_error) << result.text;
  // The parent-directory path and the symlink are both refused; the builtins and bare names too.
  const std::string text = result.text;
  EXPECT_EQ(text.find("loaded:"), std::string::npos) << text;
  EXPECT_NE(text.find("outside the allowed directories"), std::string::npos) << text;
  EXPECT_NE(text.find("cannot import node:fs"), std::string::npos) << text;
  EXPECT_NE(text.find("bare module name fs"), std::string::npos) << text;
  EXPECT_NE(text.find("cannot import https:"), std::string::npos) << text;
}

TEST_F(PtcScriptFixture, RunCodeRunsASavedScriptThroughAnImportOfItsPath) {
  REQUIRE_PTC_E2E_NODE();
  const std::string code = "export default async function (args) { return args.n + 1; }\n";
  const agent_core::ToolResult saved = SaveWith(saved_, "plus-one", code);
  ASSERT_FALSE(saved.is_error) << saved.text;

  const agent_core::ToolResult result = RunProgram(
      workspace_, {saved_},
      "const mod = await import(" + Literal(saved_ / "plus-one.js") +
          "); return await mod.default({ n: 41 });");
  EXPECT_FALSE(result.is_error) << result.text;
  EXPECT_NE(result.text.find(RecordLine(fs::canonical(saved_ / "plus-one.js"), code)),
            std::string::npos)
      << result.text;
  EXPECT_TRUE(EndsWith(result.text, "\n42")) << result.text;
}

TEST_F(PtcScriptFixture, AnImportedModuleRunsOnTheProgramsComputeBudget) {
  REQUIRE_PTC_E2E_NODE();
  Write(scripts_ / "spin.mjs", "export const spin = (() => { while (true) {} })();\n");
  const agent_core::ToolResult result = RunProgram(
      workspace_, {scripts_},
      "await import(" + Literal(scripts_ / "spin.mjs") + "); return 'done';");
  EXPECT_TRUE(result.is_error) << result.text;
  EXPECT_EQ(result.error_code, "compute_budget_exceeded") << result.text;
}

TEST_F(PtcScriptFixture, SaveToolIsADirectStubInsideRunCode) {
  REQUIRE_PTC_E2E_NODE();
  const agent_core::ToolResult result = RunProgram(
      workspace_, {saved_},
      "let message = '';"
      "try { tools.save_run_code_script({ name: 'from-run', code: 'export {};' }); }"
      "catch (error) { message = error.message; }"
      "return [typeof tools.save_run_code_script,"
      "        Object.keys(tools).includes('save_run_code_script'), message];");
  EXPECT_FALSE(result.is_error) << result.text;
  EXPECT_NE(result.text.find("save_run_code_script 只能直接调用"), std::string::npos) << result.text;
  EXPECT_NE(result.text.find("\"function\""), std::string::npos) << result.text;
  EXPECT_NE(result.text.find("false"), std::string::npos) << result.text;
  EXPECT_FALSE(fs::exists(saved_ / "from-run.js"));
}

}  // namespace
}  // namespace mcode::agent_tools
