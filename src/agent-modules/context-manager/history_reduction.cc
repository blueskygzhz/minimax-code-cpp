#include "agent-modules/context-manager/history_reduction.h"

#include <cctype>
#include <cstddef>
#include <set>

#include "agent-modules/context-manager/compaction.h"
#include "shared/strings.h"

namespace mcode::agent_modules::context_manager {

const char* const kToolResultRemovedText = "[Tool result removed by context compaction.]";

namespace {

// One closure of the history: an assistant turn with its tool results, or one message.
struct Closure {
  std::vector<std::size_t> indexes;
};

// The assistant tool calls of a message, by id.
std::vector<std::string> ToolCallIds(const agent_runtime::Message& message) {
  std::vector<std::string> ids;
  const auto* assistant = std::get_if<agent_runtime::AssistantMessage>(&message);
  if (assistant == nullptr) return ids;
  for (const agent_runtime::ContentBlock& block : assistant->content) {
    if (const auto* call = std::get_if<agent_runtime::ToolCallBlock>(&block)) {
      ids.push_back(call->id);
    }
  }
  return ids;
}

// settleToolRound: the results directly after an assistant turn, one per call.
std::vector<std::size_t> ResultIndexes(const std::vector<agent_runtime::Message>& messages,
                                       std::size_t assistant_index, std::size_t call_count) {
  std::vector<std::size_t> results;
  for (std::size_t i = assistant_index + 1;
       i < messages.size() && results.size() < call_count; ++i) {
    if (!std::holds_alternative<agent_runtime::ToolResultMessage>(messages[i])) break;
    results.push_back(i);
  }
  return results;
}

std::vector<Closure> BuildClosures(const std::vector<agent_runtime::Message>& messages) {
  std::vector<Closure> closures;
  for (std::size_t index = 0; index < messages.size(); ++index) {
    const std::size_t calls = ToolCallIds(messages[index]).size();
    if (calls == 0) {
      closures.push_back(Closure{{index}});
      continue;
    }
    Closure closure{{index}};
    for (std::size_t result : ResultIndexes(messages, index, calls)) {
      closure.indexes.push_back(result);
    }
    index += closure.indexes.size() - 1;
    closures.push_back(std::move(closure));
  }
  return closures;
}

// middleOutOrder: the middle closure first, then one step outward on each side.
std::vector<std::size_t> MiddleOutOrder(const std::vector<std::size_t>& closure_indexes) {
  std::vector<std::size_t> order;
  if (closure_indexes.empty()) return order;
  const std::size_t middle = (closure_indexes.size() - 1) / 2;
  for (std::size_t distance = 0; order.size() < closure_indexes.size(); ++distance) {
    if (distance <= middle) order.push_back(closure_indexes[middle - distance]);
    if (distance == 0) continue;
    const std::size_t forward = middle + distance;
    if (forward < closure_indexes.size()) order.push_back(closure_indexes[forward]);
  }
  return order;
}

std::vector<agent_runtime::Message> DeleteClosures(
    const std::vector<agent_runtime::Message>& messages, const std::vector<Closure>& closures,
    const std::vector<std::size_t>& order, std::size_t count) {
  std::set<std::size_t> removed;
  for (std::size_t i = 0; i < count; ++i) {
    for (std::size_t index : closures[order[i]].indexes) removed.insert(index);
  }
  std::vector<agent_runtime::Message> kept;
  for (std::size_t index = 0; index < messages.size(); ++index) {
    if (removed.count(index) == 0) kept.push_back(messages[index]);
  }
  return kept;
}

// readGenuineUserQueryText in C++ terms: a typed query, not a reminder envelope, not a
// `/compact` command. Compaction summaries are never queries.
bool IsGenuineQuery(const std::string& text) {
  const std::string trimmed = shared::Trim(text);
  if (trimmed.empty()) return false;
  if (trimmed.rfind("<system-reminder>", 0) == 0) return false;
  if (trimmed.size() >= 8) {
    std::string head = trimmed.substr(0, 8);
    for (char& c : head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (head == "/compact" &&
        (trimmed.size() == 8 || std::isspace(static_cast<unsigned char>(trimmed[8])))) {
      return false;
    }
  }
  return true;
}

}  // namespace

AllToolResultsCandidate BuildAllToolResultsCandidate(
    const std::vector<agent_runtime::Message>& messages) {
  AllToolResultsCandidate candidate;
  candidate.messages = messages;
  // A result is trimmed when its call is in the same tool round (settleToolRound pairing).
  for (std::size_t index = 0; index < messages.size(); ++index) {
    const std::size_t calls = ToolCallIds(messages[index]).size();
    if (calls == 0) continue;
    for (std::size_t result : ResultIndexes(messages, index, calls)) {
      auto& trimmed = std::get<agent_runtime::ToolResultMessage>(candidate.messages[result]);
      if (trimmed.text == kToolResultRemovedText) continue;
      trimmed.text = kToolResultRemovedText;
      ++candidate.trimmed_result_count;
    }
  }
  return candidate;
}

std::optional<std::vector<agent_runtime::Message>> BuildMiddleDeletionCandidate(
    const std::vector<agent_runtime::Message>& messages,
    const std::function<bool(const std::vector<agent_runtime::Message>&)>& fits) {
  const std::vector<Closure> closures = BuildClosures(messages);
  std::set<std::size_t> protected_closures{0};
  for (std::size_t c = 0; c < closures.size(); ++c) {
    for (std::size_t index : closures[c].indexes) {
      if (std::holds_alternative<agent_runtime::UserMessage>(messages[index])) {
        protected_closures.insert(c);
      }
    }
  }
  std::vector<std::size_t> deletable;
  for (std::size_t c = 0; c < closures.size(); ++c) {
    if (protected_closures.count(c) == 0) deletable.push_back(c);
  }
  if (deletable.empty()) return std::nullopt;
  const std::vector<std::size_t> order = MiddleOutOrder(deletable);
  const auto after = [&](std::size_t count) {
    return DeleteClosures(messages, closures, order, count);
  };
  std::vector<agent_runtime::Message> first = after(1);
  if (fits(first)) return first;
  if (order.size() == 1) return std::nullopt;
  // Deleting more closures never grows the request: binary search the shortest fitting prefix.
  std::vector<agent_runtime::Message> fitting = after(order.size());
  if (!fits(fitting)) return std::nullopt;
  std::size_t too_few = 1;
  std::size_t enough = order.size();
  while (enough - too_few > 1) {
    const std::size_t count = too_few + (enough - too_few) / 2;
    std::vector<agent_runtime::Message> candidate = after(count);
    if (fits(candidate)) {
      enough = count;
      fitting = std::move(candidate);
    } else {
      too_few = count;
    }
  }
  return fitting;
}

std::optional<std::vector<agent_runtime::Message>> BuildMinimalGenuineQueryCandidate(
    const std::vector<agent_runtime::Message>& messages) {
  for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
    const auto* user = std::get_if<agent_runtime::UserMessage>(&*it);
    if (user == nullptr || IsCompactionSummaryMessage(*it) || !IsGenuineQuery(user->text)) {
      continue;
    }
    return std::vector<agent_runtime::Message>{agent_runtime::UserMessage{user->text, 0}};
  }
  return std::nullopt;
}

}  // namespace mcode::agent_modules::context_manager
