#include <filesystem>
#include <fstream>
#include <string>

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include "agent-tools/builtin_tools.h"
#include "agent-tools/fs_util.h"
#include "agent-tools/permission.h"
#include "agent-modules/permission/rule_model.h"

namespace mcode::agent_tools {
namespace fs = std::filesystem;
namespace {

using nlohmann::json;

class ToolsTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static int counter = 0;
    root_ = fs::temp_directory_path() / ("mcode-tools-" + std::to_string(getpid()) + "-" +
                                         std::to_string(++counter));
    fs::create_directories(root_);
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  void Write(const std::string& relative, const std::string& content) {
    fs::path path = root_ / relative;
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << content;
  }

  std::string ReadFile(const std::string& relative) {
    std::ifstream in(root_ / relative, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  }

  fs::path root_;
};

TEST_F(ToolsTest, ReadAddsLineNumbersAndPreservesTrailingNewline) {
  Write("a.txt", "one\ntwo\nthree\n");
  auto tool = MakeReadTool(root_);
  agent_core::ToolResult out = tool->Execute(json{{"path", "a.txt"}});
  EXPECT_FALSE(out.is_error);
  EXPECT_EQ(out.text, "     1\xe2\x86\x92one\n     2\xe2\x86\x92two\n     3\xe2\x86\x92three\n");
}

TEST_F(ToolsTest, ReadReportsEmptyFileAndDirectories) {
  Write("empty.txt", "");
  auto tool = MakeReadTool(root_);
  EXPECT_EQ(tool->Execute(json{{"path", "empty.txt"}}).text,
            "<system-reminder>Warning: the file exists but the contents are empty.</system-reminder>");
  EXPECT_TRUE(tool->Execute(json{{"path", "."}}).is_error);
  EXPECT_TRUE(tool->Execute(json{{"path", "missing.txt"}}).is_error);
}

TEST_F(ToolsTest, ReadFollowsSymlinksAndPreservesDirectoryError) {
  Write("target.txt", "through link\n");
  fs::create_directory(root_ / "directory");
  fs::create_symlink(root_ / "target.txt", root_ / "file-link");
  fs::create_symlink(root_ / "directory", root_ / "directory-link");

  EXPECT_EQ(GetReadFileKind(root_ / "file-link"), ReadFileKind::kRegular);
  EXPECT_EQ(GetReadFileKind(root_ / "directory-link"), ReadFileKind::kDirectory);
  auto tool = MakeReadTool(root_);
  agent_core::ToolResult linked_file = tool->Execute(json{{"path", "file-link"}});
  EXPECT_FALSE(linked_file.is_error) << linked_file.text;
  EXPECT_EQ(linked_file.text, "     1\xe2\x86\x92through link\n");
  EXPECT_EQ(tool->Execute(json{{"path", "directory-link"}}).text,
            "Path is a directory: directory-link");
}

TEST_F(ToolsTest, ReadRejectsSpecialFileTypesWithoutOpeningThem) {
  const fs::path fifo = root_ / "pipe";
  ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
  fs::create_symlink(fifo, root_ / "pipe-link");
  fs::create_symlink("/dev/null", root_ / "null-link");

  EXPECT_EQ(GetReadFileKind(fifo), ReadFileKind::kOther);
  EXPECT_EQ(GetReadFileKind(root_ / "pipe-link"), ReadFileKind::kOther);
  EXPECT_EQ(GetReadFileKind("/dev/null"), ReadFileKind::kOther);
  EXPECT_EQ(GetReadFileKind(root_ / "null-link"), ReadFileKind::kOther);

  // /dev/null cannot block, so this also safely verifies that the tool refuses
  // devices rather than treating an empty read as an empty regular file.
  auto tool = MakeReadTool(root_);
  agent_core::ToolResult device = tool->Execute(json{{"path", "/dev/null"}});
  EXPECT_TRUE(device.is_error);
  EXPECT_NE(device.text.find("Cannot read non-regular file"), std::string::npos);
}

TEST_F(ToolsTest, ReadHonorsOffsetAndLimitWithContinuation) {
  Write("a.txt", "1\n2\n3\n4\n5\n");
  auto tool = MakeReadTool(root_);
  agent_core::ToolResult out = tool->Execute(json{{"path", "a.txt"}, {"offset", 2}, {"limit", 2}});
  EXPECT_FALSE(out.is_error);
  EXPECT_NE(out.text.find("     2\xe2\x86\x92" "2"), std::string::npos);
  EXPECT_NE(out.text.find("     3\xe2\x86\x92" "3"), std::string::npos);
  EXPECT_NE(out.text.find("[2 more lines in file. Use offset=4 to continue.]"), std::string::npos);
}

TEST_F(ToolsTest, ReadTruncatesVeryLongLines) {
  Write("long.txt", std::string(2500, 'x'));
  auto tool = MakeReadTool(root_);
  agent_core::ToolResult out = tool->Execute(json{{"path", "long.txt"}});
  EXPECT_NE(out.text.find("..."), std::string::npos);
  EXPECT_NE(out.text.find("were truncated to 2000 chars"), std::string::npos);
}

TEST_F(ToolsTest, WriteCreatesParentsAndReportsBytes) {
  auto tool = MakeWriteTool(root_);
  agent_core::ToolResult out = tool->Execute(json{{"path", "nested/dir/a.txt"}, {"content", "hi"}});
  EXPECT_FALSE(out.is_error);
  EXPECT_EQ(ReadFile("nested/dir/a.txt"), "hi");
  EXPECT_NE(out.text.find("Successfully wrote 2 bytes"), std::string::npos);
  EXPECT_NE(out.text.find("(created)"), std::string::npos);
}

TEST_F(ToolsTest, EditRequiresUniqueMatchUnlessReplaceAll) {
  Write("a.txt", "foo bar foo\n");
  auto tool = MakeEditTool(root_);
  agent_core::ToolResult duplicate =
      tool->Execute(json{{"file_path", "a.txt"},
                         {"old_string", "foo"},
                         {"new_string", "baz"}});
  EXPECT_TRUE(duplicate.is_error);
  EXPECT_NE(duplicate.text.find("matches more than once"), std::string::npos);

  agent_core::ToolResult all = tool->Execute(json{{"file_path", "a.txt"},
                                                  {"old_string", "foo"},
                                                  {"new_string", "baz"},
                                                  {"replace_all", true}});
  EXPECT_FALSE(all.is_error) << all.text;
  EXPECT_EQ(ReadFile("a.txt"), "baz bar baz\n");
  EXPECT_NE(all.text.find("2 block(s)"), std::string::npos);
}

TEST_F(ToolsTest, EditRejectsMissingAndIdenticalText) {
  Write("a.txt", "hello\n");
  auto tool = MakeEditTool(root_);
  EXPECT_TRUE(tool->Execute(json{{"file_path", "a.txt"},
                                 {"old_string", "nope"},
                                 {"new_string", "x"}})
                  .is_error);
  EXPECT_TRUE(tool->Execute(json{{"file_path", "a.txt"},
                                 {"old_string", "hello"},
                                 {"new_string", "hello"}})
                  .is_error);
}

TEST_F(ToolsTest, EditRecoversLineNumberedInputFromRead) {
  Write("a.txt", "alpha\nbeta\n");
  auto read = MakeReadTool(root_);
  const std::string numbered = read->Execute(json{{"path", "a.txt"}}).text;
  auto edit = MakeEditTool(root_);
  agent_core::ToolResult out = edit->Execute(json{{"file_path", "a.txt"},
                                                  {"old_string", numbered},
                                                  {"new_string", "gamma\n"}});
  EXPECT_FALSE(out.is_error) << out.text;
  EXPECT_EQ(ReadFile("a.txt"), "gamma\n");
}

TEST_F(ToolsTest, BashRunsInWorkspaceAndReportsExitCodes) {
  auto tool = MakeBashTool(root_);
  agent_core::ToolResult ok = tool->Execute(json{{"command", "printf hi"}});
  EXPECT_FALSE(ok.is_error);
  EXPECT_EQ(ok.text, "hi");

  agent_core::ToolResult failed = tool->Execute(json{{"command", "exit 3"}});
  EXPECT_TRUE(failed.is_error);
  EXPECT_NE(failed.text.find("code 3"), std::string::npos);

  agent_core::ToolResult background = tool->Execute(
      json{{"command", "echo x"}, {"run_in_background", true}});
  EXPECT_TRUE(background.is_error);
}

TEST_F(ToolsTest, BashTimeoutKillsTheProcess) {
  auto tool = MakeBashTool(root_);
  agent_core::ToolResult out = tool->Execute(json{{"command", "sleep 5"}, {"timeout_ms", 100}});
  EXPECT_TRUE(out.is_error);
  EXPECT_NE(out.text.find("timed out"), std::string::npos);
}

TEST_F(ToolsTest, GrepSupportsTheThreeOutputModes) {
  Write("a.txt", "hello world\nsecond hello\n");
  Write("sub/b.txt", "nothing\n");
  auto tool = MakeGrepTool(root_);

  agent_core::ToolResult files = tool->Execute(json{{"pattern", "hello"}});
  EXPECT_FALSE(files.is_error) << files.text;
  EXPECT_NE(files.text.find("a.txt"), std::string::npos);
  EXPECT_EQ(files.text.find("b.txt"), std::string::npos);

  agent_core::ToolResult content =
      tool->Execute(json{{"pattern", "hello"}, {"output_mode", "content"}});
  EXPECT_NE(content.text.find("a.txt:1: hello world"), std::string::npos);

  agent_core::ToolResult count =
      tool->Execute(json{{"pattern", "hello"}, {"output_mode", "count"}});
  EXPECT_NE(count.text.find("a.txt:2"), std::string::npos);
}

TEST_F(ToolsTest, GrepAndGlobSkipSensitiveFiles) {
  Write(".env", "SECRET=1\n");
  Write("a.txt", "SECRET\n");
  auto grep = MakeGrepTool(root_);
  agent_core::ToolResult out = grep->Execute(json{{"pattern", "SECRET"}});
  EXPECT_EQ(out.text.find(".env"), std::string::npos);
  EXPECT_NE(out.text.find("a.txt"), std::string::npos);

  auto glob = MakeGlobTool(root_);
  agent_core::ToolResult files = glob->Execute(json{{"pattern", "**/*"}});
  EXPECT_EQ(files.text.find(".env"), std::string::npos);
}

TEST_F(ToolsTest, GlobMatchesAndPages) {
  Write("a.txt", "a");
  Write("sub/b.txt", "b");
  Write("sub/c.md", "c");
  auto tool = MakeGlobTool(root_);
  agent_core::ToolResult all = tool->Execute(json{{"pattern", "**/*.txt"}});
  EXPECT_FALSE(all.is_error) << all.text;
  EXPECT_NE(all.text.find("a.txt"), std::string::npos);
  EXPECT_NE(all.text.find("sub/b.txt"), std::string::npos);

  agent_core::ToolResult page = tool->Execute(json{{"pattern", "**/*.txt"}, {"limit", 1}});
  EXPECT_NE(page.text.find("Use offset=1 to continue"), std::string::npos);
  agent_core::ToolResult second =
      tool->Execute(json{{"pattern", "**/*.txt"}, {"limit", 1}, {"offset", 1}});
  EXPECT_FALSE(second.is_error) << second.text;
  EXPECT_EQ(second.text.find("Use offset"), std::string::npos);

  agent_core::ToolResult none = tool->Execute(json{{"pattern", "*.nope"}});
  EXPECT_EQ(none.text, "No files matched");
}

TEST_F(ToolsTest, PermissionGateAllowsWorkspaceAndDeniesEscapes) {
  PermissionGate gate(protocol::PermissionMode::kSmart, root_);
  agent_core::ToolDefinition read{"read"};
  agent_core::ToolDefinition write{"write"};
  agent_core::ToolDefinition bash{"bash"};
  std::string reason;

  EXPECT_TRUE(gate.Authorize(read, json{{"path", "a.txt"}}, reason));
  EXPECT_TRUE(gate.Authorize(write, json{{"path", "sub/a.txt"}}, reason)) << reason;
  EXPECT_FALSE(gate.Authorize(write, json{{"path", "../outside.txt"}}, reason));
  EXPECT_NE(reason.find("outside the workspace"), std::string::npos);
  EXPECT_FALSE(gate.Authorize(read, json{{"path", ".env"}}, reason));
  EXPECT_FALSE(gate.Authorize(bash, json{{"command", "sudo rm -rf /"}}, reason));
  EXPECT_TRUE(gate.Authorize(bash, json{{"command", "make test"}}, reason));

  PermissionGate full(protocol::PermissionMode::kFull, root_);
  EXPECT_TRUE(full.Authorize(write, json{{"path", "../outside.txt"}}, reason));
}

TEST_F(ToolsTest, PermissionGateChecksExternalPathsAndSymlinkTargets) {
  const fs::path workspace = root_ / "workspace";
  const fs::path outside = root_ / "outside";
  fs::create_directories(workspace);
  fs::create_directories(outside);
  Write("outside/readable.txt", "ordinary external file\n");
  Write("outside/.env", "SECRET=1\n");
  Write("outside/write-target.txt", "original\n");
  fs::create_symlink(outside / "readable.txt", workspace / "read-link.txt");
  fs::create_symlink(outside / ".env", workspace / "secret-link");
  fs::create_symlink(outside / "write-target.txt",
                     workspace / "write-link.txt");

  PermissionGate gate(protocol::PermissionMode::kSmart, workspace);
  agent_core::ToolDefinition read{"read"};
  agent_core::ToolDefinition write{"write"};
  std::string reason;

  // TS keeps ordinary reads through workspace symlinks usable, but checks the
  // reached identity for secrets. Writes must keep every reached identity in a
  // workspace/allowed root.
  EXPECT_TRUE(gate.Authorize(read, json{{"path", "read-link.txt"}}, reason))
      << reason;
  EXPECT_FALSE(gate.Authorize(read, json{{"path", "secret-link"}}, reason));
  EXPECT_EQ(gate.Check(write, json{{"path", "write-link.txt"}}).behavior,
            permission::Behavior::kAsk);

  const permission::Decision external =
      gate.Check(read, json{{"path", (outside / "readable.txt").string()}});
  EXPECT_EQ(external.behavior, permission::Behavior::kAsk);
  EXPECT_EQ(external.reason_type, "pathValidation");
}

TEST_F(ToolsTest, ExplicitFilesystemRulesPrecedeExternalPathFallbackAndMode) {
  const fs::path workspace = root_ / "workspace";
  const fs::path outside_file = root_ / "outside.txt";
  fs::create_directories(workspace);
  Write("outside.txt", "ordinary external file\n");

  const auto read_rule = [&](permission::Behavior behavior) {
    permission::Rule rule;
    rule.behavior = behavior;
    rule.value =
        permission::ParseRuleString("read(" + outside_file.string() + ")");
    return rule;
  };
  permission::Context context;
  context.mode = permission::Mode::kAuto;
  context.working_directory = workspace;

  permission::Engine allow_engine({read_rule(permission::Behavior::kAllow)},
                                  context);
  EXPECT_EQ(
      allow_engine.Check("read", {{"path", outside_file.string()}}).behavior,
      permission::Behavior::kAllow);

  permission::Engine deny_engine({read_rule(permission::Behavior::kAllow),
                                  read_rule(permission::Behavior::kDeny)},
                                 context);
  EXPECT_EQ(
      deny_engine.Check("read", {{"path", outside_file.string()}}).behavior,
      permission::Behavior::kDeny);

  context.mode = permission::Mode::kBypassPermissions;
  permission::Engine ask_engine({read_rule(permission::Behavior::kAsk)},
                                context);
  EXPECT_EQ(
      ask_engine.Check("read", {{"path", outside_file.string()}}).behavior,
      permission::Behavior::kAsk);
  permission::Engine bypass_engine({}, context);
  EXPECT_EQ(
      bypass_engine.Check("read", {{"path", outside_file.string()}}).behavior,
      permission::Behavior::kAllow);
}

TEST_F(ToolsTest, GlobsAndSensitivePaths) {
  EXPECT_TRUE(GlobMatch("*.txt", "sub/a.txt"));
  EXPECT_TRUE(GlobMatch("**/*.txt", "a.txt"));
  EXPECT_TRUE(GlobMatch("src/**/*.cc", "src/a/b/c.cc"));
  EXPECT_FALSE(GlobMatch("src/*.cc", "src/a/b.cc"));
  EXPECT_TRUE(PermissionGate::IsSensitivePath("/x/.ssh/config"));
  EXPECT_TRUE(PermissionGate::IsSensitivePath("pkg/.env.local"));
  EXPECT_TRUE(PermissionGate::IsSensitivePath("cert.pem"));
  EXPECT_FALSE(PermissionGate::IsSensitivePath("src/main.cc"));
}

}  // namespace
}  // namespace mcode::agent_tools
