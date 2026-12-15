#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

// Runs scripts/release_check.sh (see that file) against a tree and checks its verdict.
namespace {

namespace fs = std::filesystem;

fs::path RepoRoot() { return fs::path(__FILE__).parent_path().parent_path(); }

struct CheckRun {
  int exit_code = -1;
  std::string output;  // stdout and stderr
};

CheckRun RunReleaseCheck(const fs::path& root) {
  const std::string command = "sh '" + (RepoRoot() / "scripts" / "release_check.sh").string() +
                              "' --root '" + root.string() + "' 2>&1";
  CheckRun run;
  FILE* pipe = popen(command.c_str(), "r");
  if (pipe == nullptr) return run;
  char buffer[512];
  while (std::fgets(buffer, sizeof(buffer), pipe) != nullptr) run.output += buffer;
  const int status = pclose(pipe);
  run.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return run;
}

class ReleaseCheckTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tree_ = fs::temp_directory_path() / ("mcode-release-" + std::to_string(getpid()));
    fs::remove_all(tree_);
    fs::create_directories(tree_);
    const fs::path repo = RepoRoot();
    for (const char* file : {"README.md", "LICENSE", "NOTICE", "CMakeLists.txt"}) {
      fs::copy_file(repo / file, tree_ / file);
    }
    fs::copy(repo / "src", tree_ / "src", fs::copy_options::recursive);
    fs::create_directories(tree_ / "code-sdk-python" / "src" / "minimax_code");
    fs::copy_file(repo / "code-sdk-python" / "src" / "minimax_code" / "_cli.py",
                  tree_ / "code-sdk-python" / "src" / "minimax_code" / "_cli.py");
    // A source the repository has not listed in CMakeLists.txt yet would fail the unlisted-source
    // check. The consistent fixture drops those, so it only depends on the checks themselves.
    const std::string cmake = ReadFile(tree_ / "CMakeLists.txt");
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(tree_ / "src")) {
      if (!entry.is_regular_file() || entry.path().extension() != ".cc") continue;
      const std::string relative = fs::relative(entry.path(), tree_).generic_string();
      if (cmake.find(relative) == std::string::npos) fs::remove(entry.path());
    }
  }

  static std::string ReadFile(const fs::path& file) {
    std::ifstream in(file);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(tree_, ec);
  }

  void Replace(const fs::path& file, const std::string& from, const std::string& to) {
    std::ifstream in(tree_ / file);
    std::stringstream buffer;
    buffer << in.rdbuf();
    std::string text = buffer.str();
    const std::size_t at = text.find(from);
    ASSERT_NE(at, std::string::npos) << file << " does not contain " << from;
    text.replace(at, from.size(), to);
    std::ofstream out(tree_ / file);
    out << text;
  }

  fs::path tree_;
};

TEST_F(ReleaseCheckTest, ConsistentFixtureTreePasses) {
  const CheckRun run = RunReleaseCheck(tree_);
  EXPECT_EQ(run.exit_code, 0) << run.output;
  EXPECT_NE(run.output.find("release check passed"), std::string::npos) << run.output;
}

TEST_F(ReleaseCheckTest, MalformedCliVersionFails) {
  Replace("src/version.h", "\"0.8.5\"", "\"0.8\"");
  const CheckRun run = RunReleaseCheck(tree_);
  EXPECT_EQ(run.exit_code, 1);
  EXPECT_NE(run.output.find("kVersion must be X.Y.Z"), std::string::npos) << run.output;
}

TEST_F(ReleaseCheckTest, CliOlderThanTheSdkMinimumFails) {
  Replace("src/code-sdk/client.cc", "{0, 6, 3}", "{0, 9, 0}");
  const CheckRun run = RunReleaseCheck(tree_);
  EXPECT_EQ(run.exit_code, 1);
  EXPECT_NE(run.output.find("older than the SDK minimum"), std::string::npos) << run.output;
}

TEST_F(ReleaseCheckTest, PythonAndCppFloorsMustAgree) {
  Replace("code-sdk-python/src/minimax_code/_cli.py", "MIN_CLI_VERSION = (0, 6, 3)",
          "MIN_CLI_VERSION = (0, 6, 4)");
  const CheckRun run = RunReleaseCheck(tree_);
  EXPECT_EQ(run.exit_code, 1);
  EXPECT_NE(run.output.find("must match the C++ SDK"), std::string::npos) << run.output;
}

TEST_F(ReleaseCheckTest, UnlistedSourceFails) {
  std::ofstream(tree_ / "src/code-sdk/extra.cc") << "int unused = 0;\n";
  const CheckRun run = RunReleaseCheck(tree_);
  EXPECT_EQ(run.exit_code, 1);
  EXPECT_NE(run.output.find("not listed in CMakeLists.txt: src/code-sdk/extra.cc"),
            std::string::npos)
      << run.output;
}

TEST_F(ReleaseCheckTest, MissingReleaseFileFails) {
  fs::remove(tree_ / "NOTICE");
  const CheckRun run = RunReleaseCheck(tree_);
  EXPECT_EQ(run.exit_code, 1);
  EXPECT_NE(run.output.find("release file is missing: NOTICE"), std::string::npos) << run.output;
}

TEST_F(ReleaseCheckTest, LocalUserPathInTheShippedSurfaceFails) {
  Replace("src/main.cc", "#include", "// built from /home/alice/work\n#include");
  const CheckRun run = RunReleaseCheck(tree_);
  EXPECT_EQ(run.exit_code, 1);
  EXPECT_NE(run.output.find("local user path in shipped file"), std::string::npos) << run.output;
}

TEST_F(ReleaseCheckTest, EmbeddedCredentialInTheShippedSurfaceFails) {
  Replace("README.md", "# ", "# key sk-abcdefghijklmnopqrstuvwxyz0123\n# ");
  const CheckRun run = RunReleaseCheck(tree_);
  EXPECT_EQ(run.exit_code, 1);
  EXPECT_NE(run.output.find("embedded credential in shipped file"), std::string::npos)
      << run.output;
}

// The repository itself. It fails while a source under src/ is not yet compiled by CMakeLists.txt.
TEST(ReleaseCheckRealTree, RepositoryIsReleasable) {
  const CheckRun run = RunReleaseCheck(RepoRoot());
  EXPECT_EQ(run.exit_code, 0) << run.output;
}

}  // namespace
