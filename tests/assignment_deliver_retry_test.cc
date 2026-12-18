#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "agent-modules/bunny/assignment_report.h"
#include "agent-modules/bunny/assignment_retry.h"
#include "agent-modules/bunny/assignment_store.h"
#include "shared/error.h"
#include "shared/uuid.h"

// Bounded retries of a refused delivery: a DeliverFn that returns false is tried again under the
// retry policy by the completion event. Every pause is injected and zero, so nothing waits for real
// time, and the answers of the delivery callback are scripted, so each run is the same.

namespace mcode::agent_modules::bunny {
namespace fs = std::filesystem;
namespace {

using Ms = std::chrono::milliseconds;
using State = AssignmentState;

constexpr const char* kParent = "coordinator-1";
constexpr const char* kOther = "coordinator-2";

std::size_t CountOf(const std::string& text, const std::string& needle) {
  std::size_t count = 0;
  for (std::size_t at = text.find(needle); at != std::string::npos;
       at = text.find(needle, at + needle.size())) {
    ++count;
  }
  return count;
}

class AssignmentDeliverRetryTest : public ::testing::Test {
 protected:
  // One call of DeliverFn: its coordinator, its text, and whether it was accepted.
  struct Attempt {
    std::string assigner;
    std::string text;
    bool accepted;
  };

  void SetUp() override {
    root_ = fs::temp_directory_path() /
            ("mcode-assignment-deliver-retry-" + std::to_string(getpid()) + "-" +
             shared::NewUuid());
    fs::create_directories(root_);
    store_ = OpenStore();
  }

  void TearDown() override {
    service_.reset();
    store_.reset();
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  std::unique_ptr<AssignmentStore> OpenStore() {
    return std::make_unique<AssignmentStore>(root_ / "assignments");
  }

  fs::path state_file() const { return root_ / "reports" / "state.json"; }

  // `retries` retries, each paused for 0 ms and counted in pauses_.
  RetryPolicy Instant(std::size_t retries) {
    RetryPolicy policy;
    policy.pauses.assign(retries, Ms(0));
    policy.pause = [this](Ms) { ++pauses_; };
    return policy;
  }

  // Scripted answer of the n-th call of DeliverFn (1-based).
  bool Deliver(const std::string& assigner, const std::string& text) {
    const bool accepted = answer_(attempts_.size() + 1);
    attempts_.push_back(Attempt{assigner, text, accepted});
    return accepted;
  }

  // A service over the current store, with the scripted delivery and the given retry policy.
  void OpenService(RetryPolicy policy) {
    service_ = std::make_unique<AssignmentReportService>(
        *store_, state_file(),
        [this](const std::string& assigner, const std::string& text) {
          return Deliver(assigner, text);
        },
        std::move(policy));
  }

  // Dispatches a task of `assigner`, runs it to `to` and returns its id.
  std::string FinishedTask(const std::string& assigner, const std::string& goal, State to) {
    AssignmentRecord created;
    shared::Error error;
    EXPECT_TRUE(store_->Dispatch(assigner, goal, {}, "", created, error)) << error.message;
    AssignmentRecord running;
    EXPECT_TRUE(store_->Transition(created.assignment_id, State::kRunning, running, error))
        << error.message;
    AssignmentRecord done;
    EXPECT_TRUE(store_->Transition(created.assignment_id, to, done, error)) << error.message;
    return created.assignment_id;
  }

  std::vector<Attempt> AcceptedAttempts() const {
    std::vector<Attempt> accepted;
    for (const Attempt& attempt : attempts_) {
      if (attempt.accepted) accepted.push_back(attempt);
    }
    return accepted;
  }

  fs::path root_;
  std::unique_ptr<AssignmentStore> store_;
  std::unique_ptr<AssignmentReportService> service_;
  std::vector<Attempt> attempts_;
  std::function<bool(std::size_t)> answer_ = [](std::size_t) { return true; };
  int pauses_ = 0;
};

// A: the first two deliveries are refused and the third is accepted, within the one completion
// event. The report is delivered exactly once and settled.
TEST_F(AssignmentDeliverRetryTest, A_RefusedTwiceThenAcceptedIsDeliveredOnceAndSettled) {
  answer_ = [](std::size_t n) { return n == 3; };
  OpenService(Instant(5));
  const std::string id = FinishedTask(kParent, "refused twice", State::kCompleted);

  shared::Error error;
  ASSERT_TRUE(service_->OnAssignmentFinishedWithRetry(id, "final", error)) << error.message;

  EXPECT_EQ(attempts_.size(), 3u);
  EXPECT_EQ(pauses_, 2);
  const std::vector<Attempt> accepted = AcceptedAttempts();
  ASSERT_EQ(accepted.size(), 1u);
  EXPECT_EQ(accepted[0].assigner, kParent);
  EXPECT_EQ(CountOf(accepted[0].text, "<task-report>"), 1u) << accepted[0].text;
  EXPECT_EQ(CountOf(accepted[0].text, "assignment_id: " + id + "\n"), 1u) << accepted[0].text;
  EXPECT_TRUE(service_->IsSettled(id));
  EXPECT_EQ(service_->AwaitingCount(kParent), 0u);
  EXPECT_TRUE(service_->warnings().empty());

  // Nothing is delivered again by a repeated event or a Flush.
  ASSERT_TRUE(service_->OnAssignmentFinishedWithRetry(id, "final", error)) << error.message;
  service_->Flush();
  EXPECT_EQ(attempts_.size(), 3u);
  EXPECT_EQ(AcceptedAttempts().size(), 1u);
}

// B: every delivery is refused. The reports stay awaiting, a warning names the assignment, and
// the next Flush with an accepting callback delivers them exactly once.
TEST_F(AssignmentDeliverRetryTest, B_RefusedEveryAttemptStaysAwaitingWithWarningThenFlushDeliversOnce) {
  answer_ = [](std::size_t) { return false; };
  OpenService(Instant(5));
  const std::string id = FinishedTask(kParent, "always refused", State::kCompleted);

  shared::Error error;
  ASSERT_TRUE(service_->OnAssignmentFinishedWithRetry(id, "final", error)) << error.message;

  EXPECT_EQ(attempts_.size(), 6u);
  EXPECT_EQ(pauses_, 5);
  EXPECT_TRUE(AcceptedAttempts().empty());
  EXPECT_FALSE(service_->IsSettled(id));
  EXPECT_EQ(service_->AwaitingCount(kParent), 1u);
  ASSERT_EQ(service_->warnings().size(), 1u);
  EXPECT_NE(service_->warnings()[0].find(id), std::string::npos) << service_->warnings()[0];
  EXPECT_NE(service_->warnings()[0].find("after 6 attempt(s)"), std::string::npos)
      << service_->warnings()[0];

  // The coordinator accepts from now on: one Flush delivers the report, a second one nothing.
  answer_ = [](std::size_t) { return true; };
  service_->Flush();
  ASSERT_EQ(attempts_.size(), 7u);
  const std::vector<Attempt> accepted = AcceptedAttempts();
  ASSERT_EQ(accepted.size(), 1u);
  EXPECT_EQ(CountOf(accepted[0].text, "assignment_id: " + id + "\n"), 1u) << accepted[0].text;
  EXPECT_TRUE(service_->IsSettled(id));
  EXPECT_EQ(service_->AwaitingCount(kParent), 0u);

  service_->Flush();
  EXPECT_EQ(attempts_.size(), 7u);
  EXPECT_EQ(AcceptedAttempts().size(), 1u);
}

// C: a settled report is not delivered again, by a retried or repeated completion event, by a
// Flush, or after a restart, whatever the callback would answer now.
TEST_F(AssignmentDeliverRetryTest, C_SettledReportIsNotDeliveredAgainByRetryOrRestart) {
  answer_ = [](std::size_t) { return true; };
  OpenService(Instant(5));
  const std::string id = FinishedTask(kParent, "settled once", State::kFailed);

  shared::Error error;
  ASSERT_TRUE(service_->OnAssignmentFinishedWithRetry(id, "final", error)) << error.message;
  ASSERT_EQ(attempts_.size(), 1u);
  ASSERT_TRUE(service_->IsSettled(id));

  ASSERT_TRUE(service_->OnAssignmentFinished(id, "final", error)) << error.message;
  ASSERT_TRUE(service_->OnAssignmentFinishedWithRetry(id, "final", error)) << error.message;
  service_->SetCoordinatorBusy(kParent, true);
  service_->SetCoordinatorBusy(kParent, false);
  service_->Flush();
  EXPECT_EQ(attempts_.size(), 1u);
  EXPECT_EQ(pauses_, 0);

  // Restart: a new store and a service over the same state file. The callback would refuse now,
  // and the settled report is still not offered.
  service_.reset();
  store_ = OpenStore();
  answer_ = [](std::size_t) { return false; };
  OpenService(Instant(5));
  EXPECT_TRUE(service_->IsSettled(id));
  ASSERT_TRUE(service_->OnAssignmentFinishedWithRetry(id, "final", error)) << error.message;
  service_->Flush();
  EXPECT_EQ(attempts_.size(), 1u);
  EXPECT_EQ(pauses_, 0);
  EXPECT_EQ(service_->AwaitingCount(kParent), 0u);
  EXPECT_TRUE(service_->warnings().empty());
}

// D: the pauses between attempts run without the service's mutex. A pause asks the service about
// another coordinator from a second thread; the answer must come back while the pause runs.
TEST_F(AssignmentDeliverRetryTest, D_PausesRunWithoutTheServiceLock) {
  answer_ = [](std::size_t) { return false; };
  // The service is set once it exists; the pauses below run only after that.
  AssignmentReportService* service = nullptr;
  std::vector<std::size_t> seen_during_pause;
  RetryPolicy policy;
  policy.pauses.assign(2, Ms(0));
  policy.pause = [&](Ms) {
    auto reply = std::make_shared<std::promise<std::size_t>>();
    std::future<std::size_t> answer = reply->get_future();
    // Detached on purpose: if the pause held the mutex, this thread would block, and the test
    // would fail at the wait below instead of hanging.
    std::thread([service, reply] { reply->set_value(service->AwaitingCount(kOther)); }).detach();
    ASSERT_EQ(answer.wait_for(std::chrono::seconds(5)), std::future_status::ready)
        << "the service mutex is held during a pause";
    seen_during_pause.push_back(answer.get());
  };
  OpenService(policy);
  service = service_.get();

  // The other coordinator has one awaiting report (it is busy, so nothing is delivered to it).
  service_->SetCoordinatorBusy(kOther, true);
  const std::string other = FinishedTask(kOther, "other coordinator", State::kCompleted);
  shared::Error error;
  ASSERT_TRUE(service_->OnAssignmentFinished(other, "other", error)) << error.message;
  ASSERT_EQ(service_->AwaitingCount(kOther), 1u);

  const std::string id = FinishedTask(kParent, "refused", State::kCompleted);
  ASSERT_TRUE(service_->OnAssignmentFinishedWithRetry(id, "final", error)) << error.message;

  EXPECT_EQ(attempts_.size(), 3u);
  EXPECT_EQ(seen_during_pause, (std::vector<std::size_t>{1u, 1u}));
  EXPECT_FALSE(service_->IsSettled(id));
}

}  // namespace
}  // namespace mcode::agent_modules::bunny
