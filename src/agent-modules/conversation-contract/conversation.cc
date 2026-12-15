#include "agent-modules/conversation-contract/conversation.h"

#include "shared/uuid.h"

namespace mcode::agent_modules::conversation {

const char* SourceName(Source source) {
  switch (source) {
    case Source::kApi:
      return "api";
    case Source::kCron:
      return "cron";
    case Source::kTask:
      return "task";
    case Source::kBackgroundTask:
      return "background-task";
    case Source::kThreadGoal:
      return "thread-goal";
    case Source::kQuestionnaire:
      return "questionnaire";
    case Source::kCommunication:
      return "communication";
  }
  return "api";
}

const char* SessionKindName(SessionKind kind) {
  switch (kind) {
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
    case SessionKind::kUnknown:
      return "unknown";
  }
  return "unknown";
}

const char* SessionStatusName(SessionStatus status) {
  switch (status) {
    case SessionStatus::kIdle:
      return "idle";
    case SessionStatus::kStarted:
      return "started";
    case SessionStatus::kError:
      return "error";
    case SessionStatus::kAborted:
      return "aborted";
    case SessionStatus::kInterrupted:
      return "interrupted";
  }
  return "started";
}

ProcessLocalConversation::ProcessLocalConversation(std::string session_id, SessionKind kind,
                                                   std::vector<agent_runtime::Message> history)
    : session_id_(std::move(session_id)), kind_(kind), messages_(std::move(history)) {}

void ProcessLocalConversation::BeginTurn() {
  turn_id_ = shared::NewUuid();
  status_ = SessionStatus::kStarted;
}

void ProcessLocalConversation::Append(agent_runtime::Message message) {
  messages_.push_back(std::move(message));
}

void ProcessLocalConversation::AppendAll(
    const std::vector<agent_runtime::Message>& messages) {
  messages_.insert(messages_.end(), messages.begin(), messages.end());
}

std::vector<agent_runtime::Message> ProcessLocalConversation::Since(std::size_t index) const {
  if (index >= messages_.size()) return {};
  return std::vector<agent_runtime::Message>(messages_.begin() +
                                                 static_cast<std::ptrdiff_t>(index),
                                             messages_.end());
}

}  // namespace mcode::agent_modules::conversation
