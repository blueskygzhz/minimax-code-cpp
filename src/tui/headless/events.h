#pragma once

// Versioned JSONL event stream for `--output-format stream-json`. Mirrors the
// ExecEvent contract of packages/tui/src/headless/events.ts.

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

#include "protocol/local.h"

namespace mcode::tui {

class ExecEventProjector {
 public:
  ExecEventProjector(protocol::RunIds ids, bool resumed);

  nlohmann::json EnsureStarted();

  nlohmann::json ItemDelta(const std::string& item_id, const std::string& item_type,
                           const std::string& delta, bool reasoning);
  nlohmann::json ItemCompleted(const std::string& item_id, const std::string& item_type,
                               const std::string& content);
  nlohmann::json ToolCallStarted(const std::string& item_id, const std::string& tool_name,
                                 const nlohmann::json& arguments);
  nlohmann::json ToolCallCompleted(const std::string& item_id, const std::string& tool_name,
                                   const std::string& output, bool is_error);

  // Emits turn.completed/turn.failed followed by exec.completed.
  nlohmann::json Complete(const nlohmann::json& result);

  bool completed() const { return completed_; }

 private:
  nlohmann::json Event(const std::string& type, nlohmann::json fields);

  protocol::RunIds ids_;
  bool resumed_ = false;
  bool started_ = false;
  bool completed_ = false;
  std::uint64_t sequence_ = 0;
};

}  // namespace mcode::tui
