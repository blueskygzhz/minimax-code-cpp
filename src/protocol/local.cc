#include "protocol/local.h"

#include "shared/strings.h"

namespace mcode::protocol {

const char* SessionStatusName(SessionStatusView value) {
  switch (value) {
    case SessionStatusView::kIdle:
      return "idle";
    case SessionStatusView::kStarted:
      return "started";
    case SessionStatusView::kError:
      return "error";
    case SessionStatusView::kAbort:
      return "abort";
  }
  return "started";
}

const char* SessionKindName(SessionKind value) {
  switch (value) {
    case SessionKind::kUnknown:
      return "unknown";
    case SessionKind::kConversation:
      return "conversation";
    case SessionKind::kTask:
      return "task";
    case SessionKind::kPeek:
      return "peek";
    case SessionKind::kChannel:
      return "channel";
    case SessionKind::kCron:
      return "cron";
  }
  return "unknown";
}

const char* ExecStatusName(ExecStatus value) {
  switch (value) {
    case ExecStatus::kSucceeded:
      return "succeeded";
    case ExecStatus::kFailed:
      return "failed";
    case ExecStatus::kTimeout:
      return "timeout";
    case ExecStatus::kCancelled:
      return "cancelled";
    case ExecStatus::kLimitExceeded:
      return "limit_exceeded";
  }
  return "failed";
}

const char* ContextModeName(ContextMode value) {
  return value == ContextMode::kLightweight ? "lightweight" : "standard";
}

const char* PromptModeName(PromptMode value) {
  switch (value) {
    case PromptMode::kTui:
      return "tui";
    case PromptMode::kCoding:
      return "coding";
    case PromptMode::kWork:
      return "work";
  }
  return "tui";
}

bool ParseContextMode(const std::string& text, ContextMode& out) {
  if (text == "standard") {
    out = ContextMode::kStandard;
    return true;
  }
  if (text == "lightweight") {
    out = ContextMode::kLightweight;
    return true;
  }
  return false;
}

bool ParsePromptMode(const std::string& text, PromptMode& out) {
  if (text == "tui") {
    out = PromptMode::kTui;
    return true;
  }
  if (text == "coding") {
    out = PromptMode::kCoding;
    return true;
  }
  if (text == "work") {
    out = PromptMode::kWork;
    return true;
  }
  return false;
}

nlohmann::json SessionMetadataToJson(const SessionMetadata& metadata) {
  nlohmann::json model = nlohmann::json::object();
  if (!metadata.model.provider_id.empty()) model["providerId"] = metadata.model.provider_id;
  model["modelId"] = metadata.model.model_id;
  if (!metadata.model.variant.empty()) model["variant"] = metadata.model.variant;

  nlohmann::json result{
      {"schemaVersion", metadata.schema_version},
      {"sessionId", metadata.session_id},
      {"workspaceDir", metadata.workspace_dir},
      {"agentName", metadata.agent_name},
      {"title", metadata.title},
      {"type", static_cast<int>(metadata.type)},
      {"status", static_cast<int>(metadata.status)},
      {"activity", static_cast<int>(metadata.activity)},
      {"interactionMode", static_cast<int>(metadata.interaction_mode)},
      {"contextMode", ContextModeName(metadata.context_mode)},
      {"promptMode", PromptModeName(metadata.prompt_mode)},
      {"model", model},
      {"createdAtMs", metadata.created_at_ms},
      {"updatedAtMs", metadata.updated_at_ms},
  };
  if (metadata.has_session_kind) result["kind"] = static_cast<int>(metadata.kind);
  if (!metadata.parent_session_id.empty()) {
    result["parentSessionId"] = metadata.parent_session_id;
  }
  if (!metadata.model_source.empty()) result["modelSource"] = metadata.model_source;
  if (!metadata.subagent_role.empty()) result["subagentRole"] = metadata.subagent_role;
  return result;
}

bool SessionMetadataFromJson(const nlohmann::json& value, SessionMetadata& out,
                             std::string& error) {
  if (!value.is_object()) {
    error = "session metadata must be a JSON object";
    return false;
  }
  if (!value.contains("sessionId") || !value["sessionId"].is_string()) {
    error = "session metadata has no sessionId";
    return false;
  }
  out.schema_version = value.value("schemaVersion", 1);
  out.session_id = value["sessionId"].get<std::string>();
  out.workspace_dir = value.value("workspaceDir", std::string());
  out.agent_name = value.value("agentName", std::string("MiniMax Code"));
  out.title = value.value("title", std::string());
  out.has_session_kind = value.contains("kind");
  out.kind = static_cast<SessionKind>(value.value("kind", 1));
  out.type = static_cast<SessionTypeView>(value.value("type", 1));
  out.status = static_cast<SessionStatusView>(value.value("status", 1));
  out.activity = static_cast<SessionActivityState>(value.value("activity", 0));
  out.interaction_mode =
      static_cast<SessionInteractionModeView>(value.value("interactionMode", 0));
  ParseContextMode(value.value("contextMode", std::string("standard")), out.context_mode);
  ParsePromptMode(value.value("promptMode", std::string("tui")), out.prompt_mode);
  if (value.contains("model") && value["model"].is_object()) {
    const nlohmann::json& model = value["model"];
    out.model.provider_id = model.value("providerId", std::string());
    out.model.model_id = model.value("modelId", std::string());
    out.model.variant = model.value("variant", std::string());
  }
  out.created_at_ms = value.value("createdAtMs", std::int64_t{0});
  out.updated_at_ms = value.value("updatedAtMs", std::int64_t{0});
  out.parent_session_id = value.value("parentSessionId", std::string());
  out.model_source = value.value("modelSource", std::string());
  out.subagent_role = value.value("subagentRole", std::string());
  return true;
}

}  // namespace mcode::protocol
