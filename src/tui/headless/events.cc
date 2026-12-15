#include "tui/headless/events.h"

#include "agent-runtime/types.h"

namespace mcode::tui {

ExecEventProjector::ExecEventProjector(protocol::RunIds ids, bool resumed)
    : ids_(std::move(ids)), resumed_(resumed) {}

nlohmann::json ExecEventProjector::Event(const std::string& type, nlohmann::json fields) {
  nlohmann::json event = {{"schemaVersion", 1},
                          {"sequence", ++sequence_},
                          {"timestampMs", agent_runtime::NowMillis()},
                          {"runId", ids_.run_id},
                          {"sessionId", ids_.session_id},
                          {"turnId", ids_.turn_id},
                          {"type", type}};
  for (auto it = fields.begin(); it != fields.end(); ++it) event[it.key()] = it.value();
  return event;
}

nlohmann::json ExecEventProjector::EnsureStarted() {
  if (started_) return nlohmann::json::array();
  started_ = true;
  return nlohmann::json::array({Event("exec.started", nlohmann::json::object()),
                                Event(resumed_ ? "session.resumed" : "session.started",
                                      nlohmann::json::object()),
                                Event("turn.started", nlohmann::json::object())});
}

nlohmann::json ExecEventProjector::ItemDelta(const std::string& item_id,
                                             const std::string& item_type,
                                             const std::string& delta, bool reasoning) {
  nlohmann::json item = {{"id", item_id}, {"type", item_type}, {"contentDelta", delta}};
  if (reasoning) item["type"] = "reasoning";
  return Event("item.updated", {{"item", item}});
}

nlohmann::json ExecEventProjector::ItemCompleted(const std::string& item_id,
                                                 const std::string& item_type,
                                                 const std::string& content) {
  nlohmann::json item = {{"id", item_id}, {"type", item_type}, {"content", content}};
  return Event("item.completed", {{"item", item}});
}

nlohmann::json ExecEventProjector::ToolCallStarted(const std::string& item_id,
                                                   const std::string& tool_name,
                                                   const nlohmann::json& arguments) {
  nlohmann::json item = {{"id", item_id},
                         {"type", "tool_call"},
                         {"toolCall", {{"name", tool_name}, {"arguments", arguments}}}};
  return Event("item.started", {{"item", item}});
}

nlohmann::json ExecEventProjector::ToolCallCompleted(const std::string& item_id,
                                                     const std::string& tool_name,
                                                     const std::string& output,
                                                     bool is_error) {
  nlohmann::json item = {{"id", item_id},
                         {"type", "tool_call"},
                         {"content", output},
                         {"toolCall", {{"name", tool_name}, {"isError", is_error}}}};
  return Event("item.completed", {{"item", item}});
}

nlohmann::json ExecEventProjector::Complete(const nlohmann::json& result) {
  if (completed_) return nlohmann::json::array();
  completed_ = true;
  const std::string status = result.value("status", std::string("failed"));
  nlohmann::json events = nlohmann::json::array();
  if (status == "succeeded") {
    nlohmann::json fields = {{"type", "turn.completed"},
                             {"durationMs", result.value("durationMs", std::int64_t{0})}};
    if (result.contains("model")) fields["model"] = result["model"];
    if (result.contains("usage")) fields["usage"] = result["usage"];
    if (result.contains("usageSource")) fields["usageSource"] = result["usageSource"];
    nlohmann::json event = Event("turn.completed", nlohmann::json::object());
    event["type"] = "turn.completed";
    for (auto it = fields.begin(); it != fields.end(); ++it) event[it.key()] = it.value();
    events.push_back(event);
  } else {
    nlohmann::json event = Event("turn.failed", nlohmann::json::object());
    event["type"] = "turn.failed";
    event["status"] = status;
    if (result.contains("error")) event["error"] = result["error"];
    event["durationMs"] = result.value("durationMs", std::int64_t{0});
    events.push_back(event);
  }
  events.push_back(Event("exec.completed", {{"result", result}}));
  return events;
}

}  // namespace mcode::tui
