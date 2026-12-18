#include "agent-tools/ptc_tool.h"

#include "agent-tools/ptc_batch_clock.h"
#include "agent-tools/ptc_return_value.h"
#include "agent-tools/ptc_sdk.h"
#include "agent-tools/ptc_scheduler.h"
#include "agent-tools/ptc_script.h"
#include "agent-tools/ptc_store.h"

#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

namespace mcode::agent_tools {
namespace {

using json = nlohmann::json;
constexpr std::size_t kMaxBridgeMessageBytes = 16 * 1024 * 1024;
constexpr std::size_t kMaxConsoleBytes = 16 * 1024;
constexpr std::size_t kMaxOuterResultBytes = 64 * 1024;
constexpr int kMaxToolCalls = 100;
// Upstream PTC_LIMITS.maxConcurrentToolCalls: parallel sub-calls at once.
constexpr std::size_t kMaxConcurrentToolCalls = 16;
constexpr std::int64_t kDefaultWallClockMs = 120000;
constexpr std::int64_t kMaxWallClockMs = 3600000;
// The largest timeout_ms the bash tool accepts (bash_tool.cc kMaxTimeoutMs); a longer request runs
// with this one, so it is also the most a bash child can extend the program clock by.
constexpr std::int64_t kBashMaxTimeoutMs = 300000;
constexpr std::array<const char*, 23> kDirectOnlyToolNames = {
    "ask_user", "send_to_user", "working_state", "request_feature_enable",
    "request_plugin", "EnterPlanMode", "ExitPlanMode", "create_goal", "get_goal",
    "update_goal", "skill", "tool_search", "history_search", "website_deploy", "task",
    "task_append", "assignment_create", "code_review", "advisor", "run_code", "wrap_up", "mavis",
    kSaveRunCodeScriptName};

bool IsDirectOnlyTool(const std::string& name) {
  return std::find(kDirectOnlyToolNames.begin(), kDirectOnlyToolNames.end(), name) !=
         kDirectOnlyToolNames.end();
}

std::string EnvOr(const char* name, const char* fallback) {
  const char* value = std::getenv(name);
  return value != nullptr && *value != '\0' ? value : fallback;
}

std::string ErrorResult(const std::string& code, const std::string& message,
                        const std::string& call_id) {
  return json{{"status", "failed"},
              {"isError", true},
              {"data", json::object()},
              {"truncation", {{"truncated", "unknown"}}},
              {"error", {{"code", code}, {"message", message}, {"toolCallId", call_id}}}}
      .dump();
}

std::string ReadString(const json& value, const char* key) {
  if (!value.is_object() || !value.contains(key) || !value[key].is_string()) return {};
  return value[key].get<std::string>();
}

// A count the worker reports; anything that is not an unsigned number counts as zero.
std::uint64_t ReadCount(const json& value, const char* key) {
  if (!value.is_object() || !value.contains(key) || !value[key].is_number_unsigned()) return 0;
  return value[key].get<std::uint64_t>();
}

std::int64_t NowEpochMillis() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::int64_t ResolveWallClock(const json& arguments) {
  if (!arguments.contains("timeout_ms") || !arguments["timeout_ms"].is_number()) {
    return kDefaultWallClockMs;
  }
  const double requested = arguments["timeout_ms"].get<double>();
  if (!std::isfinite(requested) || requested <= 0) return kDefaultWallClockMs;
  if (requested > static_cast<double>(kMaxWallClockMs)) return kMaxWallClockMs;
  return static_cast<std::int64_t>(requested);
}

// Upstream run-code wall-clock hint, shown in every wall_clock_exceeded result.
const std::string kWallClockHint =
    "A program stops after 120 seconds by default. For a longer program, pass timeout_ms to "
    "run_code itself, next to code and description, e.g. { code, description, timeout_ms: "
    "600000 } for 10 minutes (at most 3,600,000). tools.bash has its own timeout_ms for one "
    "command. Or use run_in_background: true.";

std::string WallClockMessage(std::int64_t wall_clock_ms) {
  return "PTC stopped: wall_clock_exceeded. This program had " + std::to_string(wall_clock_ms) +
         " ms. " + kWallClockHint;
}

std::string JoinPresent(const std::vector<std::string>& parts) {
  std::string joined;
  for (const std::string& part : parts) {
    if (part.empty()) continue;
    if (!joined.empty()) joined += '\n';
    joined += part;
  }
  return joined;
}

// Upstream OuterText: the final text, whether the program return was cut, and whether a
// mandatory note could not be delivered (PTC_DELIVERY_INCOMPLETE).
struct OuterText {
  std::string text;
  bool incomplete = false;
  bool truncated = false;
};

// Upstream incompleteOuterText: the mandatory notes stay, the program return is not delivered.
OuterText IncompleteOuterText(const std::string& notes) {
  const std::string marker =
      "\n<ptc_error code=\"PTC_DELIVERY_INCOMPLETE\">PTC output exceeded the outer result limit. "
      "Mandatory feedback or the program return was not delivered in full.</ptc_error>";
  const auto limit = static_cast<std::int64_t>(kMaxOuterResultBytes);
  return {TruncateUtf8(notes, limit - static_cast<std::int64_t>(marker.size())) + marker, true,
          false};
}

// Upstream returnShortening: the shortened body and the text it is placed in.
struct ReturnShortening {
  std::string notes;
  std::string before;  // notes and console plus the line break, when present
  std::string body;
  PtcReturnShortenResult shortened;
};

// Upstream placeReturnValue: the structured form when it fits, else the beginning of the value.
OuterText PlaceReturnValue(const ReturnShortening& shortening, const PtcReturnSpill* spill) {
  const auto limit = static_cast<std::int64_t>(kMaxOuterResultBytes);
  const auto before = static_cast<std::int64_t>(shortening.before.size());
  const auto total = static_cast<std::int64_t>(shortening.body.size());
  if (shortening.shortened.report.mode != "head") {
    const auto shown = static_cast<std::int64_t>(shortening.shortened.text.size());
    const std::string notice =
        PtcReturnTruncationNotice(shown, total, spill, &shortening.shortened.report);
    if (before + shown + 1 + static_cast<std::int64_t>(notice.size()) <= limit) {
      return {shortening.before + shortening.shortened.text + "\n" + notice, false, true};
    }
  }
  // Keep the beginning, as before structured shortening: reached when the structure cannot fit
  // or when the note, naming a long artifact path, outgrew the bytes reserved for it.
  const auto notice_for = [&](std::int64_t shown) {
    return PtcReturnTruncationNotice(shown, total, spill, nullptr);
  };
  const std::string total_notice = "\n" + notice_for(total);
  const std::int64_t available = limit - before - static_cast<std::int64_t>(total_notice.size());
  if (available < 0) return IncompleteOuterText(shortening.notes);
  const std::string shown = TruncateUtf8(shortening.body, available);
  return {shortening.before + shown + "\n" +
              notice_for(static_cast<std::int64_t>(shown.size())),
          false, true};
}

// Upstream withReturnSpill / spillPtcReturnValue: the whole value, indented, saved as an artifact.
PtcReturnSpill SpillReturnValue(const std::string& body, const ReturnArtifactWriter& writer) {
  std::string text = body;
  const json parsed = json::parse(body, nullptr, false);
  if (!parsed.is_discarded()) text = parsed.dump(2);
  try {
    std::optional<std::string> reference = writer(text);
    if (reference) return {*reference, {}};
  } catch (...) {
  }
  return {{}, "write_failed"};
}

// Upstream buildOuterText: notes, console and the primary body share the 64 KiB outer limit.
OuterText BuildOuterText(const std::string& notes, const std::string& console,
                         const std::string& header, const std::string& body, bool truncatable,
                         const ReturnArtifactWriter& writer) {
  const std::string leading = JoinPresent({notes, console, header});
  const std::string text = JoinPresent({leading, body});
  if (text.size() <= kMaxOuterResultBytes) return {text, false, false};
  if (!truncatable) return IncompleteOuterText(notes);
  ReturnShortening shortening;
  shortening.notes = notes;
  shortening.before = leading.empty() ? std::string() : leading + "\n";
  shortening.body = body;
  // Room for the value: the limit minus the notes, console, the line break and the reserve.
  const std::int64_t budget = static_cast<std::int64_t>(kMaxOuterResultBytes) -
                              static_cast<std::int64_t>(shortening.before.size()) - 1 -
                              kPtcReturnNoticeReserveBytes;
  shortening.shortened = ShortenPtcReturnValue(body, budget);
  OuterText placed = PlaceReturnValue(shortening, nullptr);
  // Only a return value that was actually cut is saved, then the note names the artifact.
  if (placed.truncated && writer) {
    const PtcReturnSpill spill = SpillReturnValue(body, writer);
    placed = PlaceReturnValue(shortening, &spill);
  }
  return placed;
}

// Upstream STORE_HINT (run-code-description.ts), with the storage this host gives it: a Session's
// values stay on disk in the Session directory.
const std::string kStoreHint =
    "store(key, value, desc) keeps a JSON-serializable value for later run_code calls in this "
    "session, with an optional one-line desc of what it is for; load(key) returns a copy, or "
    "undefined if missing. Values stored in a call are saved when it finishes, including when it "
    "throws; if it is stopped or times out they are discarded.";

// Upstream run-code-tool.ts: at most 200 code points per path; C0 controls are JSON-escaped.
std::string SafeDroppedPath(const std::string& path) {
  constexpr std::size_t kMaxChars = 200;
  std::string safe;
  std::size_t chars = 0;
  for (std::size_t i = 0; i < path.size() && chars < kMaxChars;) {
    const unsigned char lead = static_cast<unsigned char>(path[i]);
    std::size_t length = 1;
    if (lead >= 0xF0) length = 4;
    else if (lead >= 0xE0) length = 3;
    else if (lead >= 0xC0) length = 2;
    const std::string codepoint = path.substr(i, length);
    i += length;
    ++chars;
    if (codepoint.size() == 1 && lead < 0x20) {
      switch (lead) {
        case '\b': safe += "\\b"; break;
        case '\f': safe += "\\f"; break;
        case '\n': safe += "\\n"; break;
        case '\r': safe += "\\r"; break;
        case '\t': safe += "\\t"; break;
        default: {
          char escaped[8];
          std::snprintf(escaped, sizeof(escaped), "\\u%04x", lead);
          safe += escaped;
          break;
        }
      }
    } else {
      safe += codepoint;
    }
  }
  return safe;
}

std::string DroppedUndefinedNote(const json& final_message) {
  if (!final_message.is_object() ||
      final_message.value("type", std::string()) != "completed") {
    return {};
  }
  const auto count = final_message.find("droppedUndefinedCount");
  const auto paths = final_message.find("droppedUndefinedPaths");
  if (count == final_message.end() || paths == final_message.end() || !paths->is_array()) {
    return {};
  }
  bool has_dropped = false;
  try {
    has_dropped = count->is_number_unsigned()
                      ? count->get<std::uint64_t>() > 0
                      : count->is_number_integer() && count->get<std::int64_t>() > 0;
  } catch (...) {
    return {};
  }
  if (!has_dropped) return {};

  std::vector<std::string> safe_paths;
  for (const json& value : *paths) {
    if (!value.is_string()) continue;
    safe_paths.push_back(SafeDroppedPath(value.get<std::string>()));
    if (safe_paths.size() == 5) break;
  }
  if (safe_paths.empty()) return {};
  std::ostringstream note;
  note << "PTC return value dropped undefined fields: ";
  for (std::size_t i = 0; i < safe_paths.size(); ++i) {
    if (i != 0) note << ", ";
    note << safe_paths[i];
  }
  note << " (up to 5 listed).";
  return note.str();
}

// The scripts this program imported, one JSON line each: the real path, the scope every import
// records (upstream records one `ptc-script` scope for the saved scripts) and the SHA-256 of its
// bytes. The Session transcript keeps this text, so the record outlives the Worker. At most this
// many lines are listed; the count of the rest is named.
std::string ScriptImportsBlock(const std::vector<PtcScriptImport>& imports) {
  constexpr std::size_t kMaxListedImports = 32;
  if (imports.empty()) return {};
  std::string block = "<ptc_script_imports>\n";
  for (std::size_t i = 0; i < imports.size() && i < kMaxListedImports; ++i) {
    block += json{{"path", imports[i].path},
                  {"scope", "ptc-script"},
                  {"sha256", imports[i].sha256}}
                 .dump(-1, ' ', false, json::error_handler_t::replace);
    block += '\n';
  }
  if (imports.size() > kMaxListedImports) {
    block += "... " + std::to_string(imports.size() - kMaxListedImports) + " more imports not listed.\n";
  }
  block += "</ptc_script_imports>";
  return block;
}

// What the host keeps of one settled child for the retained facts: the tool the program called,
// the id the child ran under (empty: the answer's error carries it) and the tool's own output cut.
struct ChildFactMeta {
  std::string name;
  std::string tool_call_id;
  bool truncated = false;
};

// Upstream child_error: the failure message is kept to this many characters.
constexpr std::size_t kMaxFactMessageChars = 200;

// The first `count` code points of `text`; a UTF-8 sequence is never cut in half.
std::string FirstCodePoints(const std::string& text, std::size_t count) {
  std::size_t end = 0;
  for (std::size_t chars = 0; end < text.size() && chars < count; ++chars) {
    const auto lead = static_cast<unsigned char>(text[end]);
    std::size_t length = 1;
    if (lead >= 0xF0) {
      length = 4;
    } else if (lead >= 0xE0) {
      length = 3;
    } else if (lead >= 0xC0) {
      length = 2;
    }
    end += length;
  }
  return text.substr(0, std::min(end, text.size()));
}

// Appends the retained facts one settled child leaves (upstream retained facts, the kinds this host
// keeps): its output cut (truncation), its Bash exit status (bash_exit) and its failure
// (child_error). Only what the child reported is recorded.
void RecordChildFacts(json& facts, const ChildFactMeta& meta, const json& child_result) {
  if (!child_result.is_object()) return;
  const json error = child_result.contains("error") && child_result["error"].is_object()
                         ? child_result["error"]
                         : json::object();
  const std::string tool_call_id =
      !meta.tool_call_id.empty() ? meta.tool_call_id : ReadString(error, "toolCallId");
  if (meta.truncated) {
    facts.push_back({{"kind", "truncation"},
                     {"tool", meta.name},
                     {"tool_call_id", tool_call_id},
                     {"truncated", true}});
  }
  if (meta.name == "bash" && child_result.contains("data") && child_result["data"].is_object() &&
      child_result["data"].contains("exitCode") &&
      child_result["data"]["exitCode"].is_number_integer()) {
    facts.push_back({{"kind", "bash_exit"},
                     {"tool_call_id", tool_call_id},
                     {"exitCode", child_result["data"]["exitCode"]}});
  }
  if (child_result.contains("isError") && child_result["isError"].is_boolean() &&
      child_result["isError"].get<bool>()) {
    facts.push_back({{"kind", "child_error"},
                     {"tool_call_id", tool_call_id},
                     {"code", ReadString(error, "code")},
                     {"message", FirstCodePoints(ReadString(error, "message"),
                                                 kMaxFactMessageChars)}});
  }
}

// Keeps the media blocks a child result carries (an image or video the tool attached), in order.
void AppendMedia(json& media, const json& blocks) {
  if (!blocks.is_array()) return;
  for (const json& block : blocks) {
    if (block.is_object() && block.contains("mime") && block["mime"].is_string() &&
        block.contains("data_base64") && block["data_base64"].is_string()) {
      media.push_back({{"mime", block["mime"]}, {"data_base64", block["data_base64"]}});
    }
  }
}

// Sub-call completions, handed from the threads that ran them to the host thread. Each push wakes
// the poll loop through the wake pipe; the loop takes the whole batch.
class ChildCompletions {
 public:
  struct Done {
    std::string request_id;
    std::string name;             // the tool the program called
    std::string tool_call_id;     // the id the child runs under
    agent_core::ToolExecutionMode mode = agent_core::ToolExecutionMode::kParallel;
    agent_core::ToolResult result;
    std::function<json(const agent_core::ToolResult&)> complete;
  };

  ChildCompletions(int wake_read, int wake_write) : wake_read_(wake_read), wake_write_(wake_write) {}

  void Push(Done done) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      done_.push_back(std::move(done));
    }
    const char byte = 1;
    // Non-blocking: a full pipe already has a pending wake-up.
    (void)write(wake_write_, &byte, 1);
  }

  std::vector<Done> Take() {
    char drain[64];
    while (read(wake_read_, drain, sizeof(drain)) > 0) {
    }
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Done> taken;
    taken.swap(done_);
    return taken;
  }

 private:
  int wake_read_;
  int wake_write_;
  std::mutex mutex_;
  std::vector<Done> done_;
};

// Closes its two descriptors when it goes out of scope. Declared before the sub-call scheduler, so
// the threads that write to the wake pipe are joined before it closes.
class FdPair {
 public:
  FdPair() = default;
  FdPair(const FdPair&) = delete;
  FdPair& operator=(const FdPair&) = delete;
  ~FdPair() {
    for (int& fd : fds_) {
      if (fd >= 0) close(fd);
    }
  }
  int read() const { return fds_[0]; }
  int write() const { return fds_[1]; }
  bool Open(bool close_on_exec) {
    if (pipe(fds_) != 0) return false;
    for (int fd : fds_) {
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
      if (close_on_exec) fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    return true;
  }

 private:
  int fds_[2] = {-1, -1};
};

// One write to a pipe. A reader that has exited raises SIGPIPE on the writing thread, which would
// end the host, so SIGPIPE is blocked on this thread for the write and the signal it leaves is
// consumed: the failure comes back as EPIPE.
ssize_t WriteWithoutSigpipe(int fd, const char* data, std::size_t size) {
  sigset_t pipe_only;
  sigemptyset(&pipe_only);
  sigaddset(&pipe_only, SIGPIPE);
  sigset_t previous;
  pthread_sigmask(SIG_BLOCK, &pipe_only, &previous);
  const ssize_t written = write(fd, data, size);
  const int error = errno;
  if (written < 0 && error == EPIPE) {
    timespec no_wait{0, 0};
    sigtimedwait(&pipe_only, nullptr, &no_wait);
  }
  pthread_sigmask(SIG_SETMASK, &previous, nullptr);
  errno = error;
  return written;
}

// The host's end of the worker's stdin. Writes never block: what the pipe does not take now waits
// in the outbox and goes out once the pipe is writable (POLLOUT in the host loop). The host keeps
// reading the worker's stdout meanwhile, so a worker that is still writing cannot hold up a
// message the host is sending to it, and the two ends never wait on each other.
class WorkerInbox {
 public:
  explicit WorkerInbox(int fd) : fd_(fd) { fcntl(fd_, F_SETFL, fcntl(fd_, F_GETFL) | O_NONBLOCK); }

  void Enqueue(const json& message) {
    outbox_ += message.dump();
    outbox_ += '\n';
  }
  bool HasPending() const { return sent_ < outbox_.size(); }
  int fd() const { return fd_; }

  // Writes what the pipe takes now. False when the worker can no longer read (EPIPE or another
  // write failure); a full pipe is not a failure, the rest waits for the next call.
  bool Flush() {
    while (HasPending()) {
      const ssize_t written =
          WriteWithoutSigpipe(fd_, outbox_.data() + sent_, outbox_.size() - sent_);
      if (written < 0 && errno == EINTR) continue;
      if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
      if (written <= 0) return false;
      sent_ += static_cast<std::size_t>(written);
    }
    outbox_.clear();
    sent_ = 0;
    return true;
  }

 private:
  int fd_;
  std::string outbox_;
  std::size_t sent_ = 0;  // bytes of outbox_ already written
};

class RunCodeTool final : public agent_core::Tool, public agent_core::NestedTool {
 public:
  RunCodeTool(std::filesystem::path workspace, std::vector<std::string> child_tool_names,
              const std::atomic<bool>* cancel, const std::optional<std::int64_t>* turn_deadline_ms,
              ReturnArtifactWriter write_artifact, PtcClockMs now_ms, PtcStoreHandle store,
              std::vector<std::filesystem::path> script_roots)
      : workspace_(std::move(workspace)),
        child_tool_names_(std::move(child_tool_names)),
        cancel_(cancel),
        turn_deadline_ms_(turn_deadline_ms),
        write_artifact_(std::move(write_artifact)),
        store_(std::move(store)),
        script_roots_(std::move(script_roots)),
        now_ms_(now_ms ? std::move(now_ms) : PtcClockMs([] { return NowEpochMillis(); })) {
    std::vector<std::string> filtered_child_names;
    for (const std::string& name : child_tool_names_) {
      if (IsDirectOnlyTool(name)) {
        // Upstream directOnlyTools: the name exists in this Turn but only as a top-level call.
        if (std::find(direct_only_names_.begin(), direct_only_names_.end(), name) ==
            direct_only_names_.end()) {
          direct_only_names_.push_back(name);
        }
        continue;
      }
      if (std::find(filtered_child_names.begin(), filtered_child_names.end(), name) ==
          filtered_child_names.end()) {
        filtered_child_names.push_back(name);
      }
    }
    child_tool_names_ = std::move(filtered_child_names);
    definition_.name = "run_code";
    definition_.execution_mode = agent_core::ToolExecutionMode::kSequential;
    definition_.description = BuildDescription();
    definition_.schema = {
        {"type", "object"},
        {"properties",
         {{"code", {{"type", "string"}, {"minLength", 1}}},
          {"description", {{"type", "string"}, {"minLength", 1}, {"maxLength", 1024}}},
          {"timeout_ms", {{"type", "number"},
                          {"description", "Wall-clock limit in milliseconds; defaults to 120000 "
                                          "and is capped at 3600000."}}}}},
        {"required", json::array({"code", "description"})},
        {"additionalProperties", false}};
  }

  // Gives the listed children their definitions, so the description carries their SDK block.
  void SetChildSchemas(const std::vector<agent_core::ToolDefinition>& definitions) {
    child_schemas_.clear();
    for (const agent_core::ToolDefinition& definition : definitions) {
      if (std::find(child_tool_names_.begin(), child_tool_names_.end(), definition.name) ==
          child_tool_names_.end()) {
        continue;
      }
      child_schemas_[definition.name] =
          PtcSdkTool{definition.name, definition.description,
                     nlohmann::ordered_json(definition.schema)};
    }
    definition_.description = BuildDescription();
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  void SetNestedToolExecutor(agent_core::NestedToolExecutor executor) override {
    if (!executor) {
      nested_executor_ = {};
      return;
    }
    nested_executor_ = [this, executor = std::move(executor)](
                           const std::string& name,
                           const json& arguments) -> agent_core::NestedCall {
      if (std::find(child_tool_names_.begin(), child_tool_names_.end(), name) ==
          child_tool_names_.end()) {
        return json::parse(ErrorResult("PTC_TOOL_NOT_FOUND",
                                       "Tool is not available to PTC: " + name, ""));
      }
      return executor(name, arguments);
    };
  }

  void SetNestedToolReply(std::uint64_t reply_key) override { reply_key_ = reply_key; }

  // A child's admission (permission gate, approval, hooks) holds the program clock still; the
  // worker's own timer is held too, so it cannot fire while the host is waiting for the user.
  void BeginNestedAdmission() override {
    std::shared_ptr<PtcBatchClock> paused;
    if (active_batch_ != nullptr && active_batch_->BeginPause(now_ms_())) paused = active_batch_;
    admissions_.push_back(paused);
    if (paused) SendWallClock();
  }

  void EndNestedAdmission() override {
    if (admissions_.empty()) return;
    std::shared_ptr<PtcBatchClock> paused = std::move(admissions_.back());
    admissions_.pop_back();
    if (!paused) return;
    paused->EndPause(now_ms_());
    SendWallClock();
  }

  // Upstream childDeadline.extendForTimeout, for the foreground bash child only. An explicit
  // timeout_ms is needed: a bash call without one runs on the program's remaining time.
  void ExtendNestedDeadline(const std::string& name, const json& arguments) override {
    if (active_batch_ == nullptr || name != "bash") return;
    if (!arguments.is_object() || !arguments.contains("timeout_ms") ||
        !arguments["timeout_ms"].is_number()) {
      return;
    }
    if (arguments.contains("run_in_background") && arguments["run_in_background"].is_boolean() &&
        arguments["run_in_background"].get<bool>()) {
      return;  // a background task outlives the program; it does not hold the program clock
    }
    const double requested = arguments["timeout_ms"].get<double>();
    if (!std::isfinite(requested) || requested <= 0) return;
    const auto timeout_ms = static_cast<std::int64_t>(
        std::min(requested, static_cast<double>(kBashMaxTimeoutMs)));
    if (active_batch_->ExtendForChildTimeout(now_ms_(), timeout_ms)) SendWallClock();
  }

  agent_core::ToolResult Execute(const json& arguments) override {
    const std::string code = ReadString(arguments, "code");
    const std::string description = ReadString(arguments, "description");
    if (code.empty()) return Failure("PTC_INVALID_ARGUMENT", "code must be a non-empty string.");
    if (description.empty() || description.size() > 1024) {
      return Failure("PTC_INVALID_ARGUMENT", "description must contain 1 to 1024 characters.");
    }
    if (!nested_executor_) {
      return Failure("PTC_UNAVAILABLE", "run_code is available only during an active turn.");
    }
    if (cancel_ != nullptr && cancel_->load()) {
      return Failure("cancelled", "PTC execution was cancelled.");
    }

#ifndef MCODE_PTC_WORKER_PATH
#define MCODE_PTC_WORKER_PATH "scripts/ptc/worker.mjs"
#endif
    const std::string node = EnvOr("MINIMAX_NODE", "node");
    const std::string script = EnvOr("MINIMAX_PTC_WORKER_SCRIPT", MCODE_PTC_WORKER_PATH);
    // The program runs on its reply's batch clock (upstream getClock): the first run_code of a
    // reply starts it, the others share it. The Turn deadline stays a hard cap on top of it.
    const std::int64_t now = now_ms_();
    std::optional<std::int64_t> turn_deadline;
    if (turn_deadline_ms_ != nullptr && turn_deadline_ms_->has_value()) {
      turn_deadline = **turn_deadline_ms_;
      if (*turn_deadline <= now) {
        return Failure("PTC_BATCH_EXPIRED", "PTC batch deadline has expired.");
      }
    }
    const std::shared_ptr<PtcBatchClock> batch = BatchFor(ResolveWallClock(arguments), now);
    std::int64_t wall_clock_ms = batch ? batch->DeadlineAtMs(now) - now : 0;
    if (turn_deadline) wall_clock_ms = std::min(wall_clock_ms, *turn_deadline - now);
    if (wall_clock_ms <= 0) {
      return Failure("PTC_BATCH_EXPIRED", "PTC batch deadline has expired.");
    }
    // Admission time that passed while this program ran moved the batch deadline but was never
    // program time; the final message subtracts it (upstream programWallClock).
    const std::int64_t program_started_ms = now;
    const std::int64_t paused_at_start_ms = batch->PausedMs(now);
    int host_to_node[2] = {-1, -1};
    int node_to_host[2] = {-1, -1};
    if (pipe(host_to_node) != 0 || pipe(node_to_host) != 0) {
      ClosePair(host_to_node);
      ClosePair(node_to_host);
      return Failure("PTC_WORKER_ERROR", "Unable to create the PTC worker pipes.");
    }
    FdPair wake;
    if (!wake.Open(/*close_on_exec=*/true)) {
      ClosePair(host_to_node);
      ClosePair(node_to_host);
      return Failure("PTC_WORKER_ERROR", "Unable to create the PTC wake pipe.");
    }

    const pid_t pid = fork();
    if (pid < 0) {
      ClosePair(host_to_node);
      ClosePair(node_to_host);
      return Failure("PTC_WORKER_ERROR", "Unable to start the PTC worker: " +
                                                std::string(std::strerror(errno)));
    }
    if (pid == 0) {
      setpgid(0, 0);
      dup2(host_to_node[0], STDIN_FILENO);
      dup2(node_to_host[1], STDOUT_FILENO);
      ClosePair(host_to_node);
      ClosePair(node_to_host);
      execlp(node.c_str(), node.c_str(), script.c_str(), static_cast<char*>(nullptr));
      _exit(127);
    }
    setpgid(pid, pid);
    close(host_to_node[0]);
    close(node_to_host[1]);

    json start{{"type", "start"},
               {"code", code},
               {"toolNames", child_tool_names_},
               {"directOnlyToolNames", direct_only_names_},
               {"limits", {{"maxHeapBytes", 64 * 1024 * 1024},
                            {"maxComputeMs", 1000},
                            {"maxWallClockMs", wall_clock_ms},
                            {"maxToolCalls", kMaxToolCalls}}}};
    // The Session's keys and their sizes, so `load` knows what to ask the host for, and the limits
    // the worker checks each `store` against. Absent without a store: no `store` or `load` global.
    if (store_) {
      json index = json::array();
      for (const PtcStoreIndexEntry& entry : store_->Index()) {
        index.push_back({{"key", entry.key}, {"bytes", entry.bytes}});
      }
      start["storeIndex"] = std::move(index);
      start["storeLimits"] = {{"maxKeyLength", kPtcStoreMaxKeyLength},
                              {"maxValueBytes", kPtcStoreMaxValueBytes},
                              {"maxKeys", kPtcStoreMaxKeys},
                              {"maxTotalBytes", kPtcStoreMaxTotalBytes}};
    }
    // The directories `import()` may read, canonical, and where a relative specifier from run_code
    // starts. The worker refuses a specifier outside them before asking the host for the file.
    json script_roots = json::array();
    for (const std::filesystem::path& root : script_roots_) {
      script_roots.push_back(CanonicalScriptRoot(root).string());
    }
    start["scriptRoots"] = std::move(script_roots);
    std::error_code workspace_error;
    const std::filesystem::path workspace = std::filesystem::absolute(workspace_, workspace_error);
    start["scriptWorkspace"] = workspace_error ? std::string() : workspace.string();
    // Declared after the wake pipe: the scheduler joins its threads before either closes.
    ChildCompletions completions(wake.read(), wake.write());
    SubcallScheduler scheduler(kMaxConcurrentToolCalls);
    WorkerInbox inbox(host_to_node[1]);
    inbox.Enqueue(start);
    if (!inbox.Flush()) {
      kill(-pid, SIGKILL);
      WaitFor(pid);
      close(host_to_node[1]);
      close(node_to_host[0]);
      return Failure("PTC_WORKER_ERROR", "Unable to initialize the PTC worker.");
    }

    std::string buffered;
    std::string console;
    std::size_t console_bytes = 0;
    bool console_truncated = false;
    int child_calls = 0;
    int outstanding = 0;  // accepted sub-calls whose completion has not been taken yet
    bool program_ended = false;
    bool cancel_requested = false;
    bool incomplete = false;
    json final_message;
    std::array<char, 8192> chunk{};
    // This program's store: its writes, keyed so a key written twice keeps the last value; the
    // counts the worker reported; and the writes the host refused.
    std::map<std::string, PtcStoreWrite> staged_writes;
    std::uint64_t store_loads = 0;
    std::uint64_t worker_rejected = 0;
    std::uint64_t host_rejected = 0;
    // The scripts this program imported successfully, in order (path and digest; the text is not kept).
    std::vector<PtcScriptImport> script_imports;
    // Retained facts of this program's children, in the order they settle, and the media they
    // attached (the outer result carries them beside its text).
    json facts = json::array();
    json outer_media = json::array();

    // Ends the program with `failure`: the worker is killed, queued sub-calls are dropped, and the
    // running ones finish on their own (their results are projected but no longer delivered).
    const auto end_program = [&](json failure) {
      if (!program_ended) {
        final_message = std::move(failure);
        program_ended = true;
        kill(-pid, SIGKILL);
      }
      outstanding -= static_cast<int>(scheduler.Drop());
    };
    // Sends what the pipe takes now; a worker that can no longer read has exited.
    const auto flush_inbox = [&]() -> bool {
      if (inbox.Flush()) return true;
      end_program(json{{"type", "failed"},
                       {"error", {{"code", "worker_exit"},
                                   {"message", "The PTC worker exited before returning a result."}}}});
      return false;
    };
    // Delivers a result to the worker while it still waits for one; the loop writes it out. Every
    // child answer leaves its facts first, also one delivered after the program ended.
    const auto answer = [&](const std::string& request_id, const json& child_result,
                            const ChildFactMeta& meta = ChildFactMeta{}) {
      RecordChildFacts(facts, meta, child_result);
      if (program_ended) return;
      std::string child_json = child_result.dump();
      if (child_json.size() > kMaxBridgeMessageBytes) {
        child_json = ErrorResult("PTC_RESULT_TOO_LARGE",
                                 "PTC child result exceeds the 16 MiB bridge limit.", request_id);
      }
      inbox.Enqueue({{"type", "tool_result"},
                     {"requestId", request_id},
                     {"resultJson", child_json}});
    };
    // Answers one blocked `load`: the worker is parked on shared memory the wrapper fills from this
    // reply, so the value (or its absence) must come back before the program runs on.
    const auto answer_store = [&](const std::string& request_id, const std::string& key) {
      if (program_ended) return;
      json reply{{"type", "store_answer"}, {"requestId", request_id}, {"found", false}};
      if (store_ && !key.empty()) {
        const std::optional<std::string> value = store_->Read(key);
        if (value) {
          reply["found"] = true;
          reply["valueJson"] = *value;
        }
      }
      inbox.Enqueue(reply);
    };
    // Answers one blocked import: the file is checked and read here (upstream loadPtcScript), and
    // its text, or the refusal the program will catch, goes back to the parked worker.
    const auto answer_script = [&](const std::string& request_id, const std::string& path) {
      if (program_ended) return;
      PtcScriptReadResult read = ReadPtcScript(path, script_roots_);
      json reply{{"type", "script_answer"}, {"requestId", request_id}, {"ok", read.ok}};
      if (read.ok) {
        PtcScriptImport record;
        record.path = read.script.path;
        record.sha256 = read.script.sha256;
        script_imports.push_back(std::move(record));
        reply["text"] = std::move(read.script.source);
      } else {
        reply["text"] = read.error;
      }
      inbox.Enqueue(reply);
    };
    // Read on every check, so a bash child that extended the batch clock moves the stop too.
    const auto batch_out_of_time = [&]() -> bool {
      const std::int64_t at = now_ms_();
      if (batch->DeadlineAtMs(at) <= at) return true;
      return turn_deadline && at >= *turn_deadline;
    };
    // Stops the program when the Turn is cancelled or a deadline has passed (true when stopped).
    const auto stop_if_due = [&]() -> bool {
      if (program_ended) return true;
      if (cancel_ != nullptr && cancel_->load()) {
        cancel_requested = true;
        // Best effort: the worker is killed right after, so a stop that cannot be written is moot.
        inbox.Enqueue({{"type", "stop"}, {"reason", "cancelled"}});
        inbox.Flush();
        end_program(json{{"type", "failed"},
                         {"error", {{"code", "cancelled"},
                                     {"message", "PTC execution was cancelled."}}}});
        return true;
      }
      if (batch_out_of_time()) {
        end_program(json{{"type", "failed"},
                         {"error", {{"code", "wall_clock_exceeded"},
                                     {"message", "PTC exceeded its wall-clock limit."}}}});
        return true;
      }
      return false;
    };
    // Starts one accepted sub-call: the child runs on a scheduler thread, its completion comes back.
    const auto dispatch = [&](const std::string& request_id, const std::string& name,
                              agent_core::NestedCall call) {
      if (call.settled) {
        answer(request_id, *call.settled, ChildFactMeta{name});
        return;
      }
      if (!call.execute) {
        answer(request_id, json::parse(ErrorResult("PTC_TOOL_EXECUTION_FAILED",
                                                   "Child tool execution failed.", request_id)));
        return;
      }
      ++outstanding;
      const agent_core::ToolExecutionMode mode = call.mode;
      scheduler.Submit(mode, [request_id, name, call = std::move(call), &completions, mode]() {
        ChildCompletions::Done done;
        done.request_id = request_id;
        done.name = name;
        done.tool_call_id = call.tool_call_id;
        done.mode = mode;
        try {
          done.result = call.execute();
        } catch (const std::exception& error) {
          done.result = {name, error.what(), true, false, "PTC_TOOL_EXECUTION_FAILED"};
        } catch (...) {
          done.result = {name, "Child tool execution failed.", true, false,
                         "PTC_TOOL_EXECUTION_FAILED"};
        }
        done.complete = std::move(call.complete);
        completions.Push(std::move(done));
      });
    };

    // While the loop runs, the nested calls of this program reach its clock and the worker's
    // wall-clock channel; the scope clears both however Execute returns.
    active_batch_ = batch;
    active_send_ = [&](const json& message) {
      if (!program_ended) inbox.Enqueue(message);
    };
    const ActiveProgramScope active_scope(*this);

    for (;;) {
      // Finished children, on the host thread: projection, hooks and events, then the worker's answer.
      for (ChildCompletions::Done& done : completions.Take()) {
        scheduler.Finished(done.mode);
        --outstanding;
        if (cancel_requested) continue;
        AppendMedia(outer_media, done.result.media);
        const json child_result =
            done.complete ? done.complete(done.result)
                          : json::parse(ErrorResult("PTC_TOOL_FAILED", done.result.text,
                                                    done.request_id));
        answer(done.request_id, child_result,
               ChildFactMeta{done.name, done.tool_call_id, done.result.output_truncated});
      }
      if (program_ended && outstanding == 0) break;

      if (program_ended) {
        pollfd wake_only{wake.read(), POLLIN, 0};
        poll(&wake_only, 1, 100);
        continue;
      }
      if (!flush_inbox()) continue;
      if (stop_if_due()) continue;

      // The stdin end is watched for POLLOUT only while messages wait for the pipe to drain.
      pollfd descriptors[3] = {{node_to_host[0], POLLIN | POLLHUP, 0},
                               {wake.read(), POLLIN, 0},
                               {inbox.HasPending() ? inbox.fd() : -1, POLLOUT, 0}};
      const int ready = poll(descriptors, 3, 100);
      if (ready < 0 && errno == EINTR) continue;
      if (ready < 0) {
        end_program(json{{"type", "failed"},
                         {"error", {{"code", "worker_error"},
                                     {"message", "Failed while waiting for the PTC worker."}}}});
        continue;
      }
      if (descriptors[2].revents != 0 && !flush_inbox()) continue;
      if (descriptors[0].revents == 0) continue;

      const ssize_t bytes = read(node_to_host[0], chunk.data(), chunk.size());
      if (bytes < 0 && errno == EINTR) continue;
      if (bytes <= 0) {
        end_program(json{{"type", "failed"},
                         {"error", {{"code", "worker_exit"},
                                     {"message", "The PTC worker exited before returning a result."}}}});
        continue;
      }
      buffered.append(chunk.data(), static_cast<std::size_t>(bytes));
      for (;;) {
        if (program_ended) break;
        const std::size_t newline = buffered.find('\n');
        if (newline == std::string::npos && buffered.size() <= kMaxBridgeMessageBytes) break;
        if (newline == std::string::npos || newline > kMaxBridgeMessageBytes) {
          end_program(json{{"type", "failed"},
                           {"error", {{"code", "PTC_BRIDGE_LIMIT_EXCEEDED"},
                                       {"message", "PTC worker message exceeds the bridge limit."}}}});
          break;
        }
        std::string line = buffered.substr(0, newline);
        buffered.erase(0, newline + 1);
        json event = json::parse(line, nullptr, false);
        if (!event.is_object()) continue;
        const std::string type = event.value("type", std::string());
        if (type == "ready") continue;
        if (type == "console") {
          const std::string text = event.value("text", std::string());
          const std::size_t remaining = kMaxConsoleBytes - console_bytes;
          const std::size_t take = std::min(remaining, text.size());
          console.append(text, 0, take);
          console_bytes += take;
          console_truncated = console_truncated || event.value("truncated", false) || take < text.size();
          continue;
        }
        if (type == "tool_call") {
          const std::string request_id = event.value("requestId", std::string());
          const std::string name = event.value("name", std::string());
          const std::string args_json = event.value("argsJson", std::string());
          if (stop_if_due()) break;
          if (++child_calls > kMaxToolCalls) {
            answer(request_id, json::parse(ErrorResult(
                                   "PTC_TOOL_CALL_LIMIT_EXCEEDED",
                                   "PTC refused this call after reaching the " +
                                       std::to_string(kMaxToolCalls) +
                                       "-call limit; it was not executed.",
                                   request_id)));
            continue;
          }
          if (args_json.size() > kMaxBridgeMessageBytes) {
            end_program(json{{"type", "failed"},
                             {"error", {{"code", "PTC_BRIDGE_LIMIT_EXCEEDED"},
                                         {"message", "PTC child arguments exceed the bridge limit."}}}});
            break;
          }
          if (std::find(child_tool_names_.begin(), child_tool_names_.end(), name) ==
              child_tool_names_.end()) {
            answer(request_id, json::parse(ErrorResult("PTC_TOOL_NOT_FOUND",
                                                       "Tool is not available to PTC: " + name,
                                                       request_id)));
            continue;
          }
          const json child_args = json::parse(args_json, nullptr, false);
          if (!child_args.is_object()) {
            answer(request_id, json::parse(ErrorResult("PTC_ARGUMENT_VALIDATION_FAILED",
                                                       "PTC tool arguments must be a JSON object.",
                                                       request_id)));
            continue;
          }
          agent_core::NestedCall call;
          try {
            call = nested_executor_(name, child_args);
          } catch (const std::exception& error) {
            answer(request_id,
                   json::parse(ErrorResult("PTC_TOOL_EXECUTION_FAILED", error.what(), request_id)));
            continue;
          } catch (...) {
            answer(request_id, json::parse(ErrorResult("PTC_TOOL_EXECUTION_FAILED",
                                                       "Child tool execution failed.", request_id)));
            continue;
          }
          dispatch(request_id, name, std::move(call));
          continue;
        }
        if (type == "script_load") {
          answer_script(ReadString(event, "requestId"), ReadString(event, "path"));
          continue;
        }
        if (type == "store_count") {
          // Absolute counts, sent as the worker's calls happen: the last message stands.
          store_loads = ReadCount(event, "loads");
          worker_rejected = ReadCount(event, "rejected");
          continue;
        }
        if (type == "store_load") {
          answer_store(ReadString(event, "requestId"), ReadString(event, "key"));
          continue;
        }
        if (type == "store_write") {
          if (!store_) continue;
          PtcStoreWrite write{ReadString(event, "key"), ReadString(event, "valueJson"),
                              std::nullopt};
          if (event.contains("desc") && event["desc"].is_string()) {
            write.desc = event["desc"].get<std::string>();
          }
          if (write.value_json.empty() || ValidatePtcStoreWrite(write).has_value()) {
            ++host_rejected;  // the worker checks the same rule first; this is the host's own
            continue;
          }
          if (!write.desc) {
            // A write without a desc keeps the one this program already gave the key.
            const auto previous = staged_writes.find(write.key);
            if (previous != staged_writes.end()) write.desc = previous->second.desc;
          }
          staged_writes[write.key] = std::move(write);
          continue;
        }
        if (type == "completed" || type == "failed") {
          final_message = std::move(event);
          if (type == "completed") {
            // Sub-calls the program did not await may still be running: the result says so.
            incomplete = outstanding > 0;
            program_ended = true;
          } else {
            end_program(final_message);
          }
          break;
        }
      }
    }

    if (final_message.is_null()) {
      final_message = {{"type", "failed"},
                       {"error", {{"code", "worker_error"},
                                   {"message", "The PTC worker failed without a result."}}}};
    }
    if (store_) {
      // Upstream commitStore: a program that returned or threw keeps its writes; one that was
      // stopped (cancel, wall clock, compute budget, a dead worker) discards them.
      const std::string final_type = final_message.value("type", std::string());
      const bool guest_error = final_type == "failed" && final_message.contains("error") &&
                               ReadString(final_message["error"], "code") == "guest_error";
      if (final_type == "completed" || guest_error) {
        std::vector<PtcStoreWrite> writes;
        for (auto& staged : staged_writes) writes.push_back(std::move(staged.second));
        const std::size_t count = writes.size();
        if (count > 0 && store_->Commit(writes).has_value()) host_rejected += count;
      }
      store_->AddCounts(store_loads, worker_rejected + host_rejected);
    }
    close(host_to_node[1]);
    close(node_to_host[0]);
    WaitFor(pid);

    std::string console_block;
    if (!console.empty() || console_truncated) {
      const std::string console_text =
          console.empty() || console.back() == '\n' ? console : console + "\n";
      const std::string truncation_note = console_truncated
          ? "[console output truncated: showing the first " + std::to_string(console_bytes) +
                " bytes]\n"
          : "";
      console_block = "<ptc_console>\n" + console_text + truncation_note + "</ptc_console>";
    }
    // The run's result: the PTC envelope (child call count and retained facts) and the media the
    // children attached. Only the worker-run paths get it; an early refusal has no program to report.
    const auto with_details = [&](agent_core::ToolResult result) {
      result.details = json{{"ptc", {{"version", 1},
                                     {"child_calls", child_calls},
                                     {"retained_facts", facts}}}};
      if (!outer_media.empty()) result.media = outer_media;
      return result;
    };
    // Upstream primaryResult: a completed program returns its JSON (truncatable); anything
    // else is one <ptc_error> line that must stay whole.
    if (final_message.value("type", std::string()) == "completed") {
      const bool has_value = final_message.contains("valueJson");
      const std::string body =
          has_value ? final_message.value("valueJson", std::string()) : "No return value.";
      // Upstream result.incomplete: the header names the sub-calls the program did not await.
      const std::string header =
          incomplete ? "<ptc_error code=\"PTC_INCOMPLETE\">run_code returned before every child "
                       "call settled. Do not assume incomplete child operations succeeded.</ptc_error>"
                     : std::string();
      const OuterText outer = BuildOuterText(
          JoinPresent({DroppedUndefinedNote(final_message), ScriptImportsBlock(script_imports)}),
          console_block, header, body, has_value, write_artifact_);
      if (outer.incomplete) {
        facts.push_back({{"kind", "delivery_incomplete"}, {"reason", "outer_limit"}});
      }
      const bool is_error = incomplete || outer.incomplete;
      return with_details({definition_.name, outer.text, is_error, false,
                           incomplete ? std::string("PTC_INCOMPLETE") : std::string()});
    }
    const json error = final_message.value("error", json::object());
    const std::string failure_code = error.value("code", "worker_error");
    // What the program was allowed: the batch deadline it finally had, less the admission time
    // that passed while it ran (upstream programWallClock), never less than it started with.
    const std::int64_t finished = now_ms_();
    const std::int64_t admission_wait_ms =
        std::max<std::int64_t>(0, batch->PausedMs(finished) - paused_at_start_ms);
    const std::int64_t allowed_ms = std::max(
        wall_clock_ms, batch->DeadlineAtMs(finished) - program_started_ms - admission_wait_ms);
    const std::string message = failure_code == "wall_clock_exceeded"
                                    ? WallClockMessage(allowed_ms)
                                    : error.value("message", "PTC execution failed.");
    const std::string body =
        "<ptc_error code=\"" + failure_code + "\">" + message + "</ptc_error>";
    const OuterText outer = BuildOuterText(ScriptImportsBlock(script_imports), console_block, "",
                                           body, false, nullptr);
    if (outer.incomplete) {
      facts.push_back({{"kind", "delivery_incomplete"}, {"reason", "outer_limit"}});
    }
    return with_details({definition_.name, outer.text, true, false, failure_code});
  }

 private:
  // The run_code description: the child catalog and its SDK block, then the execution notes.
  std::string BuildDescription() const {
    std::ostringstream description;
    description << "Run an asynchronous JavaScript function body in an isolated QuickJS-WASM "
                   "worker. Call available tools with await tools.<name>(args).\n\n"
                   "Available child tools: ";
    for (std::size_t i = 0; i < child_tool_names_.size(); ++i) {
      if (i != 0) description << ", ";
      description << child_tool_names_[i];
    }
    description << ".\n";
    std::vector<PtcSdkTool> sdk_tools;
    for (const std::string& name : child_tool_names_) {
      const auto found = child_schemas_.find(name);
      if (found != child_schemas_.end()) sdk_tools.push_back(found->second);
    }
    if (!sdk_tools.empty()) {
      description << RenderPtcToolSdk(sdk_tools) << "\n";
    }
    description << "Use console.log/info/warn/error/debug to report text. The program has no "
                   "filesystem, process, network, require, fetch, or timer APIs. It returns JSON "
                   "data; undefined returns no value. JavaScript source length is not capped. "
                   "Execution limits: 64 MiB heap, 1,000 ms guest compute, 120,000 ms default "
                   "wall clock (maximum 3,600,000 ms), and 100 child calls.";
    if (store_) description << " " << kStoreHint;
    if (!script_roots_.empty()) {
      description << " await import(path) loads a .js or .mjs file from an allowed script "
                     "directory; each import is recorded in the result.";
    }
    return description.str();
  }

  // Clears the active program's clock, channel and admissions when its Execute returns.
  struct ActiveProgramScope {
    explicit ActiveProgramScope(RunCodeTool& tool) : tool_(tool) {}
    ~ActiveProgramScope() {
      tool_.active_batch_.reset();
      tool_.active_send_ = nullptr;
      tool_.admissions_.clear();
    }
    ActiveProgramScope(const ActiveProgramScope&) = delete;
    ActiveProgramScope& operator=(const ActiveProgramScope&) = delete;
    RunCodeTool& tool_;
  };

  // The batch this run_code call joins. A reply's first call starts it with its wall clock; a later
  // call raises that wall clock to the larger one and keeps the start. nullptr: the batch has
  // already expired, and a larger timeout_ms does not revive it.
  std::shared_ptr<PtcBatchClock> BatchFor(std::int64_t wall_clock_ms, std::int64_t now) {
    if (reply_key_ == 0) return std::make_shared<PtcBatchClock>(now, wall_clock_ms);
    if (batch_ != nullptr && batch_key_ == reply_key_) {
      if (batch_->DeadlineAtMs(now) <= now) return nullptr;
      batch_->Raise(wall_clock_ms);
      return batch_;
    }
    batch_ = std::make_shared<PtcBatchClock>(now, wall_clock_ms);
    batch_key_ = reply_key_;
    return batch_;
  }

  // Tells the worker the program's clock: the time left, or that an admission holds it still. The
  // worker's own timer is re-armed from it, so the guest stops at the same moment as the host.
  void SendWallClock() {
    if (active_batch_ == nullptr || !active_send_) return;
    const std::int64_t now = now_ms_();
    if (active_batch_->Paused()) {
      active_send_({{"type", "wall_clock"}, {"paused", true}});
      return;
    }
    const std::int64_t remaining_ms =
        std::max<std::int64_t>(0, active_batch_->DeadlineAtMs(now) - now);
    active_send_({{"type", "wall_clock"}, {"remainingMs", remaining_ms}});
  }

  static void ClosePair(int (&fds)[2]) {
    for (int& fd : fds) {
      if (fd >= 0) {
        close(fd);
        fd = -1;
      }
    }
  }

  static void WaitFor(pid_t pid) {
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
      const pid_t result = waitpid(pid, &status, WNOHANG);
      if (result == pid || (result < 0 && errno == ECHILD)) return;
      if (result < 0 && errno != EINTR) return;
      if (std::chrono::steady_clock::now() >= deadline) break;
      poll(nullptr, 0, 10);
    }
    kill(-pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
  }

  // Upstream failedRunCode: an early refusal is the same single <ptc_error> line.
  agent_core::ToolResult Failure(const std::string& code, const std::string& text) const {
    return {definition_.name, "<ptc_error code=\"" + code + "\">" + text + "</ptc_error>", true,
            false, code};
  }

  std::filesystem::path workspace_;
  std::vector<std::string> child_tool_names_;
  // The listed children's definitions, by name, for the SDK block of the description.
  std::map<std::string, PtcSdkTool> child_schemas_;
  std::vector<std::string> direct_only_names_;
  const std::atomic<bool>* cancel_ = nullptr;
  const std::optional<std::int64_t>* turn_deadline_ms_ = nullptr;
  ReturnArtifactWriter write_artifact_;
  PtcStoreHandle store_;  // the Session's values; nullptr when the program has no store
  std::vector<std::filesystem::path> script_roots_;  // what `import()` may read
  agent_core::NestedToolExecutor nested_executor_;
  agent_core::ToolDefinition definition_;
  PtcClockMs now_ms_;
  std::uint64_t reply_key_ = 0;  // the assistant reply the next call belongs to; 0 for none
  std::uint64_t batch_key_ = 0;  // the reply batch_ was started for
  std::shared_ptr<PtcBatchClock> batch_;         // shared by the run_code calls of one reply
  std::shared_ptr<PtcBatchClock> active_batch_;  // the clock of the program running now
  std::function<void(const json&)> active_send_;  // writes to the running worker, or nothing
  // One entry per open admission: the batch it paused, or nullptr when it paused nothing.
  std::vector<std::shared_ptr<PtcBatchClock>> admissions_;
};

}  // namespace

bool IsPtcDirectOnlyToolName(const std::string& name) { return IsDirectOnlyTool(name); }

void HideChildToolsForPtc(agent_core::ToolRegistry& tools) {
  for (agent_core::Tool* tool : tools.All()) {
    const std::string& name = tool->Definition().name;
    if (name == "run_code" || IsDirectOnlyTool(name)) continue;
    tools.SetModelVisibility(name, false);
  }
}

std::unique_ptr<agent_core::Tool> MakeRunCodeTool(
    std::filesystem::path workspace, std::vector<std::string> child_tool_names,
    const std::atomic<bool>* cancel, const std::optional<std::int64_t>* turn_deadline_ms,
    ReturnArtifactWriter write_artifact, PtcClockMs now_ms, PtcStoreHandle store,
    std::vector<std::filesystem::path> script_roots) {
  return std::make_unique<RunCodeTool>(std::move(workspace), std::move(child_tool_names), cancel,
                                       turn_deadline_ms, std::move(write_artifact),
                                       std::move(now_ms), std::move(store),
                                       std::move(script_roots));
}

void SetRunCodeChildSchemas(agent_core::Tool& run_code,
                            const std::vector<agent_core::ToolDefinition>& children) {
  if (auto* tool = dynamic_cast<RunCodeTool*>(&run_code)) tool->SetChildSchemas(children);
}

}  // namespace mcode::agent_tools
