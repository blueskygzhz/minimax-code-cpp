#pragma once

// Runs one prompt against a configured external ACP agent over stdio (src/acp/client):
// spawn, initialize, session/new, session/prompt, and the streamed agent_message_chunk text.
// Modeled after agent-modules/subagent: the host projects the `acp` tool from this runtime,
// the tool starts a call and waits for it, and the Turn's cancel flag stops the call.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mcode::agent_modules::acp_tool {

// One ACP agent the tool can prompt (config.yaml `acpAgents`).
struct AcpAgent {
  std::string name;
  std::vector<std::string> argv;  // command followed by its arguments
  std::string cwd;                // empty uses the parent Turn's workspace
};

enum class AcpCallStatus { kQueued, kRunning, kCompleted, kFailed, kStopped };

struct AcpCallOutcome {
  AcpCallStatus status = AcpCallStatus::kFailed;
  std::string final_text;
  std::string session_id;
  std::string error_code;
  std::string error_message;
};

class AcpRuntime {
 public:
  explicit AcpRuntime(std::vector<AcpAgent> agents);
  // Stops and joins running calls.
  ~AcpRuntime();

  AcpRuntime(const AcpRuntime&) = delete;
  AcpRuntime& operator=(const AcpRuntime&) = delete;

  const std::vector<AcpAgent>& agents() const { return agents_; }

  // Starts one prompt in the background and returns the call id. `cwd` is the parent Turn's
  // workspace, used when the agent has no configured cwd. Returns empty with `error` (and
  // `error_code`) set when the agent is unknown or cannot be launched.
  std::string Start(const std::string& agent_name, const std::string& prompt, const std::string& cwd,
                    std::string& error, std::string* error_code = nullptr);

  // Waits until the call settles; true once it is done.
  bool WaitFor(const std::string& call_id, std::int64_t timeout_ms) const;

  // Asks the call to stop: session/cancel, then closes the connection when it does not settle.
  void Cancel(const std::string& call_id);

  std::optional<AcpCallOutcome> OutcomeOf(const std::string& call_id) const;

 private:
  struct Record;
  class Handler;

  std::shared_ptr<Record> RecordOf(const std::string& call_id) const;
  void RunCall(const std::shared_ptr<Record>& record, AcpAgent agent);

  std::vector<AcpAgent> agents_;
  mutable std::mutex mutex_;
  std::map<std::string, std::shared_ptr<Record>> calls_;
};

}  // namespace mcode::agent_modules::acp_tool
