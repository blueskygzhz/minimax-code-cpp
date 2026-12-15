#pragma once

// In-process conversation port used by the turn service. Mirrors the narrow
// contract of packages/agent-modules/conversation-contract/src/index.ts:
// session identity, turn identity, ordered messages and status.

#include <cstddef>
#include <string>
#include <vector>

#include "agent-runtime/types.h"

namespace mcode::agent_modules::conversation {

enum class Source {
  kApi,
  kCron,
  kTask,
  kBackgroundTask,
  kThreadGoal,
  kQuestionnaire,
  kCommunication,
};

enum class SessionKind { kConversation, kTask, kPeek, kChannel, kCron, kUnknown };

enum class SessionStatus { kIdle, kStarted, kError, kAborted, kInterrupted };

const char* SourceName(Source source);
const char* SessionKindName(SessionKind kind);
const char* SessionStatusName(SessionStatus status);

class ProcessLocalConversation {
 public:
  ProcessLocalConversation(std::string session_id, SessionKind kind,
                           std::vector<agent_runtime::Message> history = {});

  // Assigns a new turn id. Messages appended after this point belong to it.
  void BeginTurn();

  void Append(agent_runtime::Message message);
  void AppendAll(const std::vector<agent_runtime::Message>& messages);

  const std::string& session_id() const { return session_id_; }
  const std::string& turn_id() const { return turn_id_; }
  SessionKind kind() const { return kind_; }
  SessionStatus status() const { return status_; }
  void set_status(SessionStatus status) { status_ = status; }

  const std::vector<agent_runtime::Message>& messages() const { return messages_; }
  std::size_t size() const { return messages_.size(); }

  std::vector<agent_runtime::Message> Since(std::size_t index) const;

 private:
  std::string session_id_;
  std::string turn_id_;
  SessionKind kind_ = SessionKind::kConversation;
  SessionStatus status_ = SessionStatus::kStarted;
  std::vector<agent_runtime::Message> messages_;
};

}  // namespace mcode::agent_modules::conversation
