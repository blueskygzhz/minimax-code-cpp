#include "agent-tools/ptc_tool.h"

#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <sstream>

namespace mcode::agent_tools {
namespace {

using json = nlohmann::json;
constexpr std::size_t kMaxBridgeMessageBytes = 16 * 1024 * 1024;
constexpr std::size_t kMaxConsoleBytes = 16 * 1024;
constexpr std::size_t kMaxOuterResultBytes = 64 * 1024;
constexpr int kMaxToolCalls = 100;
constexpr std::int64_t kDefaultWallClockMs = 120000;
constexpr std::int64_t kMaxWallClockMs = 3600000;
constexpr std::array<const char*, 20> kDirectOnlyToolNames = {
    "ask_user", "send_to_user", "working_state", "request_feature_enable",
    "request_plugin", "EnterPlanMode", "ExitPlanMode", "create_goal", "get_goal",
    "update_goal", "skill", "tool_search", "website_deploy", "task", "task_append",
    "code_review", "advisor", "run_code", "wrap_up", "mavis"};

bool IsDirectOnlyTool(const std::string& name) {
  return std::find(kDirectOnlyToolNames.begin(), kDirectOnlyToolNames.end(), name) !=
         kDirectOnlyToolNames.end();
}

std::string EnvOr(const char* name, const char* fallback) {
  const char* value = std::getenv(name);
  return value != nullptr && *value != '\0' ? value : fallback;
}

bool WriteAll(int fd, const std::string& value) {
  std::size_t offset = 0;
  while (offset < value.size()) {
    const ssize_t written = write(fd, value.data() + offset, value.size() - offset);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) return false;
    offset += static_cast<std::size_t>(written);
  }
  return true;
}

bool SendMessage(int fd, const json& value) {
  return WriteAll(fd, value.dump() + "\n");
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

// Cuts at a UTF-8 boundary, so the kept prefix is always valid text.
std::string TruncateUtf8(const std::string& text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) return text;
  std::size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
  return text.substr(0, cut);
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

// Upstream ptcReturnTruncationNotice with no artifact: the host keeps the value's head.
std::string ReturnTruncationNotice(std::size_t shown_bytes, std::size_t total_bytes) {
  return "[run_code result truncated: showing " + std::to_string(shown_bytes) + " of " +
         std::to_string(total_bytes) +
         " bytes. Return a smaller value or aggregate inside the code.]";
}

// Upstream incompleteOuterText: the mandatory notes stay, the program return is not delivered.
std::string IncompleteOuterText(const std::string& notes) {
  const std::string marker =
      "\n<ptc_error code=\"PTC_DELIVERY_INCOMPLETE\">PTC output exceeded the outer result limit. "
      "Mandatory feedback or the program return was not delivered in full.</ptc_error>";
  return TruncateUtf8(notes, kMaxOuterResultBytes - marker.size()) + marker;
}

// Upstream buildOuterText: notes, console and the primary body share the 64 KiB outer limit.
std::string FitOuterText(const std::string& notes, const std::string& console,
                         const std::string& body, bool truncatable) {
  const std::string leading = JoinPresent({notes, console});
  const std::string text = JoinPresent({leading, body});
  if (text.size() <= kMaxOuterResultBytes) return text;
  if (!truncatable) return IncompleteOuterText(notes);
  const std::string before = leading.empty() ? "" : leading + "\n";
  const std::size_t total = body.size();
  const std::size_t reserved = before.size() + 1 + ReturnTruncationNotice(total, total).size();
  if (reserved > kMaxOuterResultBytes) return IncompleteOuterText(notes);
  const std::string shown = TruncateUtf8(body, kMaxOuterResultBytes - reserved);
  return before + shown + "\n" + ReturnTruncationNotice(shown.size(), total);
}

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

class RunCodeTool final : public agent_core::Tool, public agent_core::NestedTool {
 public:
  RunCodeTool(std::filesystem::path workspace, std::vector<std::string> child_tool_names,
              const std::atomic<bool>* cancel,
              const std::optional<std::int64_t>* turn_deadline_ms)
      : workspace_(std::move(workspace)),
        child_tool_names_(std::move(child_tool_names)),
        cancel_(cancel),
        turn_deadline_ms_(turn_deadline_ms) {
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
    std::ostringstream description;
    description << "Run an asynchronous JavaScript function body in an isolated QuickJS-WASM "
                   "worker. Call available tools with await tools.<name>(args).\n\n"
                   "Available child tools: ";
    for (std::size_t i = 0; i < child_tool_names_.size(); ++i) {
      if (i != 0) description << ", ";
      description << child_tool_names_[i];
    }
    description << ".\nUse console.log/info/warn/error/debug to report text. The program has no "
                   "filesystem, process, network, require, fetch, or timer APIs. It returns JSON "
                   "data; undefined returns no value. JavaScript source length is not capped. "
                   "Execution limits: 64 MiB heap, 1,000 ms guest compute, 120,000 ms default "
                   "wall clock (maximum 3,600,000 ms), and 100 child calls.";
    definition_.description = description.str();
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

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  void SetNestedToolExecutor(agent_core::NestedToolExecutor executor) override {
    if (!executor) {
      nested_executor_ = {};
      return;
    }
    nested_executor_ = [this, executor = std::move(executor)](
                           const std::string& name, const json& arguments) {
      if (std::find(child_tool_names_.begin(), child_tool_names_.end(), name) ==
          child_tool_names_.end()) {
        return json::parse(ErrorResult("PTC_TOOL_NOT_FOUND",
                                       "Tool is not available to PTC: " + name, ""));
      }
      return executor(name, arguments);
    };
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
    std::int64_t wall_clock_ms = ResolveWallClock(arguments);
    std::optional<std::chrono::steady_clock::time_point> turn_deadline;
    if (turn_deadline_ms_ != nullptr && turn_deadline_ms_->has_value()) {
      const std::int64_t epoch_deadline_ms = **turn_deadline_ms_;
      const std::int64_t now_epoch_ms = NowEpochMillis();
      if (epoch_deadline_ms <= now_epoch_ms) {
        return Failure("PTC_BATCH_EXPIRED", "PTC batch deadline has expired.");
      }
      const std::int64_t remaining_ms = epoch_deadline_ms - now_epoch_ms;
      wall_clock_ms = std::min(wall_clock_ms, remaining_ms);
      if (remaining_ms <= wall_clock_ms + 5000) {
        turn_deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(remaining_ms);
      }
    }
    int host_to_node[2] = {-1, -1};
    int node_to_host[2] = {-1, -1};
    if (pipe(host_to_node) != 0 || pipe(node_to_host) != 0) {
      ClosePair(host_to_node);
      ClosePair(node_to_host);
      return Failure("PTC_WORKER_ERROR", "Unable to create the PTC worker pipes.");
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

    const json start{{"type", "start"},
                     {"code", code},
                     {"toolNames", child_tool_names_},
                     {"directOnlyToolNames", direct_only_names_},
                     {"limits", {{"maxHeapBytes", 64 * 1024 * 1024},
                                  {"maxComputeMs", 1000},
                                  {"maxWallClockMs", wall_clock_ms},
                                  {"maxToolCalls", kMaxToolCalls}}}};
    if (!SendMessage(host_to_node[1], start)) {
      kill(-pid, SIGKILL);
      WaitFor(pid);
      close(host_to_node[1]);
      close(node_to_host[0]);
      return Failure("PTC_WORKER_ERROR", "Unable to initialize the PTC worker.");
    }

    const auto program_deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(wall_clock_ms);
    auto deadline = program_deadline + std::chrono::seconds(5);
    if (turn_deadline && *turn_deadline < deadline) deadline = *turn_deadline;
    std::string buffered;
    std::string console;
    std::size_t console_bytes = 0;
    bool console_truncated = false;
    int child_calls = 0;
    json final_message;
    bool has_final_message = false;
    std::array<char, 8192> chunk{};
    while (!has_final_message) {
      if (cancel_ != nullptr && cancel_->load()) {
        SendMessage(host_to_node[1], {{"type", "stop"}, {"reason", "cancelled"}});
        kill(-pid, SIGKILL);
        final_message = {{"type", "failed"},
                         {"error", {{"code", "cancelled"},
                                     {"message", "PTC execution was cancelled."}}}};
        has_final_message = true;
        break;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        kill(-pid, SIGKILL);
        final_message = {{"type", "failed"},
                         {"error", {{"code", "wall_clock_exceeded"},
                                     {"message", "PTC stopped: wall_clock_exceeded."}}}};
        has_final_message = true;
        break;
      }
      pollfd descriptor{node_to_host[0], POLLIN | POLLHUP, 0};
      const int ready = poll(&descriptor, 1, 100);
      if (ready < 0 && errno == EINTR) continue;
      if (ready < 0) {
        kill(-pid, SIGKILL);
        final_message = {{"type", "failed"},
                         {"error", {{"code", "worker_error"},
                                     {"message", "Failed while waiting for the PTC worker."}}}};
        has_final_message = true;
        break;
      }
      if (ready == 0) continue;
      const ssize_t bytes = read(node_to_host[0], chunk.data(), chunk.size());
      if (bytes < 0 && errno == EINTR) continue;
      if (bytes <= 0) {
        final_message = {{"type", "failed"},
                         {"error", {{"code", "worker_exit"},
                                     {"message", "The PTC worker exited before returning a result."}}}};
        has_final_message = true;
        break;
      }
      buffered.append(chunk.data(), static_cast<std::size_t>(bytes));
      for (;;) {
        const std::size_t newline = buffered.find('\n');
        if (newline == std::string::npos && buffered.size() <= kMaxBridgeMessageBytes) break;
        if (newline == std::string::npos || newline > kMaxBridgeMessageBytes) {
          kill(-pid, SIGKILL);
          final_message = {{"type", "failed"},
                           {"error", {{"code", "PTC_BRIDGE_LIMIT_EXCEEDED"},
                                       {"message", "PTC worker message exceeds the bridge limit."}}}};
          has_final_message = true;
          break;
        }
        std::string line = buffered.substr(0, newline);
        buffered.erase(0, newline + 1);
        json event = json::parse(line, nullptr, false);
        if (!event.is_object()) continue;
        const std::string type = event.value("type", std::string());
        if (type == "ready") {
          continue;
        }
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
          if (cancel_ != nullptr && cancel_->load()) {
            kill(-pid, SIGKILL);
            final_message = {{"type", "failed"},
                             {"error", {{"code", "cancelled"},
                                         {"message", "PTC execution was cancelled."}}}};
            has_final_message = true;
            break;
          }
          const auto before_child = std::chrono::steady_clock::now();
          if (before_child >= program_deadline ||
              (turn_deadline && before_child >= *turn_deadline)) {
            kill(-pid, SIGKILL);
            final_message = {{"type", "failed"},
                             {"error", {{"code", "wall_clock_exceeded"},
                                         {"message", "PTC stopped: wall_clock_exceeded."}}}};
            has_final_message = true;
            break;
          }
          json child_result;
          if (++child_calls > kMaxToolCalls) {
            child_result = json::parse(ErrorResult(
                "PTC_TOOL_CALL_LIMIT_EXCEEDED",
                "PTC refused this call after reaching the " + std::to_string(kMaxToolCalls) +
                    "-call limit; it was not executed.",
                request_id));
          } else if (args_json.size() > kMaxBridgeMessageBytes) {
            kill(-pid, SIGKILL);
            final_message = {{"type", "failed"},
                             {"error", {{"code", "PTC_BRIDGE_LIMIT_EXCEEDED"},
                                         {"message", "PTC child arguments exceed the bridge limit."}}}};
            has_final_message = true;
            break;
          } else if (std::find(child_tool_names_.begin(), child_tool_names_.end(), name) ==
                     child_tool_names_.end()) {
            child_result = json::parse(ErrorResult("PTC_TOOL_NOT_FOUND",
                                                    "Tool is not available to PTC: " + name,
                                                    request_id));
          } else {
            const json child_args = json::parse(args_json, nullptr, false);
            if (!child_args.is_object()) {
              child_result = json::parse(ErrorResult("PTC_ARGUMENT_VALIDATION_FAILED",
                                                      "PTC tool arguments must be a JSON object.",
                                                      request_id));
            } else {
              try {
                child_result = nested_executor_(name, child_args);
              } catch (const std::exception& error) {
                child_result = json::parse(ErrorResult("PTC_TOOL_EXECUTION_FAILED", error.what(),
                                                        request_id));
              } catch (...) {
                child_result = json::parse(ErrorResult("PTC_TOOL_EXECUTION_FAILED",
                                                        "Child tool execution failed.", request_id));
              }
            }
          }
          if (cancel_ != nullptr && cancel_->load()) {
            kill(-pid, SIGKILL);
            final_message = {{"type", "failed"},
                             {"error", {{"code", "cancelled"},
                                         {"message", "PTC execution was cancelled."}}}};
            has_final_message = true;
            break;
          }
          const auto after_child = std::chrono::steady_clock::now();
          if (after_child >= program_deadline || (turn_deadline && after_child >= *turn_deadline)) {
            kill(-pid, SIGKILL);
            final_message = {{"type", "failed"},
                             {"error", {{"code", "wall_clock_exceeded"},
                                         {"message", "PTC stopped: wall_clock_exceeded."}}}};
            has_final_message = true;
            break;
          }
          std::string child_json = child_result.dump();
          if (child_json.size() > kMaxBridgeMessageBytes) {
            child_json = ErrorResult("PTC_RESULT_TOO_LARGE",
                                     "PTC child result exceeds the 16 MiB bridge limit.",
                                     request_id);
          }
          if (!SendMessage(host_to_node[1], {{"type", "tool_result"},
                                             {"requestId", request_id},
                                             {"resultJson", child_json}})) {
            kill(-pid, SIGKILL);
            final_message = {{"type", "failed"},
                             {"error", {{"code", "worker_error"},
                                         {"message", "Unable to return a PTC child result."}}}};
            has_final_message = true;
            break;
          }
          continue;
        }
        if (type == "completed" || type == "failed") {
          final_message = std::move(event);
          has_final_message = true;
          break;
        }
      }
    }

    if (!has_final_message) {
      final_message = {{"type", "failed"},
                       {"error", {{"code", "worker_error"},
                                   {"message", "The PTC worker failed without a result."}}}};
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
    // Upstream primaryResult: a completed program returns its JSON (truncatable); anything
    // else is one <ptc_error> line that must stay whole.
    if (final_message.value("type", std::string()) == "completed") {
      const bool has_value = final_message.contains("valueJson");
      const std::string body =
          has_value ? final_message.value("valueJson", std::string()) : "No return value.";
      return {definition_.name,
              FitOuterText(DroppedUndefinedNote(final_message), console_block, body, has_value),
              false, false, {}};
    }
    const json error = final_message.value("error", json::object());
    const std::string failure_code = error.value("code", "worker_error");
    const std::string message = failure_code == "wall_clock_exceeded"
                                    ? WallClockMessage(wall_clock_ms)
                                    : error.value("message", "PTC execution failed.");
    const std::string body =
        "<ptc_error code=\"" + failure_code + "\">" + message + "</ptc_error>";
    return {definition_.name, FitOuterText("", console_block, body, false), true, false,
            failure_code};
  }

 private:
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
  std::vector<std::string> direct_only_names_;
  const std::atomic<bool>* cancel_ = nullptr;
  const std::optional<std::int64_t>* turn_deadline_ms_ = nullptr;
  agent_core::NestedToolExecutor nested_executor_;
  agent_core::ToolDefinition definition_;
};

}  // namespace

std::unique_ptr<agent_core::Tool> MakeRunCodeTool(
    std::filesystem::path workspace, std::vector<std::string> child_tool_names,
    const std::atomic<bool>* cancel,
    const std::optional<std::int64_t>* turn_deadline_ms) {
  return std::make_unique<RunCodeTool>(std::move(workspace), std::move(child_tool_names), cancel,
                                       turn_deadline_ms);
}

}  // namespace mcode::agent_tools
