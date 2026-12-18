#include "agent-modules/bunny/assignment_store.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <set>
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
constexpr const char* kLedgerFile = "events.jsonl";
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

const char* EventTypeName(AssignmentEventType type) {
  return type == AssignmentEventType::kDispatched ? "dispatched" : "transition";
}

nlohmann::json ToJson(const AssignmentRecord& record) {
  nlohmann::json json = {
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
  if (!record.state_reason.empty()) json["state_reason"] = record.state_reason;
  return json;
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
  if (document.contains("state_reason")) {
    if (!document["state_reason"].is_string()) {
      why = "state_reason must be a string";
      return false;
    }
    record.state_reason = document["state_reason"].get<std::string>();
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

// Whether two records hold the same fields.
bool SameRecord(const AssignmentRecord& a, const AssignmentRecord& b) {
  return a.assignment_id == b.assignment_id && a.space_id == b.space_id &&
         a.assigner_session_id == b.assigner_session_id && a.session_id == b.session_id &&
         a.goal == b.goal && a.done_when == b.done_when && a.report_back == b.report_back &&
         a.state == b.state && a.state_reason == b.state_reason && a.work_dir == b.work_dir &&
         a.created_at == b.created_at && a.updated_at == b.updated_at;
}

AssignmentEvent MakeEvent(std::int64_t seq, const std::string& assignment_id,
                          AssignmentEventType type, std::optional<AssignmentState> from,
                          AssignmentState to, std::int64_t at_ms) {
  AssignmentEvent event;
  event.seq = seq;
  event.event_id = shared::NewUuid();
  event.assignment_id = assignment_id;
  event.type = type;
  event.from_state = from;
  event.to_state = to;
  event.at_ms = at_ms;
  return event;
}

// One events.jsonl line, newline included. A dispatched event carries `snapshot`, the whole record,
// so that record.json can be rebuilt from the ledger alone.
std::string EventLine(const AssignmentEvent& event, const AssignmentRecord* snapshot) {
  nlohmann::json line = {
      {"seq", event.seq},
      {"event_id", event.event_id},
      {"assignment_id", event.assignment_id},
      {"type", EventTypeName(event.type)},
      {"from_state", event.from_state ? nlohmann::json(AssignmentStateName(*event.from_state))
                                      : nlohmann::json(nullptr)},
      {"to_state", AssignmentStateName(event.to_state)},
      {"at_ms", event.at_ms},
  };
  if (!event.state_reason.empty()) line["state_reason"] = event.state_reason;
  if (snapshot) line["dispatch"] = ToJson(*snapshot);
  return line.dump() + "\n";
}

// Reads one events.jsonl line. For a dispatched event `snapshot` receives its record.
bool ParseEvent(const nlohmann::json& line, const std::string& assignment_id, AssignmentEvent& out,
                std::optional<AssignmentRecord>& snapshot, std::string& why) {
  if (!line.is_object()) {
    why = "not a JSON object";
    return false;
  }
  if (!line.contains("seq") || !line["seq"].is_number_integer()) {
    why = "missing integer field seq";
    return false;
  }
  if (!line.contains("event_id") || !line["event_id"].is_string() ||
      line["event_id"].get<std::string>().empty()) {
    why = "missing string field event_id";
    return false;
  }
  if (!line.contains("assignment_id") || !line["assignment_id"].is_string() ||
      line["assignment_id"].get<std::string>() != assignment_id) {
    why = "assignment_id does not match its directory";
    return false;
  }
  if (!line.contains("type") || !line["type"].is_string()) {
    why = "missing string field type";
    return false;
  }
  if (!line.contains("at_ms") || !line["at_ms"].is_number_integer()) {
    why = "missing integer field at_ms";
    return false;
  }
  if (!line.contains("to_state") || !line["to_state"].is_string() ||
      !StateFromName(line["to_state"].get<std::string>(), out.to_state)) {
    why = "missing or unknown to_state";
    return false;
  }
  if (!line.contains("from_state")) {
    why = "missing field from_state";
    return false;
  }
  out.from_state.reset();
  const nlohmann::json& from = line["from_state"];
  if (from.is_string()) {
    AssignmentState state;
    if (!StateFromName(from.get<std::string>(), state)) {
      why = "unknown from_state " + from.get<std::string>();
      return false;
    }
    out.from_state = state;
  } else if (!from.is_null()) {
    why = "from_state must be a string or null";
    return false;
  }
  out.state_reason.clear();
  if (line.contains("state_reason")) {
    if (!line["state_reason"].is_string()) {
      why = "state_reason must be a string";
      return false;
    }
    out.state_reason = line["state_reason"].get<std::string>();
  }

  const std::string type = line["type"].get<std::string>();
  out.seq = line["seq"].get<std::int64_t>();
  out.event_id = line["event_id"].get<std::string>();
  out.assignment_id = assignment_id;
  out.at_ms = line["at_ms"].get<std::int64_t>();
  if (type == "dispatched") {
    out.type = AssignmentEventType::kDispatched;
    if (out.from_state) {
      why = "a dispatched event has a from_state";
      return false;
    }
    if (!line.contains("dispatch")) {
      why = "a dispatched event has no dispatch snapshot";
      return false;
    }
    AssignmentRecord record;
    std::string snapshot_why;
    if (!ParseRecord(line["dispatch"], record, snapshot_why)) {
      why = "dispatch snapshot: " + snapshot_why;
      return false;
    }
    snapshot = std::move(record);
  } else if (type == "transition") {
    out.type = AssignmentEventType::kTransition;
    if (!out.from_state) {
      why = "a transition has no from_state";
      return false;
    }
  } else {
    why = "unknown type " + type;
    return false;
  }
  return true;
}

// The record an events.jsonl replays to, and the events it was built from.
struct Replayed {
  AssignmentRecord record;
  std::vector<AssignmentEvent> events;
};

// Replays <assignment>/events.jsonl. A malformed line fails the whole ledger. A repeated event_id is
// applied once: the later line is dropped and noted in `notes`. What remains must be seq 1..n in
// file order, the first event a dispatched one, and every later one a transition the state machine
// allows from the state before it. Otherwise the ledger is corrupt and `why` says where.
bool ReplayLedger(const fs::path& file, const std::string& assignment_id, Replayed& out,
                  std::vector<std::string>& notes, std::string& why) {
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    why = "cannot read";
    return false;
  }

  struct Parsed {
    AssignmentEvent event;
    std::optional<AssignmentRecord> snapshot;
  };
  std::vector<Parsed> parsed;
  std::set<std::string> seen_ids;
  std::string text_line;
  int line_number = 0;
  while (std::getline(in, text_line)) {
    ++line_number;
    const std::string where = "line " + std::to_string(line_number);
    const nlohmann::json document = nlohmann::json::parse(text_line, nullptr, false);
    if (document.is_discarded()) {
      why = where + ": malformed JSON";
      return false;
    }
    Parsed item;
    std::string line_why;
    if (!ParseEvent(document, assignment_id, item.event, item.snapshot, line_why)) {
      why = where + ": " + line_why;
      return false;
    }
    if (!seen_ids.insert(item.event.event_id).second) {
      notes.push_back("duplicate event_id " + item.event.event_id + " on " + where + " ignored");
      continue;
    }
    parsed.push_back(std::move(item));
  }
  if (in.bad()) {
    why = "failed to read";
    return false;
  }
  if (parsed.empty()) {
    why = "no events";
    return false;
  }

  for (std::size_t i = 0; i < parsed.size(); ++i) {
    const std::int64_t expected = static_cast<std::int64_t>(i) + 1;
    if (parsed[i].event.seq != expected) {
      why = "seq " + std::to_string(parsed[i].event.seq) + " where " + std::to_string(expected) +
            " was expected (a line is missing or out of order)";
      return false;
    }
  }

  AssignmentRecord state;
  std::vector<AssignmentEvent> events;
  for (std::size_t i = 0; i < parsed.size(); ++i) {
    const AssignmentEvent& event = parsed[i].event;
    const std::string where = "seq " + std::to_string(event.seq);
    if (i == 0) {
      if (event.type != AssignmentEventType::kDispatched || !parsed[i].snapshot) {
        why = where + " is not a dispatched event";
        return false;
      }
      state = *parsed[i].snapshot;
      if (state.assignment_id != assignment_id || state.state != event.to_state ||
          state.updated_at != event.at_ms) {
        why = where + ": the dispatch snapshot disagrees with its event";
        return false;
      }
    } else {
      if (event.type != AssignmentEventType::kTransition) {
        why = where + " is a second dispatched event";
        return false;
      }
      if (*event.from_state != state.state) {
        why = where + " moves from " + AssignmentStateName(*event.from_state) +
              " but the assignment is in " + AssignmentStateName(state.state);
        return false;
      }
      if (!CanTransition(*event.from_state, event.to_state)) {
        why = where + " is an illegal transition from " + AssignmentStateName(*event.from_state) +
              " to " + AssignmentStateName(event.to_state);
        return false;
      }
      if (event.at_ms < state.updated_at) {
        why = where + " goes back in time";
        return false;
      }
      state.state = event.to_state;
      state.state_reason = event.state_reason;
      state.updated_at = event.at_ms;
    }
    events.push_back(event);
  }
  out.record = std::move(state);
  out.events = std::move(events);
  return true;
}

bool WriteAll(int fd, const std::string& bytes, std::string& message) {
  const char* data = bytes.data();
  std::size_t left = bytes.size();
  while (left > 0) {
    const ssize_t written = ::write(fd, data, left);
    if (written < 0) {
      if (errno == EINTR) continue;
      message = std::strerror(errno);
      return false;
    }
    data += written;
    left -= static_cast<std::size_t>(written);
  }
  return true;
}

// Cuts the ledger at `file` back to `size` bytes and makes that durable.
bool TruncateLedger(const fs::path& file, std::uintmax_t size, std::string& message) {
  const int fd = ::open(file.c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    message = "cannot open " + file.string() + ": " + std::strerror(errno);
    return false;
  }
  const bool ok = ::ftruncate(fd, static_cast<off_t>(size)) == 0 && ::fsync(fd) == 0;
  if (!ok) message = "cannot truncate " + file.string() + ": " + std::strerror(errno);
  ::close(fd);
  return ok;
}

// Appends `lines` to the ledger at `file`, creating it if needed: one write(2) and one fsync(2) per
// line, so each line is on disk before the next one is written. `size_before` is the size the file
// had before the call. On any failure the file is cut back to that size, so no partial or unsynced
// line stays behind, and `message` says why.
bool AppendLedgerLines(const fs::path& file, const std::vector<std::string>& lines,
                       std::uintmax_t& size_before, std::string& message) {
  size_before = 0;
  const int fd = ::open(file.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) {
    message = "cannot open " + file.string() + ": " + std::strerror(errno);
    return false;
  }
  struct stat info {};
  if (::fstat(fd, &info) != 0) {
    message = "cannot stat " + file.string() + ": " + std::strerror(errno);
    ::close(fd);
    return false;
  }
  size_before = static_cast<std::uintmax_t>(info.st_size);

  for (const std::string& line : lines) {
    std::string step_error;
    bool ok = WriteAll(fd, line, step_error);
    if (ok && ::fsync(fd) != 0) {
      step_error = std::strerror(errno);
      ok = false;
    }
    if (!ok) {
      ::close(fd);
      std::string rollback;
      if (!TruncateLedger(file, size_before, rollback)) step_error += "; " + rollback;
      message = "cannot append to " + file.string() + ": " + step_error;
      return false;
    }
  }
  if (::close(fd) != 0) {
    std::string step_error = std::strerror(errno);
    std::string rollback;
    if (!TruncateLedger(file, size_before, rollback)) step_error += "; " + rollback;
    message = "cannot close " + file.string() + ": " + step_error;
    return false;
  }
  return true;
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
      // failed is the way out when the process that waits stops: the channel the sub-Turn waits on
      // goes with the process, so the task cannot resume and the restart fails it.
      return to == AssignmentState::kRunning || to == AssignmentState::kFailed;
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
    LoadAssignment(it->path());
  }
  if (ec) load_warnings_.push_back(root_.string() + ": cannot list: " + ec.message());
}

void AssignmentStore::LoadAssignment(const fs::path& directory) {
  const std::string id = directory.filename().string();
  const fs::path record_file = directory / kRecordFile;
  const fs::path ledger_file = directory / kLedgerFile;
  std::error_code ec;
  std::error_code size_ec;
  const bool has_record = fs::is_regular_file(record_file, ec);
  const bool has_ledger =
      fs::is_regular_file(ledger_file, ec) && fs::file_size(ledger_file, size_ec) > 0 && !size_ec;
  // Neither file: the directory holds no assignment.
  if (!has_record && !has_ledger) return;

  // Accepts a state as loaded: the record, and the events it came from when there are any.
  const auto accept = [this, &id](AssignmentRecord record, std::vector<AssignmentEvent> events) {
    last_stamp_ = std::max({last_stamp_, record.created_at, record.updated_at});
    if (!events.empty()) ledgers_[id] = std::move(events);
    records_[id] = std::move(record);
  };

  Replayed ledger;
  bool ledger_usable = false;
  if (has_ledger) {
    std::vector<std::string> notes;
    std::string why;
    if (!ReplayLedger(ledger_file, id, ledger, notes, why)) {
      load_warnings_.push_back(ledger_file.string() + ": " + why +
                               "; assignment not loaded, files left untouched");
      corrupt_ledgers_.insert(id);
      return;
    }
    for (const std::string& note : notes) {
      load_warnings_.push_back(ledger_file.string() + ": " + note);
    }
    ledger_usable = true;
  }

  AssignmentRecord from_record;
  std::string record_why;
  bool record_usable = false;
  if (has_record) {
    record_usable = ReadRecord(record_file, from_record, record_why);
    if (record_usable && from_record.assignment_id != id) {
      record_usable = false;
      record_why = "assignment_id does not match its directory";
    }
  }

  if (ledger_usable) {
    // The ledger is the commit point, so it decides; record.json is only its snapshot.
    if (record_usable && SameRecord(from_record, ledger.record)) {
      accept(std::move(ledger.record), std::move(ledger.events));
      return;
    }
    const std::string reason = !has_record            ? "record.json is missing"
                               : !record_usable       ? "record.json cannot be used (" + record_why + ")"
                                                      : "record.json differs from events.jsonl";
    std::string message;
    std::string note = record_file.string() + ": " + reason + "; rebuilt from events.jsonl";
    if (!WriteRecordFile(root_, ledger.record, message)) {
      note += " but the rewrite failed: " + message;
    }
    load_warnings_.push_back(note);
    accept(std::move(ledger.record), std::move(ledger.events));
    return;
  }

  // No ledger (an assignment dispatched before the ledger existed): the record alone decides.
  if (!record_usable) {
    load_warnings_.push_back(record_file.string() + ": " + record_why);
    return;
  }
  accept(std::move(from_record), {});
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

  // The ledger is written first; a failure at either step removes the directory again.
  const AssignmentEvent dispatched = MakeEvent(1, id, AssignmentEventType::kDispatched,
                                               std::nullopt, record.state, record.created_at);
  const std::vector<std::string> lines = {EventLine(dispatched, &record)};
  std::string message;
  std::uintmax_t size_before = 0;
  if (!AppendLedgerLines(directory / kLedgerFile, lines, size_before, message)) {
    fs::remove_all(directory, ec);
    error = Fail("STORAGE_ERROR", message);
    return false;
  }
  if (!WriteRecordFile(root_, record, message)) {
    fs::remove_all(directory, ec);
    error = Fail("STORAGE_ERROR", message);
    return false;
  }
  records_[id] = record;
  ledgers_[id] = {dispatched};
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

std::vector<AssignmentRecord> AssignmentStore::ListAll() const {
  std::lock_guard<std::mutex> lock(StoreMutex());
  std::vector<AssignmentRecord> out;
  out.reserve(records_.size());
  for (const auto& [id, record] : records_) out.push_back(record);
  std::sort(out.begin(), out.end(), [](const AssignmentRecord& a, const AssignmentRecord& b) {
    return a.created_at < b.created_at;
  });
  return out;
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
                                 AssignmentRecord& out, shared::Error& error,
                                 const std::string& state_reason) {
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
  next.state_reason = state_reason;
  next.updated_at = NextStamp();

  const fs::path ledger_file = root_ / assignment_id / kLedgerFile;
  const auto ledger = ledgers_.find(assignment_id);
  const bool has_ledger = ledger != ledgers_.end();
  // An assignment dispatched before the ledger existed gets a dispatched snapshot of its current
  // state as seq 1, so that the ledger it starts is complete from here on.
  std::vector<AssignmentEvent> appended;
  std::vector<std::string> lines;
  if (!has_ledger) {
    const AssignmentEvent snapshot = MakeEvent(1, assignment_id, AssignmentEventType::kDispatched,
                                               std::nullopt, current.state, current.updated_at);
    appended.push_back(snapshot);
    lines.push_back(EventLine(snapshot, &current));
  }
  const std::int64_t seq = has_ledger ? ledger->second.back().seq + 1 : 2;
  AssignmentEvent moved = MakeEvent(seq, assignment_id, AssignmentEventType::kTransition,
                                    current.state, to, next.updated_at);
  moved.state_reason = state_reason;
  appended.push_back(moved);
  lines.push_back(EventLine(moved, nullptr));

  // The ledger goes first: once its lines are durable the move is committed, and record.json is
  // only the snapshot of it.
  std::string message;
  std::uintmax_t size_before = 0;
  if (!AppendLedgerLines(ledger_file, lines, size_before, message)) {
    error = Fail("STORAGE_ERROR", message);
    return false;
  }
  if (!WriteRecordFile(root_, next, message)) {
    std::string rollback;
    if (!TruncateLedger(ledger_file, size_before, rollback)) {
      message += "; the ledger could not be rolled back (" + rollback + ")";
    }
    error = Fail("STORAGE_ERROR", message);
    return false;
  }
  auto& events = ledgers_[assignment_id];
  events.insert(events.end(), appended.begin(), appended.end());
  current = next;
  out = next;
  return true;
}

bool AssignmentStore::Events(const std::string& assignment_id, std::vector<AssignmentEvent>& out,
                             shared::Error& error) const {
  out.clear();
  if (IsBlank(assignment_id)) {
    error = Fail("INVALID_ARGUMENT", "assignment_id must not be blank");
    return false;
  }
  std::lock_guard<std::mutex> lock(StoreMutex());
  const auto ledger = ledgers_.find(assignment_id);
  if (ledger != ledgers_.end()) {
    out = ledger->second;
    return true;
  }
  if (corrupt_ledgers_.count(assignment_id) > 0) {
    error = Fail("LEDGER_CORRUPT",
                 "the events of assignment " + assignment_id + " are corrupt; see load_warnings");
    return false;
  }
  if (records_.count(assignment_id) > 0) return true;  // dispatched before the ledger existed
  error = Fail("NOT_FOUND", "no assignment " + assignment_id);
  return false;
}

}  // namespace mcode::agent_modules::bunny
