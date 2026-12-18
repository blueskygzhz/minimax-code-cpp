#include "agent-modules/bunny/assignment_report.h"

#include <algorithm>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "shared/jsonl.h"
#include "shared/strings.h"

namespace mcode::agent_modules::bunny {

namespace {

constexpr const char* kReportOpen = "<task-report>";
constexpr const char* kReportClose = "</task-report>";
constexpr int kStateFileVersion = 1;

shared::Error Fail(const char* code, std::string message) {
  return shared::RuntimeError(code, std::move(message));
}

// Escapes the envelope characters, so that no field can close the report or open another one.
std::string Escape(const std::string& value) {
  std::string out;
  out.reserve(value.size());
  for (const char c : value) {
    if (c == '&') {
      out += "&amp;";
    } else if (c == '<') {
      out += "&lt;";
    } else if (c == '>') {
      out += "&gt;";
    } else {
      out.push_back(c);
    }
  }
  return out;
}

// A single-line header value: escaped, with line breaks turned into spaces so that no value can
// start a new "label:" line.
std::string HeaderValue(const std::string& value) {
  std::string flat = value;
  for (char& c : flat) {
    if (c == '\n' || c == '\r') c = ' ';
  }
  return Escape(flat);
}

// The final_text of a report: at most kMaxReportFinalTextBytes bytes, cut at a character boundary
// (a UTF-8 continuation byte is never the first byte kept), then escaped. A cut is marked.
std::string FinalTextBody(const std::string& final_text) {
  if (final_text.size() <= kMaxReportFinalTextBytes) return Escape(final_text);
  std::size_t keep = kMaxReportFinalTextBytes;
  while (keep > 0 && (static_cast<unsigned char>(final_text[keep]) & 0xC0) == 0x80) --keep;
  return Escape(final_text.substr(0, keep)) + "\n[truncated: final_text is " +
         std::to_string(final_text.size()) + " bytes; the first " + std::to_string(keep) +
         " bytes are kept]";
}

// The <task-report> block of one finished assignment.
std::string RenderTaskReport(const AssignmentRecord& record, const std::string& final_text) {
  return std::string(kReportOpen) + "\n" +
         "assignment_id: " + HeaderValue(record.assignment_id) + "\n" +
         "session_id: " + HeaderValue(record.session_id) + "\n" +
         "goal: " + HeaderValue(record.goal) + "\n" +
         "state: " + AssignmentStateName(record.state) + "\n" +
         "work_dir: " + HeaderValue(record.work_dir) + "\n" +
         "final_text:\n" + FinalTextBody(final_text) + "\n" + kReportClose;
}

bool IsFinished(AssignmentState state) {
  return state == AssignmentState::kCompleted || state == AssignmentState::kFailed;
}

}  // namespace

AssignmentReportService::AssignmentReportService(AssignmentStore& store,
                                                 std::filesystem::path state_file,
                                                 DeliverFn deliver, RetryPolicy retry)
    : store_(store),
      state_file_(std::move(state_file)),
      deliver_(std::move(deliver)),
      retry_(std::move(retry)) {
  std::lock_guard<std::mutex> lock(mutex_);
  LoadLocked();
}

bool AssignmentReportService::OnAssignmentFinished(const std::string& assignment_id,
                                                   const std::string& final_text,
                                                   shared::Error& error) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (!usable_) {
    error = Fail("STORAGE_ERROR", "the report state " + state_file_.string() +
                                      " could not be read; no report is accepted");
    return false;
  }
  AssignmentRecord record;
  if (!store_.Get(assignment_id, record, error)) return false;
  if (!IsFinished(record.state)) {
    error = Fail("INVALID_ARGUMENT", "assignment " + assignment_id + " is " +
                                         AssignmentStateName(record.state) +
                                         "; only completed and failed assignments are reported");
    return false;
  }
  if (!record.report_back) return true;

  const auto known = index_.find(assignment_id);
  if (known != index_.end()) {
    // Already in a batch: only the delivery is retried.
    DeliverLocked(lock, entries_[known->second].assigner_session_id, true);
    return true;
  }

  entries_.push_back(Entry{record.assignment_id, record.assigner_session_id,
                           RenderTaskReport(record, final_text), false});
  index_[record.assignment_id] = entries_.size() - 1;
  std::string message;
  if (!SaveLocked(message)) {
    index_.erase(record.assignment_id);
    entries_.pop_back();
    error = Fail("STORAGE_ERROR", message);
    return false;
  }
  DeliverLocked(lock, record.assigner_session_id, true);
  return true;
}

bool AssignmentReportService::OnAssignmentFinishedWithRetry(const std::string& assignment_id,
                                                            const std::string& final_text,
                                                            shared::Error& error) {
  const std::size_t retries = retry_.pauses.size();
  for (std::size_t attempt = 0;; ++attempt) {
    if (OnAssignmentFinished(assignment_id, final_text, error)) return true;
    if (attempt >= retries) break;
    // Paused without the mutex, so the RPC thread's SetCoordinatorBusy is not held up.
    retry_.pause(retry_.pauses[attempt]);
  }

  const std::string message = "the completion of assignment " + assignment_id +
                              " could not be reported after " + std::to_string(retries + 1) +
                              " attempts (" + error.message + "); its report was not added";
  {
    std::lock_guard<std::mutex> lock(mutex_);
    warnings_.push_back(message);
  }
  std::cerr << "warning: " << message << "\n";
  return false;
}

void AssignmentReportService::SetCoordinatorBusy(const std::string& assigner_session_id,
                                                 bool busy) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (busy) {
    busy_.insert(assigner_session_id);
    return;
  }
  busy_.erase(assigner_session_id);
  DeliverLocked(lock, assigner_session_id, false);
}

void AssignmentReportService::Flush() {
  std::unique_lock<std::mutex> lock(mutex_);
  if (!usable_) return;
  std::vector<std::string> coordinators;
  for (const Entry& entry : entries_) {
    if (entry.settled) continue;
    if (std::find(coordinators.begin(), coordinators.end(), entry.assigner_session_id) ==
        coordinators.end()) {
      coordinators.push_back(entry.assigner_session_id);
    }
  }
  for (const std::string& assigner : coordinators) DeliverLocked(lock, assigner, false);
}

std::size_t AssignmentReportService::AwaitingCount(const std::string& assigner_session_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::size_t count = 0;
  for (const Entry& entry : entries_) {
    if (!entry.settled && entry.assigner_session_id == assigner_session_id) ++count;
  }
  return count;
}

bool AssignmentReportService::IsSettled(const std::string& assignment_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto known = index_.find(assignment_id);
  return known != index_.end() && entries_[known->second].settled;
}

std::vector<std::string> AssignmentReportService::warnings() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return warnings_;
}

void AssignmentReportService::DeliverLocked(std::unique_lock<std::mutex>& lock,
                                            std::string assigner_session_id, bool retry_refused) {
  // Taken by value: the lock is released below, and entries_ may grow meanwhile.
  if (!usable_ || busy_.count(assigner_session_id) > 0 ||
      delivering_.count(assigner_session_id) > 0) {
    return;
  }
  // The mark stays set through the pauses, so another caller for this coordinator returns at once
  // and this loop picks up whatever is awaiting after each pause.
  delivering_.insert(assigner_session_id);
  // Refused attempts in a row for the batch being delivered.
  std::size_t refusals = 0;
  while (usable_ && busy_.count(assigner_session_id) == 0) {
    // Entries are only ever appended, so the indexes taken here stay valid while the lock is
    // released for the callback.
    std::vector<std::size_t> batch;
    std::string combined;
    for (std::size_t i = 0; i < entries_.size(); ++i) {
      const Entry& entry = entries_[i];
      if (entry.settled || entry.assigner_session_id != assigner_session_id) continue;
      batch.push_back(i);
      if (!combined.empty()) combined += "\n";
      combined += entry.text;
    }
    if (batch.empty()) break;

    lock.unlock();
    bool delivered = false;
    // A throw is not a refusal: it is reported once and not retried.
    bool threw = false;
    std::string failure;
    try {
      delivered = deliver_(assigner_session_id, combined);
    } catch (const std::exception& e) {
      threw = true;
      failure = std::string(": ") + e.what();
    } catch (...) {
      threw = true;
      failure = ": unknown exception";
    }
    lock.lock();

    if (!delivered) {
      if (retry_refused && !threw && refusals < retry_.pauses.size()) {
        // Paused without mutex_, so other coordinators and SetCoordinatorBusy are not held up.
        const std::chrono::milliseconds delay = retry_.pauses[refusals];
        ++refusals;
        lock.unlock();
        retry_.pause(delay);
        lock.lock();
        continue;
      }
      std::string ids;
      for (const std::size_t i : batch) {
        if (!ids.empty()) ids += ", ";
        ids += entries_[i].assignment_id;
      }
      warnings_.push_back("delivery to " + assigner_session_id + " failed after " +
                          std::to_string(refusals + 1) + " attempt(s); report(s) of assignment(s) " +
                          ids + " stay awaiting" + failure);
      break;
    }
    refusals = 0;
    for (const std::size_t i : batch) entries_[i].settled = true;
    std::string message;
    if (!SaveLocked(message)) {
      // Delivered in this process, so it is not sent again here; a restart may send it once more.
      warnings_.push_back("reports delivered to " + assigner_session_id +
                          " are not marked settled on disk: " + message);
    }
  }
  delivering_.erase(assigner_session_id);
}

bool AssignmentReportService::SaveLocked(std::string& error) const {
  nlohmann::json reports = nlohmann::json::array();
  for (const Entry& entry : entries_) {
    reports.push_back({
        {"assignment_id", entry.assignment_id},
        {"assigner_session_id", entry.assigner_session_id},
        {"text", entry.text},
        {"settled", entry.settled},
    });
  }
  const nlohmann::json document = {{"version", kStateFileVersion}, {"reports", reports}};
  return shared::WriteFileAtomic(state_file_, document.dump(2) + "\n", error);
}

void AssignmentReportService::LoadLocked() {
  std::error_code ec;
  if (!std::filesystem::exists(state_file_, ec)) return;

  const auto refuse = [this](const std::string& why) {
    usable_ = false;
    warnings_.push_back(state_file_.string() + ": " + why +
                        "; no report is delivered or accepted, the file is left untouched");
  };

  std::ifstream in(state_file_, std::ios::binary);
  if (!in) {
    refuse("cannot read");
    return;
  }
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const nlohmann::json document = nlohmann::json::parse(text, nullptr, false);
  if (document.is_discarded() || !document.is_object() || !document.contains("version") ||
      document["version"] != kStateFileVersion || !document.contains("reports") ||
      !document["reports"].is_array()) {
    refuse("malformed report state");
    return;
  }

  std::vector<Entry> loaded;
  std::unordered_map<std::string, std::size_t> index;
  for (const nlohmann::json& item : document["reports"]) {
    if (!item.is_object() || !item.contains("assignment_id") ||
        !item["assignment_id"].is_string() || !item.contains("assigner_session_id") ||
        !item["assigner_session_id"].is_string() || !item.contains("text") ||
        !item["text"].is_string() || !item.contains("settled") || !item["settled"].is_boolean()) {
      refuse("a report entry is malformed");
      return;
    }
    Entry entry{item["assignment_id"].get<std::string>(),
                item["assigner_session_id"].get<std::string>(), item["text"].get<std::string>(),
                item["settled"].get<bool>()};
    if (entry.assignment_id.empty() || index.count(entry.assignment_id) > 0) {
      refuse("a report entry repeats or lacks its assignment_id " + entry.assignment_id);
      return;
    }
    index[entry.assignment_id] = loaded.size();
    loaded.push_back(std::move(entry));
  }
  entries_ = std::move(loaded);
  index_ = std::move(index);
}

}  // namespace mcode::agent_modules::bunny
