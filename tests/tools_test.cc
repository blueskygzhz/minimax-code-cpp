#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include "agent-tools/builtin_tools.h"
#include "agent-tools/fs_util.h"
#include "agent-tools/permission.h"
#include "agent-tools/ptc_tool.h"
#include "agent-modules/permission/rule_model.h"

namespace mcode::agent_tools {
namespace fs = std::filesystem;
namespace {

using nlohmann::json;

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

  static std::string Utf16LeAscii(const std::string& text) {
    std::string bytes;
    bytes.push_back(static_cast<char>(0xff));
    bytes.push_back(static_cast<char>(0xfe));
    for (unsigned char c : text) {
      bytes.push_back(static_cast<char>(c));
      bytes.push_back('\0');
    }
    return bytes;
  }

  static std::string Utf16LeText(const std::u16string& text) {
    std::string bytes;
    bytes.push_back(static_cast<char>(0xff));
    bytes.push_back(static_cast<char>(0xfe));
    for (char16_t unit : text) {
      bytes.push_back(static_cast<char>(unit & 0xff));
      bytes.push_back(static_cast<char>(unit >> 8));
    }
    return bytes;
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

TEST_F(ToolsTest, ReadStripsUtf8BomAndAllowsNormalTextControls) {
  const std::string bom("\xef\xbb\xbf", 3);
  Write("utf8-bom.txt", bom + "one\tcolumn\r\n\nlast\n");
  auto tool = MakeReadTool(root_);

  agent_core::ToolResult out = tool->Execute(json{{"path", "utf8-bom.txt"}});
  EXPECT_FALSE(out.is_error) << out.text;
  EXPECT_EQ(out.text, "     1\xe2\x86\x92one\tcolumn\r\n     2\xe2\x86\x92\n     3\xe2\x86\x92last\n");
}

TEST_F(ToolsTest, ReadDecodesUtf16LeBomToUtf8Lines) {
  Write("utf16le.txt", Utf16LeText(u"first\n猫\n"));
  auto tool = MakeReadTool(root_);

  agent_core::ToolResult out = tool->Execute(json{{"path", "utf16le.txt"}});
  EXPECT_FALSE(out.is_error) << out.text;
  EXPECT_EQ(out.text, "     1\xe2\x86\x92" "first\n     2\xe2\x86\x92\xe7\x8c\xab\n");
}

TEST_F(ToolsTest, ReadRejectsUtf16BeNulAndMostlyControlData) {
  Write("utf16be.txt", std::string({static_cast<char>(0xfe), static_cast<char>(0xff), '\0', 'x'}));
  Write("nul.bin", std::string("text\0tail", 9));
  Write("controls.bin", std::string("\x01\x02\x03x", 4));
  auto tool = MakeReadTool(root_);

  EXPECT_TRUE(tool->Execute(json{{"path", "utf16be.txt"}}).is_error);
  EXPECT_TRUE(tool->Execute(json{{"path", "nul.bin"}}).is_error);
  EXPECT_TRUE(tool->Execute(json{{"path", "controls.bin"}}).is_error);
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

TEST_F(ToolsTest, WritePreservesUtf8BomAndCrLf) {
  const std::string bom("\xef\xbb\xbf", 3);
  Write("utf8.txt", bom + "old\r\nline\r\n");
  auto tool = MakeWriteTool(root_);

  agent_core::ToolResult out =
      tool->Execute(json{{"path", "utf8.txt"}, {"content", "new\r\ntext\r\n"}});
  EXPECT_FALSE(out.is_error) << out.text;
  EXPECT_EQ(ReadFile("utf8.txt"), bom + "new\r\ntext\r\n");
}

TEST_F(ToolsTest, WritePreservesUtf16LeBom) {
  Write("utf16.txt", Utf16LeAscii("old\r\n"));
  auto tool = MakeWriteTool(root_);

  agent_core::ToolResult out =
      tool->Execute(json{{"path", "utf16.txt"}, {"content", "new猫\r\n"}});
  EXPECT_FALSE(out.is_error) << out.text;
  EXPECT_EQ(ReadFile("utf16.txt"), Utf16LeAscii("new") + std::string("\x2b\x73", 2) +
                                           std::string("\r\0\n\0", 4));
}

TEST_F(ToolsTest, WriteFailureDoesNotDamageExistingDirectoryContents) {
  Write("occupied/keep.txt", "safe\n");
  auto tool = MakeWriteTool(root_);

  agent_core::ToolResult out =
      tool->Execute(json{{"path", "occupied"}, {"content", "replacement"}});
  EXPECT_TRUE(out.is_error);
  EXPECT_EQ(ReadFile("occupied/keep.txt"), "safe\n");
  EXPECT_EQ(std::distance(fs::directory_iterator(root_), fs::directory_iterator()), 1);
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

TEST_F(ToolsTest, EditPreservesUtf8BomAndCrLf) {
  const std::string bom("\xef\xbb\xbf", 3);
  Write("utf8.txt", bom + "left\r\nold\r\nright\r\n");
  auto tool = MakeEditTool(root_);

  agent_core::ToolResult out = tool->Execute(json{{"file_path", "utf8.txt"},
                                                  {"old_string", "old\r\n"},
                                                  {"new_string", "new\n"}});
  EXPECT_FALSE(out.is_error) << out.text;
  EXPECT_EQ(ReadFile("utf8.txt"), bom + "left\r\nnew\r\nright\r\n");
}

TEST_F(ToolsTest, EditDecodesUtf16LeBeforeMatchingAndStripsNewStringLineNumbers) {
  const std::string cjk_utf16{static_cast<char>(0x2b), static_cast<char>(0x73)};
  Write("utf16.txt", Utf16LeAscii("old\r\n") + cjk_utf16);
  auto tool = MakeEditTool(root_);

  agent_core::ToolResult out = tool->Execute(json{{"file_path", "utf16.txt"},
                                                  {"old_string", "     1\xe2\x86\x92old\r\n"},
                                                  {"new_string", "     1\xe2\x86\x92new\n"}});
  EXPECT_FALSE(out.is_error) << out.text;
  EXPECT_EQ(ReadFile("utf16.txt"), Utf16LeAscii("new\r\n") + cjk_utf16);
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

TEST_F(ToolsTest, BashSafetyCoversWrappedDeletesAndSymlinkWriteTargets) {
  const fs::path workspace = root_ / "workspace";
  const fs::path outside = root_ / "outside";
  Write("workspace/local.txt", "local");
  Write("outside/.env", "secret");
  Write("outside/target.txt", "external");
  fs::create_symlink(workspace / "local.txt", workspace / "local-link");
  fs::create_symlink(outside / ".env", workspace / "secret-link");
  fs::create_symlink(outside / "target.txt", workspace / "outside-link");

  permission::Rule allow_bash;
  allow_bash.behavior = permission::Behavior::kAllow;
  allow_bash.value.tool_name = "bash";
  allow_bash.value.matcher.kind = permission::MatcherKind::kTool;
  permission::Rule allow_read;
  allow_read.behavior = permission::Behavior::kAllow;
  allow_read.value.tool_name = "read";
  allow_read.value.matcher.kind = permission::MatcherKind::kTool;
  permission::Context context;
  context.mode = permission::Mode::kAuto;
  context.working_directory = workspace;
  permission::Engine auto_engine({allow_bash, allow_read}, context);
  for (const char* command : {"env find . -delete",
                              "printf ok && command find . -delete",
                              "bash -c 'find . -delete'"}) {
    EXPECT_EQ(auto_engine.Check("bash", {{"command", command}}).behavior,
              permission::Behavior::kDeny)
        << command;
  }
  EXPECT_EQ(auto_engine.Check("bash", {{"command", "printf data > local-link"}}).behavior,
            permission::Behavior::kAllow);
  EXPECT_EQ(auto_engine.Check("bash", {{"command", "printf data > local-link 2>&1"}}).behavior,
            permission::Behavior::kAllow);
  EXPECT_EQ(auto_engine.Check("bash", {{"command", "printf data > outside-link"}}).behavior,
            permission::Behavior::kAsk);
  // Ordinary checker boundary asks in normal modes precede broad tool allows.
  EXPECT_EQ(auto_engine.Check("read", {{"path", (outside / "target.txt").string()}}).behavior,
            permission::Behavior::kAsk);

  context.mode = permission::Mode::kBypassPermissions;
  permission::Engine bypass_engine({allow_bash, allow_read}, context);
  for (const char* command : {"env find . -delete",
                              "printf ok && command find . -delete",
                              "bash -c 'find . -delete'"}) {
    EXPECT_EQ(bypass_engine.Check("bash", {{"command", command}}).behavior,
              permission::Behavior::kDeny)
        << command;
  }
  const permission::Decision sensitive =
      bypass_engine.Check("bash", {{"command", "printf data > secret-link"}});
  EXPECT_EQ(sensitive.behavior, permission::Behavior::kDeny);
  EXPECT_TRUE(sensitive.bypass_immune);
  EXPECT_EQ(bypass_engine.Check("read", {{"path", (outside / "target.txt").string()}}).behavior,
            permission::Behavior::kAllow);

  context.mode = permission::Mode::kOff;
  permission::Engine off_engine({allow_bash, allow_read}, context);
  EXPECT_EQ(off_engine.Check("bash", {{"command", "mkfs.ext4 /dev/sda"}}).behavior,
            permission::Behavior::kDeny);
  EXPECT_EQ(off_engine.Check("bash", {{"command", "env find . -delete"}}).behavior,
            permission::Behavior::kDeny);
  EXPECT_EQ(off_engine.Check("bash", {{"command", "bash -c 'find . -delete'"}}).behavior,
            permission::Behavior::kDeny);
  EXPECT_EQ(off_engine.Check("read", {{"path", "secret-link"}}).behavior,
            permission::Behavior::kDeny);
  EXPECT_EQ(off_engine.Check("read", {{"path", (outside / "target.txt").string()}}).behavior,
            permission::Behavior::kAllow);

  permission::Rule deny_read;
  deny_read.behavior = permission::Behavior::kDeny;
  deny_read.value.tool_name = "read";
  deny_read.value.matcher.kind = permission::MatcherKind::kTool;
  permission::Engine explicit_deny_off_engine({allow_read, deny_read}, context);
  EXPECT_EQ(explicit_deny_off_engine.Check("read", {{"path", "ordinary.txt"}}).behavior,
            permission::Behavior::kDeny);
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

TEST_F(ToolsTest, RunCodeCatalogExcludesDirectOnlyTools) {
  auto tool = MakeRunCodeTool(root_, {"read", "ask_user", "task", "wrap_up", "write"});

  EXPECT_EQ(tool->Definition().execution_mode, agent_core::ToolExecutionMode::kSequential);
  EXPECT_NE(tool->Definition().description.find("Available child tools: read, write."),
            std::string::npos);
  EXPECT_EQ(tool->Definition().description.find("ask_user"), std::string::npos);
  EXPECT_EQ(tool->Definition().description.find("task"), std::string::npos);
  EXPECT_EQ(tool->Definition().description.find("wrap_up"), std::string::npos);
}

TEST_F(ToolsTest, RunCodeRequiresValidArgumentsAndActiveTurn) {
  auto tool = MakeRunCodeTool(root_, {"read"});

  const agent_core::ToolResult invalid = tool->Execute(json::object());
  EXPECT_TRUE(invalid.is_error);
  EXPECT_EQ(invalid.error_code, "PTC_INVALID_ARGUMENT");

  const agent_core::ToolResult unavailable =
      tool->Execute(json{{"code", "return 1;"}, {"description", "test"}});
  EXPECT_TRUE(unavailable.is_error);
  EXPECT_EQ(unavailable.error_code, "PTC_UNAVAILABLE");
}

TEST_F(ToolsTest, RunCodeHonorsExpiredTurnDeadlineBeforeStartingWorker) {
  ScopedEnv node("MINIMAX_NODE");
  node.Set("/missing/ptc-node");
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  const std::optional<std::int64_t> deadline(now - 1);
  auto tool = MakeRunCodeTool(root_, {"read"}, nullptr, &deadline);
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  nested->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });

  const agent_core::ToolResult result =
      tool->Execute(json{{"code", "return 1;"}, {"description", "expired deadline"}});
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.error_code, "PTC_BATCH_EXPIRED");
  EXPECT_EQ(result.text,
            "<ptc_error code=\"PTC_BATCH_EXPIRED\">PTC batch deadline has expired.</ptc_error>");
}

TEST_F(ToolsTest, RunCodeWallClockFailureCarriesUpstreamMessageAndHint) {
  Write("ptc-timeout-worker.sh",
        "#!/bin/sh\n"
        "IFS= read -r start\n"
        "printf '%s\\n' '{\"type\":\"ready\"}'\n"
        "printf '%s\\n' '{\"type\":\"failed\",\"error\":{\"code\":\"wall_clock_exceeded\","
        "\"message\":\"PTC stopped: wall_clock_exceeded.\"}}'\n");
  ScopedEnv node("MINIMAX_NODE");
  ScopedEnv script("MINIMAX_PTC_WORKER_SCRIPT");
  node.Set("/bin/sh");
  script.Set((root_ / "ptc-timeout-worker.sh").string());
  auto tool = MakeRunCodeTool(root_, {"read"});
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  nested->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });

  const agent_core::ToolResult result = tool->Execute(
      json{{"code", "while (true) {}"}, {"description", "times out"}, {"timeout_ms", 1000}});
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.error_code, "wall_clock_exceeded");
  EXPECT_NE(result.text.find("<ptc_error code=\"wall_clock_exceeded\">PTC stopped: "
                             "wall_clock_exceeded. This program had 1000 ms. A program stops "
                             "after 120 seconds by default."),
            std::string::npos);
  EXPECT_NE(result.text.find("pass timeout_ms to run_code itself"), std::string::npos);
  EXPECT_EQ(result.text.rfind("</ptc_error>"), result.text.size() - std::string("</ptc_error>").size());
}

TEST_F(ToolsTest, RunCodeOversizedReturnKeepsHeadWithUpstreamNotice) {
  const std::string value(70000, 'a');
  Write("ptc-large-worker.sh",
        "#!/bin/sh\n"
        "IFS= read -r start\n"
        "printf '%s\\n' '{\"type\":\"ready\"}'\n"
        "printf '%s\\n' '{\"type\":\"completed\",\"valueJson\":\"\\\"" + value + "\\\"\"}'\n");
  ScopedEnv node("MINIMAX_NODE");
  ScopedEnv script("MINIMAX_PTC_WORKER_SCRIPT");
  node.Set("/bin/sh");
  script.Set((root_ / "ptc-large-worker.sh").string());
  auto tool = MakeRunCodeTool(root_, {"read"});
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  nested->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });

  const agent_core::ToolResult result =
      tool->Execute(json{{"code", "return 'big';"}, {"description", "large return"}});
  EXPECT_FALSE(result.is_error);
  EXPECT_LE(result.text.size(), 64u * 1024u);
  EXPECT_NE(result.text.find("[run_code result truncated: showing "), std::string::npos);
  const std::string tail = "bytes. Return a smaller value or aggregate inside the code.]";
  ASSERT_GE(result.text.size(), tail.size());
  EXPECT_EQ(result.text.compare(result.text.size() - tail.size(), tail.size(), tail), 0);
}

// Runs the real worker under a Node.js >=16 binary. Set MCODE_PTC_E2E_NODE to that binary
// (dependencies installed with `npm ci`) to enable it; otherwise it is skipped.
TEST_F(ToolsTest, RunCodeEndToEndWithQuickJsWorker) {
  const char* node_path = std::getenv("MCODE_PTC_E2E_NODE");
  if (node_path == nullptr || *node_path == '\0') GTEST_SKIP() << "MCODE_PTC_E2E_NODE not set";
  ScopedEnv node("MINIMAX_NODE");
  node.Set(node_path);
  auto tool = MakeRunCodeTool(root_, {"read", "ask_user"});
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  std::vector<std::string> seen;
  nested->SetNestedToolExecutor([&](const std::string& name, const json& args) {
    seen.push_back(name + ":" + args.value("path", std::string()));
    return json{{"status", "complete"}, {"isError", false},
                {"output", args.value("path", std::string()) == "a.txt" ? "x\ny\nz" : "p\nq"},
                {"data", json::object()}, {"truncation", {{"truncated", "unknown"}}}};
  });

  const agent_core::ToolResult result = tool->Execute(json{
      {"code",
       "const [a, b] = await Promise.all([tools.read({ path: 'a.txt' }), tools.read({ path: 'b.txt' })]);"
       "let direct; try { tools.ask_user({}); } catch (e) { direct = e.message; }"
       "return { a: a.output.split('\\n').length, b: b.output.split('\\n').length, direct };"},
      {"description", "two reads and a direct-only probe"}});
  EXPECT_FALSE(result.is_error) << result.text;
  EXPECT_EQ(seen.size(), 2u);
  EXPECT_NE(result.text.find("\"a\":3"), std::string::npos) << result.text;
  EXPECT_NE(result.text.find("\"b\":2"), std::string::npos) << result.text;
  EXPECT_NE(result.text.find("ask_user 只能直接调用"), std::string::npos) << result.text;
}

TEST_F(ToolsTest, RunCodeCapsWorkerWallClockToTurnDeadline) {
  Write("ptc-deadline-worker.sh",
        "#!/bin/sh\n"
        "IFS= read -r start\n"
        "printf '%s\\n' '{\"type\":\"ready\"}'\n"
        "case \"$start\" in *'\"maxWallClockMs\":1'*) value=turn-clamped ;; *) value=not-clamped ;; esac\n"
        "printf '{\"type\":\"completed\",\"valueJson\":\"%s\"}\\n' \"$value\"\n");
  ScopedEnv node("MINIMAX_NODE");
  ScopedEnv script("MINIMAX_PTC_WORKER_SCRIPT");
  node.Set("/bin/sh");
  script.Set((root_ / "ptc-deadline-worker.sh").string());
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  const std::optional<std::int64_t> deadline(now + 1'800'000);
  auto tool = MakeRunCodeTool(root_, {}, nullptr, &deadline);
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  nested->SetNestedToolExecutor([](const std::string&, const json&) { return json::object(); });

  const agent_core::ToolResult result = tool->Execute(
      json{{"code", "return 1;"}, {"description", "bounded deadline"},
           {"timeout_ms", 3'600'000}});
  EXPECT_FALSE(result.is_error);
  EXPECT_EQ(result.text, "turn-clamped");
}

TEST_F(ToolsTest, RunCodeStopsDispatchingChildrenAfterCancellation) {
  Write("ptc-cancel-worker.sh",
        "#!/bin/sh\n"
        "IFS= read -r start\n"
        "printf '%s\\n' '{\"type\":\"ready\"}'\n"
        "printf '%s\\n' '{\"type\":\"tool_call\",\"requestId\":\"ptc-1\",\"name\":\"read\",\"argsJson\":\"{}\"}'\n"
        "printf '%s\\n' '{\"type\":\"tool_call\",\"requestId\":\"ptc-2\",\"name\":\"read\",\"argsJson\":\"{}\"}'\n"
        "IFS= read -r reply\n");
  ScopedEnv node("MINIMAX_NODE");
  ScopedEnv script("MINIMAX_PTC_WORKER_SCRIPT");
  node.Set("/bin/sh");
  script.Set((root_ / "ptc-cancel-worker.sh").string());
  std::atomic<bool> cancelled{false};
  auto tool = MakeRunCodeTool(root_, {"read"}, &cancelled);
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  int child_calls = 0;
  nested->SetNestedToolExecutor([&](const std::string&, const json&) {
    ++child_calls;
    cancelled.store(true);
    return json{{"status", "complete"}, {"isError", false}, {"output", "done"}};
  });

  const agent_core::ToolResult result =
      tool->Execute(json{{"code", "await Promise.all([tools.read(), tools.read()]);"},
                         {"description", "cancel pending children"}});
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.error_code, "cancelled");
  EXPECT_EQ(child_calls, 1);
}

TEST_F(ToolsTest, RunCodeHostBridgeAuthorizesOnlyCataloguedChildTools) {
  Write("ptc-worker.sh",
        "#!/bin/sh\n"
        "IFS= read -r start\n"
        "printf '%s\\n' '{\"type\":\"ready\"}'\n"
        "printf '%s\\n' '{\"type\":\"console\",\"text\":\"hello\",\"truncated\":true}'\n"
        "case \"$start\" in *deny*) name=ask_user ;; *) name=read ;; esac\n"
        "printf '{\"type\":\"tool_call\",\"requestId\":\"ptc-1\",\"name\":\"%s\",\"argsJson\":\"{}\"}\\n' \"$name\"\n"
        "IFS= read -r reply\n"
        "case \"$reply\" in *PTC_TOOL_NOT_FOUND*) printf '%s\\n' '{\"type\":\"completed\",\"valueJson\":\"2\",\"droppedUndefinedPaths\":[\"$.missing\"],\"droppedUndefinedCount\":1}' ;; *) printf '%s\\n' '{\"type\":\"completed\",\"valueJson\":\"1\",\"droppedUndefinedPaths\":[\"$.missing\"],\"droppedUndefinedCount\":1}' ;; esac\n");
  ScopedEnv node("MINIMAX_NODE");
  ScopedEnv script("MINIMAX_PTC_WORKER_SCRIPT");
  node.Set("/bin/sh");
  script.Set((root_ / "ptc-worker.sh").string());

  auto tool = MakeRunCodeTool(root_, {"read", "ask_user"});
  auto* nested = dynamic_cast<agent_core::NestedTool*>(tool.get());
  ASSERT_NE(nested, nullptr);
  int child_calls = 0;
  nested->SetNestedToolExecutor([&](const std::string&, const json&) {
    ++child_calls;
    return json{{"status", "complete"}, {"isError", false}, {"output", "read result"}};
  });

  const std::string dropped_note =
      "PTC return value dropped undefined fields: $.missing (up to 5 listed).\n";
  const std::string console_prefix =
      "<ptc_console>\nhello\n[console output truncated: showing the first 5 bytes]\n</ptc_console>\n";
  const agent_core::ToolResult denied =
      tool->Execute(json{{"code", "deny"}, {"description", "deny direct-only child"}});
  EXPECT_FALSE(denied.is_error);
  EXPECT_EQ(denied.text, dropped_note + console_prefix + "2");
  EXPECT_EQ(child_calls, 0);

  const agent_core::ToolResult allowed =
      tool->Execute(json{{"code", "allow"}, {"description", "call catalogued child"}});
  EXPECT_FALSE(allowed.is_error);
  EXPECT_EQ(allowed.text, dropped_note + console_prefix + "1");
  EXPECT_EQ(child_calls, 1);
}

}  // namespace
}  // namespace mcode::agent_tools
