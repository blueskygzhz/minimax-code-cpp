#include "agent-modules/subagent/types.h"

#include <algorithm>
#include <cctype>

namespace mcode::agent_modules::subagent {

const char* StatusName(AgentStatus status) {
  switch (status) {
    case AgentStatus::kQueued:
      return "queued";
    case AgentStatus::kRunning:
      return "running";
    case AgentStatus::kWaiting:
      return "waiting";
    case AgentStatus::kCompleted:
      return "completed";
    case AgentStatus::kFailed:
      return "failed";
    case AgentStatus::kStopped:
      return "stopped";
    case AgentStatus::kUnknown:
      break;
  }
  return "unknown";
}

const char* WaitingReasonName(WaitingReason reason) {
  switch (reason) {
    case WaitingReason::kQuestionnaire:
      return "questionnaire";
    case WaitingReason::kPermission:
      return "permission";
    case WaitingReason::kNone:
      break;
  }
  return "";
}

AgentStatus NormalizeStatus(const std::string& status) {
  std::string normalized;
  normalized.reserve(status.size());
  for (char c : status) {
    if (c == '-') {
      normalized.push_back('_');
      continue;
    }
    normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  // The reference trims before normalising.
  const std::size_t first = normalized.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return AgentStatus::kUnknown;
  const std::size_t last = normalized.find_last_not_of(" \t\r\n");
  normalized = normalized.substr(first, last - first + 1);

  if (normalized == "queued" || normalized == "pending" || normalized == "created") {
    return AgentStatus::kQueued;
  }
  if (normalized == "running" || normalized == "started" || normalized == "active" ||
      normalized == "busy" || normalized == "processing" || normalized == "in_progress") {
    return AgentStatus::kRunning;
  }
  if (normalized == "finished" || normalized == "completed" || normalized == "succeeded" ||
      normalized == "success") {
    return AgentStatus::kCompleted;
  }
  if (normalized == "idle") return AgentStatus::kCompleted;
  if (normalized == "error" || normalized == "failed" || normalized == "lost") {
    return AgentStatus::kFailed;
  }
  if (normalized == "aborted" || normalized == "interrupted" || normalized == "cancelled" ||
      normalized == "canceled" || normalized == "stopped") {
    return AgentStatus::kStopped;
  }
  return AgentStatus::kUnknown;
}

bool IsActiveStatus(AgentStatus status) {
  return status == AgentStatus::kQueued || status == AgentStatus::kRunning ||
         status == AgentStatus::kWaiting;
}

bool IsIdleStatus(AgentStatus status) {
  return status == AgentStatus::kQueued || status == AgentStatus::kCompleted ||
         status == AgentStatus::kUnknown;
}

nlohmann::json MemberJson(const Member& member) {
  nlohmann::json value{{"sessionId", member.session_id},
                       {"parentSessionId", member.parent_session_id},
                       {"status", StatusName(member.status)}};
  if (!member.agent_name.empty()) value["agentName"] = member.agent_name;
  if (!member.task.empty()) value["task"] = member.task;
  // A blocked Session is idle at the Runtime, so an observed decision outranks
  // the status derived from it.
  if (member.status == AgentStatus::kWaiting && member.waiting_reason != WaitingReason::kNone) {
    value["waitingReason"] = WaitingReasonName(member.waiting_reason);
  }
  if (member.created_at_ms > 0) value["createdAtMs"] = member.created_at_ms;
  if (member.updated_at_ms > 0) value["updatedAtMs"] = member.updated_at_ms;
  if (!member.error_message.empty()) value["errorMessage"] = member.error_message;
  return value;
}

nlohmann::json ReceiptJson(const StopReceipt& receipt) {
  nlohmann::json value{{"schemaVersion", 1},
                       {"rootSessionId", receipt.root_session_id},
                       {"rootStopped", receipt.root_stopped},
                       {"stoppedSessionIds", receipt.stopped_session_ids},
                       {"activeSessionIds", receipt.active_session_ids},
                       {"failedSessionIds", receipt.failed_session_ids}};
  if (receipt.target_session_id) value["targetSessionId"] = *receipt.target_session_id;
  return value;
}

std::string MessageId(std::size_t index, const std::string& prefix) {
  return prefix + std::to_string(index);
}

Page SliceMessages(const std::vector<agent_runtime::Message>& messages, std::size_t limit,
                   const std::string& before) {
  Page page;
  std::size_t end = messages.size();
  if (!before.empty()) {
    end = messages.size();
    bool found = false;
    for (std::size_t i = 0; i < messages.size(); ++i) {
      if (MessageId(i) != before) continue;
      end = i;
      found = true;
      break;
    }
    // A cursor that names no row reads nothing: the reference returns an empty
    // page for a missing anchor instead of falling back to the newest window.
    if (!found) return page;
  }
  if (limit == 0) return page;
  const std::size_t start = end > limit ? end - limit : 0;
  page.messages.assign(messages.begin() + static_cast<std::ptrdiff_t>(start),
                       messages.begin() + static_cast<std::ptrdiff_t>(end));
  page.has_more = start > 0;
  if (page.has_more && !page.messages.empty()) page.next_cursor = MessageId(start);
  return page;
}

EntryWindow SliceEntries(const std::vector<std::string>& ids, std::size_t limit,
                         const std::string& before) {
  EntryWindow window;
  std::size_t end = ids.size();
  if (!before.empty()) {
    bool found = false;
    for (std::size_t i = 0; i < ids.size(); ++i) {
      if (ids[i] != before) continue;
      end = i;
      found = true;
      break;
    }
    // A cursor that names no row reads nothing, as a missing query anchor does.
    if (!found) return window;
  }
  if (limit == 0) return window;
  window.first = end > limit ? end - limit : 0;
  window.last = end;
  window.has_more = window.first > 0;
  if (window.has_more && window.first < ids.size()) window.next_cursor = ids[window.first];
  return window;
}

std::string RoleOf(const std::string& agent_name) {
  if (agent_name == "explore" || agent_name == "worker" || agent_name == "verifier") {
    return agent_name;
  }
  return "other";
}

const char* ModelSourceName(ModelSource source) {
  switch (source) {
    case ModelSource::kTask:
      return "task";
    case ModelSource::kSubagentModel:
      return "subagentModel";
    case ModelSource::kParent:
      return "parent";
  }
  return "parent";
}

ChildModelChoice ChooseChildModel(const std::string& role, const std::string& task_model,
                                  const std::string& subagent_model,
                                  const std::string& parent_model) {
  if (!task_model.empty()) return {task_model, ModelSource::kTask};
  if (role == "worker" && !subagent_model.empty()) {
    return {subagent_model, ModelSource::kSubagentModel};
  }
  return {parent_model, ModelSource::kParent};
}

DelegationTokens SummarizeDelegationTokens(const std::vector<TokenUsageRecord>& records) {
  DelegationTokens summary;
  for (const TokenUsageRecord& record : records) {
    if (record.role == "worker") {
      summary.worker_tokens += record.tokens;
    } else if (record.role == "coordinator") {
      summary.coordinator_tokens += record.tokens;
    }
  }
  const std::int64_t total = summary.coordinator_tokens + summary.worker_tokens;
  if (total > 0) {
    summary.worker_share =
        static_cast<double>(summary.worker_tokens) / static_cast<double>(total);
  }
  return summary;
}

}  // namespace mcode::agent_modules::subagent
