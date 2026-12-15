#include "code-sdk/protocol.h"

#include <algorithm>

namespace mcode::sdk {

namespace {

std::string Truncate(const std::string& text) {
  return text.size() > 200 ? text.substr(0, 200) + "…" : text;
}

bool IsItem(const nlohmann::json& value) {
  return value.is_object() && value.contains("id") && value["id"].is_string() &&
         value.contains("type") && value["type"].is_string();
}

bool IsResult(const nlohmann::json& value) {
  return value.is_object() && value.contains("schemaVersion") &&
         value["schemaVersion"] == kSupportedSchemaVersion && value.contains("status") &&
         value["status"].is_string() && value.contains("sessionId") &&
         value["sessionId"].is_string() && value.contains("turnId") &&
         value["turnId"].is_string();
}

ModelIdentity ParseModel(const nlohmann::json& value) {
  ModelIdentity model;
  model.provider_id = value.value("providerId", std::string());
  model.model_id = value.value("modelId", std::string());
  model.variant = value.value("variant", std::string());
  return model;
}

Usage ParseUsage(const nlohmann::json& value) {
  Usage usage;
  usage.input_tokens = value.value("inputTokens", std::int64_t{0});
  usage.output_tokens = value.value("outputTokens", std::int64_t{0});
  usage.total_tokens = value.value("totalTokens", std::int64_t{0});
  usage.reasoning_tokens = value.value("reasoningTokens", std::int64_t{0});
  usage.cache_read_tokens = value.value("cacheReadTokens", std::int64_t{0});
  usage.cache_write_tokens = value.value("cacheWriteTokens", std::int64_t{0});
  return usage;
}

}  // namespace

bool ParseEventLine(const std::string& line, nlohmann::json& event, bool& blank) {
  blank = false;
  const std::size_t first = line.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) {
    blank = true;
    return false;
  }
  const std::string text = line.substr(first, line.find_last_not_of(" \t\r\n") - first + 1);
  event = nlohmann::json::parse(text, nullptr, false);
  if (event.is_discarded()) {
    throw Error(ErrorKind::kProtocol, "mcode stdout is not JSON: " + Truncate(text));
  }
  if (!event.is_object()) {
    throw Error(ErrorKind::kProtocol,
                "mcode stdout line is not a JSON object: " + Truncate(text));
  }
  if (!event.contains("schemaVersion") || event["schemaVersion"] != kSupportedSchemaVersion) {
    throw Error(ErrorKind::kProtocol,
                "Unsupported mcode event schemaVersion " +
                    (event.contains("schemaVersion") ? event["schemaVersion"].dump() : "null") +
                    "; this SDK supports " + std::to_string(kSupportedSchemaVersion) + ".");
  }
  if (!event.contains("type") || !event["type"].is_string() || !event.contains("sessionId") ||
      !event["sessionId"].is_string()) {
    throw Error(ErrorKind::kProtocol, "mcode event is missing type or sessionId: " + Truncate(text));
  }
  const std::string type = event["type"].get<std::string>();
  if (type.rfind("item.", 0) == 0 && !IsItem(event.value("item", nlohmann::json()))) {
    throw Error(ErrorKind::kProtocol, "mcode " + type + " event has an invalid item: " +
                                          Truncate(text));
  }
  if (type == "exec.completed" && !IsResult(event.value("result", nlohmann::json()))) {
    throw Error(ErrorKind::kProtocol,
                "mcode exec.completed has an invalid result: " + Truncate(text));
  }
  return true;
}

ExecResult ParseExecResult(const nlohmann::json& result) {
  ExecResult out;
  out.schema_version = result.value("schemaVersion", kSupportedSchemaVersion);
  out.run_id = result.value("runId", std::string());
  out.session_id = result.value("sessionId", std::string());
  out.turn_id = result.value("turnId", std::string());
  out.status = result.value("status", std::string("failed"));
  out.duration_ms = result.value("durationMs", std::int64_t{0});
  if (result.contains("output")) out.output = result["output"];
  if (result.contains("error") && result["error"].is_object()) {
    const nlohmann::json& error = result["error"];
    out.has_error = true;
    out.error_category = error.value("category", std::string());
    out.error_code = error.value("code", std::string());
    out.error_message = error.value("message", std::string());
    out.error_retryable = error.value("retryable", false);
  }
  if (result.contains("requestedModel") && result["requestedModel"].is_object()) {
    out.requested_model = ParseModel(result["requestedModel"]);
  }
  if (result.contains("model") && result["model"].is_object()) {
    out.model = ParseModel(result["model"]);
  }
  if (result.contains("usage") && result["usage"].is_object()) {
    out.usage = ParseUsage(result["usage"]);
  }
  if (result.contains("usageSource") && result["usageSource"].is_string()) {
    out.usage_source = result["usageSource"].get<std::string>();
  }
  if (result.contains("usageIncomplete") && result["usageIncomplete"].is_boolean()) {
    out.usage_incomplete = result["usageIncomplete"].get<bool>();
  }
  return out;
}

bool MergeItemEvent(const nlohmann::json& event, std::vector<ThreadItem>& items,
                    std::string& last_message_id,
                    std::map<std::string, ItemSnapshotState>& snapshots) {
  if (!event.contains("item") || !event["item"].is_object()) return true;
  const nlohmann::json& item = event["item"];
  const std::string id = item.value("id", std::string());
  const std::string type = item.value("type", std::string());
  const std::string event_type = event.value("type", std::string());
  if (event_type != "item.started" && event_type != "item.updated" &&
      event_type != "item.completed") {
    return true;
  }

  const std::string snapshot = item.contains("contentDelta") ? std::string() : item.dump();
  auto [snapshot_it, inserted] = snapshots.try_emplace(id);
  ItemSnapshotState& snapshot_state = snapshot_it->second;
  if (inserted) snapshot_state.type = type;
  if (!inserted && event_type == "item.updated" && !snapshot.empty() &&
      !snapshot_state.completed && snapshot_state.snapshot == snapshot) {
    return false;
  }
  snapshot_state.snapshot = snapshot;
  if (event_type == "item.completed") snapshot_state.completed = true;
  if (snapshot_state.type != "agent_message" && snapshot_state.type != "reasoning" &&
      snapshot_state.type != "tool_call") {
    return true;
  }

  auto find = [&items, &id]() -> ThreadItem* {
    for (ThreadItem& existing : items) {
      if (existing.id == id) return &existing;
    }
    return nullptr;
  };

  ThreadItem* target = find();
  if (target == nullptr) {
    ThreadItem created;
    created.id = id;
    created.kind = type == "agent_message"
                       ? ThreadItem::Kind::kAgentMessage
                       : (type == "reasoning" ? ThreadItem::Kind::kReasoning
                                              : ThreadItem::Kind::kToolCall);
    items.push_back(std::move(created));
    target = &items.back();
  }

  if (target->kind == ThreadItem::Kind::kToolCall) {
    if (item.contains("toolCall")) target->tool_call = item["toolCall"];
  } else {
    if (item.contains("contentDelta") && item["contentDelta"].is_string()) {
      target->text += item["contentDelta"].get<std::string>();
    }
    if (item.contains("content") && item["content"].is_string()) {
      target->text = item["content"].get<std::string>();
    }
  }
  if (event_type == "item.completed") {
    target->incomplete = false;
  } else if (!snapshot_state.completed) {
    target->incomplete = true;
  }
  if (target->kind == ThreadItem::Kind::kAgentMessage) last_message_id = id;
  return true;
}

}  // namespace mcode::sdk
