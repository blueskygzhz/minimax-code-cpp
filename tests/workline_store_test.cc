#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "agent-modules/bunny/workline_store.h"
#include "shared/uuid.h"

namespace mcode::agent_modules::bunny {
namespace fs = std::filesystem;
namespace {

std::string ReadFile(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Restores owner permissions on a directory when the test scope ends, so cleanup can remove it.
class PermissionGuard {
 public:
  explicit PermissionGuard(fs::path path) : path_(std::move(path)) {}
  ~PermissionGuard() {
    std::error_code ec;
    fs::permissions(path_, fs::perms::owner_all, ec);
  }

 private:
  fs::path path_;
};

class WorklineStoreTest : public ::testing::Test {
 protected:
  void SetUp() override {
    tmp_ = fs::temp_directory_path() /
           ("mcode-workline-" + std::to_string(getpid()) + "-" + shared::NewUuid());
    fs::create_directories(tmp_);
  }

  void TearDown() override {
    std::error_code ec;
    fs::permissions(spaces_root(), fs::perms::owner_all, ec);
    fs::remove_all(tmp_, ec);
  }

  // Mirrors <dataDir>/bunny/spaces.
  fs::path spaces_root() const { return tmp_ / "bunny" / "spaces"; }
  fs::path index_file() const { return spaces_root() / "index.json"; }
  fs::path context_file(const std::string& id) const { return spaces_root() / id / "context.md"; }

  fs::path tmp_;
};

TEST_F(WorklineStoreTest, CreatesSpacesWithDistinctIdsAndDirectories) {
  WorklineStore store(spaces_root());
  std::string id_a;
  std::string id_b;
  shared::Error error;
  ASSERT_TRUE(store.Create("alpha", "ship P17a", id_a, error)) << error.message;
  ASSERT_TRUE(store.Create("beta", "write docs", id_b, error)) << error.message;

  EXPECT_NE(id_a, id_b);
  EXPECT_TRUE(fs::is_directory(spaces_root() / id_a));
  EXPECT_TRUE(fs::is_directory(spaces_root() / id_b));
  EXPECT_NE(context_file(id_a), context_file(id_b));

  WorklineContext context;
  ASSERT_TRUE(store.ReadContext(id_a, context, error)) << error.message;
  EXPECT_EQ(context.goal, "ship P17a");
  EXPECT_EQ(context.summary, "");
  EXPECT_EQ(context.revision, 0);
  EXPECT_EQ(ReadFile(context_file(id_a)),
            "<goal>\nship P17a\n</goal>\n<revision>0</revision>\n<summary></summary>\n");

  ASSERT_TRUE(store.ReadContext(id_b, context, error)) << error.message;
  EXPECT_EQ(context.goal, "write docs");
  EXPECT_EQ(context.revision, 0);
}

TEST_F(WorklineStoreTest, WriteContextRequiresCurrentRevision) {
  WorklineStore store(spaces_root());
  std::string id;
  shared::Error error;
  ASSERT_TRUE(store.Create("alpha", "goal", id, error)) << error.message;

  std::int64_t revision = -1;
  ASSERT_TRUE(store.WriteContext(id, 0, "x", revision, error)) << error.message;
  EXPECT_EQ(revision, 1);
  WorklineContext context;
  ASSERT_TRUE(store.ReadContext(id, context, error)) << error.message;
  EXPECT_EQ(context.revision, 1);
  EXPECT_EQ(context.summary, "x");

  const std::string before = ReadFile(context_file(id));
  shared::Error conflict;
  std::int64_t unused = -1;
  EXPECT_FALSE(store.WriteContext(id, 0, "y", unused, conflict));
  EXPECT_EQ(conflict.code, "REVISION_CONFLICT");
  EXPECT_EQ(unused, -1);
  EXPECT_EQ(ReadFile(context_file(id)), before);
  ASSERT_TRUE(store.ReadContext(id, context, error)) << error.message;
  EXPECT_EQ(context.revision, 1);
  EXPECT_EQ(context.summary, "x");

  ASSERT_TRUE(store.WriteContext(id, 1, "y", revision, error)) << error.message;
  EXPECT_EQ(revision, 2);
}

TEST_F(WorklineStoreTest, RejectsInvalidNamesGoalsIdsAndSummaries) {
  WorklineStore store(spaces_root());
  std::string id;
  shared::Error error;

  EXPECT_FALSE(store.Create("", "goal", id, error));
  EXPECT_EQ(error.code, "INVALID_ARGUMENT");
  EXPECT_FALSE(store.Create("name", "", id, error));
  EXPECT_EQ(error.code, "INVALID_ARGUMENT");
  EXPECT_FALSE(store.Create("  \t", "goal", id, error));
  EXPECT_FALSE(store.Create("name", " \n ", id, error));
  EXPECT_FALSE(store.Create("name", "bad\x01goal", id, error));
  EXPECT_EQ(error.code, "INVALID_ARGUMENT");
  EXPECT_FALSE(store.Create("name", "goal </goal> tail", id, error));
  EXPECT_EQ(error.code, "INVALID_ARGUMENT");
  // Nothing was created by the rejected calls.
  std::vector<WorklineSummary> spaces;
  ASSERT_TRUE(store.List(spaces, error));
  EXPECT_TRUE(spaces.empty());

  ASSERT_TRUE(store.Create("alpha", "goal", id, error)) << error.message;

  const std::vector<std::string> bad_ids = {"",      "   ",        "..",
                                            "../x",  "a/b",       "a\\b",
                                            "/etc",  "..\\..\\x", "00000000-0000-4000-8000-00000000000/.."};
  for (const std::string& bad : bad_ids) {
    WorklineContext context;
    EXPECT_FALSE(store.ReadContext(bad, context, error)) << "id: " << bad;
    EXPECT_EQ(error.code, "INVALID_ARGUMENT") << "id: " << bad;
    std::int64_t revision = -1;
    EXPECT_FALSE(store.WriteContext(bad, 0, "x", revision, error)) << "id: " << bad;
    EXPECT_EQ(error.code, "INVALID_ARGUMENT") << "id: " << bad;
  }

  std::int64_t revision = -1;
  EXPECT_FALSE(store.WriteContext(id, 0, "a\x01" "b", revision, error));
  EXPECT_EQ(error.code, "INVALID_ARGUMENT");
  EXPECT_FALSE(store.WriteContext(id, 0, std::string(1, '\0'), revision, error));
  EXPECT_FALSE(store.WriteContext(id, 0, "a\x1f" "b", revision, error));
  EXPECT_FALSE(store.WriteContext(id, 0, "a\rb", revision, error));
  EXPECT_FALSE(store.WriteContext(id, 0, "x </summary> tail", revision, error));
  EXPECT_EQ(error.code, "INVALID_ARGUMENT");

  WorklineContext context;
  ASSERT_TRUE(store.ReadContext(id, context, error)) << error.message;
  EXPECT_EQ(context.revision, 0);
  EXPECT_EQ(context.summary, "");

  // Newline and tab are allowed in a summary and come back unchanged.
  const std::string multiline = "line one\n\tline two\n";
  ASSERT_TRUE(store.WriteContext(id, 0, multiline, revision, error)) << error.message;
  ASSERT_TRUE(store.ReadContext(id, context, error)) << error.message;
  EXPECT_EQ(context.summary, multiline);
  EXPECT_EQ(context.revision, 1);
}

TEST_F(WorklineStoreTest, StateSurvivesReconstructingTheStore) {
  std::string id_a;
  std::string id_b;
  shared::Error error;
  {
    WorklineStore store(spaces_root());
    ASSERT_TRUE(store.Create("alpha", "goal a", id_a, error)) << error.message;
    ASSERT_TRUE(store.Create("beta", "goal b", id_b, error)) << error.message;
    std::int64_t revision = -1;
    ASSERT_TRUE(store.WriteContext(id_b, 0, "progress\n- step", revision, error)) << error.message;
  }

  std::vector<WorklineSummary> before;
  {
    WorklineStore store(spaces_root());
    ASSERT_TRUE(store.List(before, error)) << error.message;
  }

  WorklineStore restarted(spaces_root());
  std::vector<WorklineSummary> after;
  ASSERT_TRUE(restarted.List(after, error)) << error.message;
  ASSERT_EQ(after.size(), 2u);
  EXPECT_EQ(after[0].id, id_a);
  EXPECT_EQ(after[0].name, "alpha");
  EXPECT_EQ(after[1].id, id_b);
  EXPECT_EQ(after[1].name, "beta");
  EXPECT_EQ(after.size(), before.size());
  for (std::size_t i = 0; i < after.size(); ++i) {
    EXPECT_EQ(after[i].id, before[i].id);
    EXPECT_EQ(after[i].name, before[i].name);
  }

  WorklineContext context;
  ASSERT_TRUE(restarted.ReadContext(id_b, context, error)) << error.message;
  EXPECT_EQ(context.goal, "goal b");
  EXPECT_EQ(context.summary, "progress\n- step");
  EXPECT_EQ(context.revision, 1);
  ASSERT_TRUE(restarted.ReadContext(id_a, context, error)) << error.message;
  EXPECT_EQ(context.goal, "goal a");
  EXPECT_EQ(context.summary, "");
  EXPECT_EQ(context.revision, 0);
}

TEST_F(WorklineStoreTest, EmptyStoreListsNothing) {
  WorklineStore store(spaces_root());
  std::vector<WorklineSummary> spaces;
  shared::Error error;
  ASSERT_TRUE(store.List(spaces, error)) << error.message;
  EXPECT_TRUE(spaces.empty());
  EXPECT_FALSE(fs::exists(index_file()));
}

TEST_F(WorklineStoreTest, FailedIndexWriteLeavesIndexUnchanged) {
  WorklineStore store(spaces_root());
  std::string id;
  shared::Error error;
  ASSERT_TRUE(store.Create("alpha", "goal", id, error)) << error.message;
  const std::string index_before = ReadFile(index_file());
  ASSERT_FALSE(index_before.empty());

  // index.json is replaced through index.json.tmp. A directory at that path makes the temporary
  // write fail before the rename, which is the same failure a write interrupted at that point
  // would produce. This works regardless of the user the tests run as.
  const fs::path blocker = spaces_root() / "index.json.tmp";
  ASSERT_TRUE(fs::create_directory(blocker));

  std::string second;
  EXPECT_FALSE(store.Create("beta", "goal b", second, error));
  EXPECT_EQ(error.code, "STORAGE_ERROR");
  EXPECT_EQ(ReadFile(index_file()), index_before);

  // The directory the failed create made is removed again, so only alpha has a directory.
  int space_dirs = 0;
  for (const auto& entry : fs::directory_iterator(spaces_root())) {
    if (entry.is_directory() && entry.path() != blocker) ++space_dirs;
  }
  EXPECT_EQ(space_dirs, 1);

  std::vector<WorklineSummary> spaces;
  ASSERT_TRUE(store.List(spaces, error)) << error.message;
  ASSERT_EQ(spaces.size(), 1u);
  EXPECT_EQ(spaces[0].id, id);

  // Once the obstacle is gone the same store works again.
  fs::remove(blocker);
  ASSERT_TRUE(store.Create("beta", "goal b", second, error)) << error.message;
  ASSERT_TRUE(store.List(spaces, error)) << error.message;
  EXPECT_EQ(spaces.size(), 2u);
}

TEST_F(WorklineStoreTest, FailedIndexWriteInReadOnlyDirectoryLeavesIndexUnchanged) {
  if (geteuid() == 0) GTEST_SKIP() << "root ignores directory permissions";

  WorklineStore store(spaces_root());
  std::string id;
  shared::Error error;
  ASSERT_TRUE(store.Create("alpha", "goal", id, error)) << error.message;
  const std::string index_before = ReadFile(index_file());

  {
    PermissionGuard guard(spaces_root());
    fs::permissions(spaces_root(), fs::perms::owner_read | fs::perms::owner_exec,
                    fs::perm_options::replace);
    std::string second;
    EXPECT_FALSE(store.Create("beta", "goal b", second, error));
  }

  EXPECT_EQ(ReadFile(index_file()), index_before);
  std::vector<WorklineSummary> spaces;
  ASSERT_TRUE(store.List(spaces, error)) << error.message;
  ASSERT_EQ(spaces.size(), 1u);
  EXPECT_EQ(spaces[0].name, "alpha");
}

TEST_F(WorklineStoreTest, FailedContextWriteLeavesContextUnchanged) {
  WorklineStore store(spaces_root());
  std::string id;
  shared::Error error;
  ASSERT_TRUE(store.Create("alpha", "goal", id, error)) << error.message;
  const std::string before = ReadFile(context_file(id));

  const fs::path blocker = spaces_root() / id / "context.md.tmp";
  ASSERT_TRUE(fs::create_directory(blocker));
  std::int64_t revision = -1;
  EXPECT_FALSE(store.WriteContext(id, 0, "x", revision, error));
  EXPECT_EQ(error.code, "STORAGE_ERROR");
  EXPECT_EQ(ReadFile(context_file(id)), before);

  WorklineContext context;
  ASSERT_TRUE(store.ReadContext(id, context, error)) << error.message;
  EXPECT_EQ(context.revision, 0);
  EXPECT_EQ(context.summary, "");
}

TEST_F(WorklineStoreTest, ConcurrentCreatesAreAllListedOnce) {
  WorklineStore store(spaces_root());
  constexpr int kThreads = 4;
  constexpr int kPerThread = 10;
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&store, &failures, t] {
      for (int i = 0; i < kPerThread; ++i) {
        std::string id;
        shared::Error error;
        if (!store.Create("t" + std::to_string(t) + "-" + std::to_string(i), "goal", id, error)) {
          ++failures;
        }
      }
    });
  }
  for (std::thread& thread : threads) thread.join();

  EXPECT_EQ(failures.load(), 0);
  std::vector<WorklineSummary> spaces;
  shared::Error error;
  ASSERT_TRUE(store.List(spaces, error)) << error.message;
  EXPECT_EQ(spaces.size(), static_cast<std::size_t>(kThreads * kPerThread));
  std::set<std::string> ids;
  for (const WorklineSummary& space : spaces) ids.insert(space.id);
  EXPECT_EQ(ids.size(), spaces.size());
}

}  // namespace
}  // namespace mcode::agent_modules::bunny
