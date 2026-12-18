#include "agent-modules/bunny/assignment_store.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <mutex>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "shared/jsonl.h"
#include "shared/strings.h"
#include "shared/uuid.h"

namespace mcode::agent_modules::bunny {
namespace fs = std::filesystem;

namespace {

constexpr const char* kRecordFile = "record.json";
constexpr const char* kWorkDir = "work";
constexpr int kDispatchAttempts = 8;

// Every AssignmentStore of the process reads and rewrites the same files, so each public operation
// holds this lock for its whole read-modify-write.
std::mutex& StoreMutex() {
  static std::mutex mutex;
  return mutex;
}

shared::Error Fail(const char* code, std::string message) {
  return shared::RuntimeError(code, std::move(message));
}

bool IsBlank(const std::string& value) { return shared::Trim(value).empty(); }

std::int64_t WallClockMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

struct StateEntry {
  AssignmentState state;
  const char* name;
};

constexpr StateEntry kStates[] = {
    {AssignmentState::kQueued, "queued"},
    {AssignmentState::kRunning, "running"},
    {AssignmentState::kWaitingAnswer, "waiting_answer"},
    {AssignmentState::kWaitingApproval, "waiting_approval"},
    {AssignmentState::kCompleted, "completed"},
    {AssignmentState::kFailed, "failed"},
    {AssignmentState::kCancelled, "cancelled"},
};

bool StateFromName(const std::string& name, AssignmentState& out) {
  for (const StateEntry& entry : kStates) {
    if (name == entry.name) {
      out = entry.state;
      return true;
    }
  }
  return false;
}

nlohmann::json ToJson(const AssignmentRecord& record) {
  return {
      {"assignment_id", record.assignment_id},
      {"space_id", record.space_id},
      {"assigner_session_id", record.assigner_session_id},
      {"session_id", record.session_id},
      {"goal", record.goal},
      {"done_when", record.done_when},
      {"report_back", record.report_back},
      {"state", AssignmentStateName(record.state)},
      {"work_dir", record.work_dir},
      {"created_at", record.created_at},
      {"updated_at", record.updated_at},
  };
}

// Reads one record from its JSON form; `why` says which field is wrong.
bool ParseRecord(const nlohmann::json& document, AssignmentRecord& out, std::string& why) {
  if (!document.is_object()) {
    why = "not a JSON object";
    return false;
  }
  const auto text_field = [&document, &why](const char* key, std::string& field) {
    if (!document.contains(key) || !document[key].is_string()) {
      why = std::string("missing string field ") + key;
      return false;
    }
    field = document[key].get<std::string>();
    return true;
  };
  const auto int_field = [&document, &why](const char* key, std::int64_t& field) {
    if (!document.contains(key) || !document[key].is_number_integer()) {
      why = std::string("missing integer field ") + key;
      return false;
    }
    field = document[key].get<std::int64_t>();
    return true;
  };

  AssignmentRecord record;
  std::string state_name;
  if (!text_field("assignment_id", record.assignment_id) ||
      !text_field("space_id", record.space_id) ||
      !text_field("assigner_session_id", record.assigner_session_id) ||
      !text_field("session_id", record.session_id) || !text_field("goal", record.goal) ||
      !text_field("work_dir", record.work_dir) || !text_field("state", state_name) ||
      !int_field("created_at", record.created_at) ||
      !int_field("updated_at", record.updated_at)) {
    if (why.empty()) why = "invalid record";
    return false;
  }
  if (!document.contains("done_when") || !document["done_when"].is_array()) {
    why = "missing array field done_when";
    return false;
  }
  for (const auto& item : document["done_when"]) {
    if (!item.is_string()) {
      why = "done_when must hold strings";
      return false;
    }
    record.done_when.push_back(item.get<std::string>());
  }
  if (!document.contains("report_back") || !document["report_back"].is_boolean()) {
    why = "missing boolean field report_back";
    return false;
  }
  record.report_back = document["report_back"].get<bool>();
  if (!StateFromName(state_name, record.state)) {
    why = "unknown state " + state_name;
    return false;
  }
  if (record.assignment_id.empty() || record.assigner_session_id.empty() ||
      record.session_id.empty() || record.goal.empty() || !fs::path(record.work_dir).is_absolute()) {
    why = "record has an empty identity field or a relative work_dir";
    return false;
  }
  out = std::move(record);
  return true;
}

bool ReadRecord(const fs::path& file, AssignmentRecord& out, std::string& why) {
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    why = "cannot read";
    return false;
  }
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const nlohmann::json document = nlohmann::json::parse(text, nullptr, false);
  if (document.is_discarded()) {
    why = "malformed JSON";
    return false;
  }
  return ParseRecord(document, out, why);
}

// record.json of `record`, replaced atomically; the assignment directory is created if missing.
bool WriteRecordFile(const fs::path& root, const AssignmentRecord& record, std::string& message) {
  return shared::WriteFileAtomic(root / record.assignment_id / kRecordFile,
                                 ToJson(record).dump(2) + "\n", message);
}

}  // namespace

const char* AssignmentStateName(AssignmentState state) {
  for (const StateEntry& entry : kStates) {
    if (entry.state == state) return entry.name;
  }
  return "unknown";
}

bool CanTransition(AssignmentState from, AssignmentState to) {
  switch (from) {
    case AssignmentState::kQueued:
      return to == AssignmentState::kRunning || to == AssignmentState::kCancelled;
    case AssignmentState::kRunning:
      return to == AssignmentState::kWaitingAnswer || to == AssignmentState::kWaitingApproval ||
             to == AssignmentState::kCompleted || to == AssignmentState::kFailed ||
             to == AssignmentState::kCancelled;
    case AssignmentState::kWaitingAnswer:
    case AssignmentState::kWaitingApproval:
      return to == AssignmentState::kRunning;
    case AssignmentState::kCompleted:
    case AssignmentState::kFailed:
    case AssignmentState::kCancelled:
      return false;
  }
  return false;
}

AssignmentStore::AssignmentStore(fs::path root, CreateSessionFn create_session)
    : root_(std::move(root)), create_session_(std::move(create_session)) {
  std::error_code ec;
  const fs::path absolute = fs::absolute(root_, ec);
  if (!ec) root_ = absolute;

  std::lock_guard<std::mutex> lock(StoreMutex());
  // A missing root holds no assignments yet.
  if (!fs::is_directory(root_, ec)) return;
  fs::directory_iterator it(root_, ec);
  const fs::directory_iterator end;
  for (; !ec && it != end; it.increment(ec)) {
    const fs::path directory = it->path();
    const fs::path file = directory / kRecordFile;
    std::error_code file_ec;
    if (!fs::is_regular_file(file, file_ec)) continue;  // a directory without a record holds none
    AssignmentRecord record;
    std::string why;
    if (!ReadRecord(file, record, why)) {
      load_warnings_.push_back(file.string() + ": " + why);
      continue;
    }
    if (record.assignment_id != directory.filename().string()) {
      load_warnings_.push_back(file.string() + ": assignment_id does not match its directory");
      continue;
    }
    last_stamp_ = std::max({last_stamp_, record.created_at, record.updated_at});
    records_[record.assignment_id] = std::move(record);
  }
  if (ec) load_warnings_.push_back(root_.string() + ": cannot list: " + ec.message());
}

std::int64_t AssignmentStore::NextStamp() {
  last_stamp_ = std::max(WallClockMs(), last_stamp_ + 1);
  return last_stamp_;
}

bool AssignmentStore::Dispatch(const std::string& assigner_session_id, const std::string& goal,
                               const std::vector<std::string>& done_when,
                               const std::string& space_id, AssignmentRecord& out,
                               shared::Error& error, bool report_back) {
  if (IsBlank(assigner_session_id)) {
    error = Fail("INVALID_ARGUMENT", "assigner_session_id must not be blank");
    return false;
  }
  if (IsBlank(goal)) {
    error = Fail("INVALID_ARGUMENT", "goal must not be blank");
    return false;
  }

  std::lock_guard<std::mutex> lock(StoreMutex());
  std::error_code ec;
  fs::create_directories(root_, ec);
  if (ec) {
    error = Fail("STORAGE_ERROR", "cannot create " + root_.string() + ": " + ec.message());
    return false;
  }

  // The Session comes first, so a refused spawn leaves neither a record nor a work directory.
  std::string session_id;
  if (create_session_) {
    std::string spawn_error;
    session_id = create_session_(assigner_session_id, goal, spawn_error);
    if (session_id.empty()) {
      error = Fail("TASK_SPAWN_FAILED", spawn_error.empty()
                                            ? "the assignment's Session could not be created."
                                            : spawn_error);
      return false;
    }
  } else {
    session_id = shared::NewUuid();
  }

  // create_directory is not recursive and fails when the path exists, so a taken id is never reused.
  std::string id;
  fs::path directory;
  for (int attempt = 0; attempt < kDispatchAttempts && id.empty(); ++attempt) {
    const std::string candidate = shared::NewUuid();
    const fs::path path = root_ / candidate;
    const bool created = fs::create_directory(path, ec);
    if (ec) {
      error = Fail("STORAGE_ERROR", "cannot create " + path.string() + ": " + ec.message());
      return false;
    }
    if (created) {
      id = candidate;
      directory = path;
    }
  }
  if (id.empty()) {
    error = Fail("STORAGE_ERROR", "cannot allocate a new assignment directory");
    return false;
  }

  const fs::path work = directory / kWorkDir;
  fs::create_directory(work, ec);
  if (ec) {
    fs::remove_all(directory, ec);
    error = Fail("STORAGE_ERROR", "cannot create " + work.string() + ": " + ec.message());
    return false;
  }

  AssignmentRecord record;
  record.assignment_id = id;
  record.space_id = space_id;
  record.assigner_session_id = assigner_session_id;
  record.session_id = session_id;
  record.goal = goal;
  record.done_when = done_when;
  record.report_back = report_back;
  record.state = AssignmentState::kQueued;
  record.work_dir = work.string();
  record.created_at = NextStamp();
  record.updated_at = record.created_at;

  std::string message;
  if (!WriteRecordFile(root_, record, message)) {
    fs::remove_all(directory, ec);
    error = Fail("STORAGE_ERROR", message);
    return false;
  }
  records_[id] = record;
  out = record;
  return true;
}

bool AssignmentStore::Get(const std::string& assignment_id, AssignmentRecord& out,
                          shared::Error& error) const {
  if (IsBlank(assignment_id)) {
    error = Fail("INVALID_ARGUMENT", "assignment_id must not be blank");
    return false;
  }
  std::lock_guard<std::mutex> lock(StoreMutex());
  const auto found = records_.find(assignment_id);
  if (found == records_.end()) {
    error = Fail("NOT_FOUND", "no assignment " + assignment_id);
    return false;
  }
  out = found->second;
  return true;
}

bool AssignmentStore::ListByAssigner(const std::string& assigner_session_id,
                                     std::vector<AssignmentRecord>& out,
                                     shared::Error& error) const {
  out.clear();
  if (IsBlank(assigner_session_id)) {
    error = Fail("INVALID_ARGUMENT", "assigner_session_id must not be blank");
    return false;
  }
  std::lock_guard<std::mutex> lock(StoreMutex());
  for (const auto& [id, record] : records_) {
    if (record.assigner_session_id == assigner_session_id) out.push_back(record);
  }
  // Stamps are unique within the store, so created_at orders the list exactly.
  std::sort(out.begin(), out.end(), [](const AssignmentRecord& a, const AssignmentRecord& b) {
    return a.created_at < b.created_at;
  });
  return true;
}

bool AssignmentStore::Transition(const std::string& assignment_id, AssignmentState to,
                                 AssignmentRecord& out, shared::Error& error) {
  if (IsBlank(assignment_id)) {
    error = Fail("INVALID_ARGUMENT", "assignment_id must not be blank");
    return false;
  }
  std::lock_guard<std::mutex> lock(StoreMutex());
  const auto found = records_.find(assignment_id);
  if (found == records_.end()) {
    error = Fail("NOT_FOUND", "no assignment " + assignment_id);
    return false;
  }
  AssignmentRecord& current = found->second;
  if (!CanTransition(current.state, to)) {
    error = Fail("INVALID_TRANSITION",
                 "assignment " + assignment_id + " cannot move from " +
                     AssignmentStateName(current.state) + " to " + AssignmentStateName(to));
    return false;
  }

  AssignmentRecord next = current;
  next.state = to;
  next.updated_at = NextStamp();
  std::string message;
  if (!WriteRecordFile(root_, next, message)) {
    error = Fail("STORAGE_ERROR", message);
    return false;
  }
  current = next;
  out = next;
  return true;
}

}  // namespace mcode::agent_modules::bunny
