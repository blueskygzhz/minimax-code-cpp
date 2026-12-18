#pragma once

// Reports of finished assignments, merged per coordinator. Mirrors AssignmentReportService
// (packages/local-runtime-v2/src/service/assignment/orchestration/report.service.ts) at library
// level, without the RPC or tool surface:
//   - OnAssignmentFinished(id, final_text) is the completion event. It reads the record from the
//     AssignmentStore; only completed and failed are accepted, and only when report_back is set.
//     The caller supplies final_text (the task Session's last reply); no model runs here.
//   - Each report is one <task-report> block (see RenderTaskReport in assignment_report.cc). It is
//     added to its coordinator's batch once per assignment_id, whatever number of completion events
//     arrive. A repeated event only tries delivery again.
//   - A coordinator that has a Turn in progress is marked with SetCoordinatorBusy(id, true). Its
//     reports wait (awaiting) until SetCoordinatorBusy(id, false). An idle coordinator gets its
//     reports at once. Delivery joins every awaiting report of the coordinator into one combined
//     text and hands it to the injected DeliverFn; a true return settles them.
//   - A false return from DeliverFn is retried under the retry policy by the completion event
//     (OnAssignmentFinished and its repeats). If it is still refused, the reports stay awaiting and
//     a warning names them. Flush() and the next SetCoordinatorBusy(id, false) make one attempt
//     each. Flush skips coordinators that are busy.
//   - OnAssignmentFinishedWithRetry retries OnAssignmentFinished under the retry policy while it
//     returns false. That is idempotent: the duplicate check is by assignment_id, so a retry after
//     a stored report only tries the delivery again and never adds a second entry.
//   - The batches are persisted in one JSON file (state_file), replaced atomically on every change.
//     A settled report is never delivered again, and an awaiting one survives a restart and is
//     delivered by the next Flush or idle transition. Nothing is delivered by the constructor.
//     If the file cannot be read, the service refuses every change (STORAGE_ERROR) and touches
//     nothing.
//
// Every operation holds this service's mutex. DeliverFn runs without it, and so does every pause
// between delivery attempts, so DeliverFn may call back into the service (for example
// SetCoordinatorBusy when it starts a coordinator Turn).

#include <cstddef>
#include <filesystem>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "agent-modules/bunny/assignment_retry.h"
#include "agent-modules/bunny/assignment_store.h"
#include "shared/error.h"

namespace mcode::agent_modules::bunny {

// The most bytes of a final_text that a report carries. Longer text is cut at a UTF-8 character
// boundary and the cut is marked in the report.
inline constexpr std::size_t kMaxReportFinalTextBytes = 4096;

class AssignmentReportService {
 public:
  // Delivers `combined_text` to the coordinator `assigner_session_id`. Returns whether it was
  // delivered; false keeps the reports awaiting.
  using DeliverFn =
      std::function<bool(const std::string& assigner_session_id, const std::string& combined_text)>;

  // `store` must outlive the service. `state_file` is created on the first change; its parent
  // directory is created as needed. The constructor reads it (a missing file is an empty state) and
  // delivers nothing. `retry` sets the schedule of OnAssignmentFinishedWithRetry.
  AssignmentReportService(AssignmentStore& store, std::filesystem::path state_file,
                          DeliverFn deliver, RetryPolicy retry = RetryPolicy());

  // The completion event of an assignment that has moved to completed or failed. Refused with
  // INVALID_ARGUMENT in any other state and with NOT_FOUND for an unknown id. An assignment with
  // report_back false gets no report and the call succeeds. Otherwise the report joins its
  // coordinator's batch, unless it is already there (then nothing is added). Delivery is then
  // attempted when the coordinator is idle. A refused delivery is retried under the retry policy;
  // if the last attempt is refused too, the report stays awaiting and a warning is written. That is
  // not an error of this call. Returns false only when the state cannot be stored, and then the
  // report is not added.
  bool OnAssignmentFinished(const std::string& assignment_id, const std::string& final_text,
                            shared::Error& error);

  // OnAssignmentFinished, retried under the retry policy for as long as it returns false. No lock
  // is held between the attempts. When the last attempt fails, the report is not added, a warning
  // names the assignment (also written to stderr), and false is returned with the last error.
  bool OnAssignmentFinishedWithRetry(const std::string& assignment_id,
                                     const std::string& final_text, shared::Error& error);

  // Marks a coordinator busy (its Turn is in progress) or idle. Going idle delivers its awaiting
  // reports, unless a delivery is already running for it.
  void SetCoordinatorBusy(const std::string& assigner_session_id, bool busy);

  // Retries delivery for every idle coordinator that has awaiting reports.
  void Flush();

  // Reports of this coordinator that are not settled yet.
  std::size_t AwaitingCount(const std::string& assigner_session_id) const;

  // Whether the report of this assignment was delivered (settled) by this or an earlier process.
  bool IsSettled(const std::string& assignment_id) const;

  // Problems met while loading, saving or delivering, one line each.
  std::vector<std::string> warnings() const;

 private:
  struct Entry {
    std::string assignment_id;
    std::string assigner_session_id;
    // The rendered <task-report> block of this assignment.
    std::string text;
    bool settled = false;
  };

  // Requires mutex_ (held by `lock`); releases it around deliver_ and around each pause. With
  // retry_refused, a refused delivery is retried under retry_ before the reports stay awaiting.
  void DeliverLocked(std::unique_lock<std::mutex>& lock, std::string assigner_session_id,
                     bool retry_refused);
  // Writes every entry to state_file_. Requires mutex_.
  bool SaveLocked(std::string& error) const;
  // Reads state_file_ into entries_. Sets usable_ to false on any problem. Requires mutex_.
  void LoadLocked();

  AssignmentStore& store_;
  const std::filesystem::path state_file_;
  const DeliverFn deliver_;
  const RetryPolicy retry_;
  mutable std::mutex mutex_;
  // Every report ever added, in the order added; settled ones stay for the duplicate check.
  std::vector<Entry> entries_;
  std::unordered_map<std::string, std::size_t> index_;
  std::set<std::string> busy_;
  // Coordinators with a delivery in flight; a second one waits for the first.
  std::set<std::string> delivering_;
  bool usable_ = true;
  std::vector<std::string> warnings_;
};

}  // namespace mcode::agent_modules::bunny
