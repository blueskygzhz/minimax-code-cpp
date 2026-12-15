#pragma once

// One conversation with the CLI. Mirrors packages/code-sdk/src/thread.ts: a
// Thread spawns `mcode exec` per Turn, streams `ThreadEvent`s and merges
// `item.*` events into Items.

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "code-sdk/types.h"

namespace mcode::sdk {

struct ThreadConfig {
  // Returns the verified CLI path; called before each Turn (see MCode).
  std::function<std::string()> resolve_bin;
  std::string data_dir;                   // MINIMAX_DATA_DIR
  std::string config_path;                // --config
  Environment env;                        // unset inherits; a map replaces, including empty
  ThreadOptions options;
  std::string session_id;                 // empty creates a Session
};

using EventHandler = std::function<void(const nlohmann::json&)>;

class Thread {
 public:
  Thread(ThreadConfig config);

  const std::string& session_id() const { return session_id_; }
  const ThreadOptions& options() const { return config_.options; }

  // Runs one Turn, streaming every event to `on_event`. Throws sdk::Error for
  // invocation, Run, abort and protocol failures.
  Turn Run(const std::string& prompt, const RunOptions& run = {},
           const EventHandler& on_event = nullptr);

  // Runs one Turn with a cancellation flag. When `abort` is set the CLI gets SIGTERM (its graceful
  // cancel, so it can still report status cancelled) and is SIGKILLed after the cancel grace.
  Turn RunWithAbort(const std::string& prompt, const RunOptions& run,
                    const EventHandler& on_event, const std::atomic<bool>* abort);

  std::vector<ThreadItem> Items() const { return items_; }

 private:
  ThreadConfig config_;
  std::string session_id_;
  std::vector<ThreadItem> items_;
  std::shared_ptr<std::atomic<bool>> busy_ = std::make_shared<std::atomic<bool>>(false);
};

}  // namespace mcode::sdk
