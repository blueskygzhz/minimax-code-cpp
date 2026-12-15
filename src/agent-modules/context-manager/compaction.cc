#include "agent-modules/context-manager/compaction.h"

#include <algorithm>
#include <cctype>

#include <stdexcept>

#include "agent-modules/context-manager/history_reduction.h"
#include "agent-modules/context-manager/provider_budget.h"
#include "agent-runtime/types.h"
#include "shared/strings.h"

namespace mcode::agent_modules::context_manager {

namespace {

// pi-agent-core wraps a compaction summary into one user message; the C++ core
// stores the same text so the model sees identical bytes.
constexpr const char* kSummaryPrefix =
    "The conversation history before this point was compacted into the following summary:\n\n"
    "<summary>\n";
constexpr const char* kSummarySuffix = "\n</summary>";

std::optional<std::string> SummaryText(const agent_runtime::Message& message) {
  if (!IsCompactionSummaryMessage(message)) return std::nullopt;
  const std::string& text = std::get<agent_runtime::UserMessage>(message).text;
  const std::size_t begin = std::string(kSummaryPrefix).size();
  const std::size_t end = text.rfind(kSummarySuffix);
  if (end == std::string::npos || end < begin) return std::nullopt;
  return text.substr(begin, end - begin);
}

bool IsGenuineUserText(const std::string& text) {
  const std::string trimmed = shared::Trim(text);
  if (trimmed.empty()) return false;
  if (trimmed.rfind("<system-reminder>", 0) == 0) return false;
  // `/compact` commands are not queries (checkpoint-format.ts collectRecentUserQueries).
  if (trimmed.size() >= 8) {
    std::string head = trimmed.substr(0, 8);
    for (char& c : head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (head == "/compact" && (trimmed.size() == 8 ||
                               std::isspace(static_cast<unsigned char>(trimmed[8])))) {
      return false;
    }
  }
  return true;
}

// The recent user queries of the checkpoint: those the previous checkpoint
// recorded, then the genuine queries of the history; the last two are kept.
std::vector<RecentUserQuery> CollectRecentUserQueries(
    const std::vector<agent_runtime::Message>& history) {
  std::vector<RecentUserQuery> collected;
  if (!history.empty()) {
    if (const std::optional<std::string> summary = SummaryText(history.front())) {
      collected = ParseRecentUserQueries(*summary);
    }
  }
  for (const agent_runtime::Message& message : history) {
    const auto* user = std::get_if<agent_runtime::UserMessage>(&message);
    if (user == nullptr || IsCompactionSummaryMessage(message) || !IsGenuineUserText(user->text)) {
      continue;
    }
    collected.push_back(RecentUserQuery{user->text, user->timestamp_ms});
  }
  if (collected.size() > 2) collected.erase(collected.begin(), collected.end() - 2);
  return collected;
}

// Provider wording for a request the window cannot hold (isContextOverflow and the
// size-rejection patterns of the reference). Matched case-insensitively.
bool IsOverflowMessage(const std::optional<std::string>& message) {
  if (!message) return false;
  std::string text = *message;
  for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  static const char* const kPatterns[] = {
      "context length", "context window", "context_length_exceeded", "context_window_exceeded",
      "too long", "too large", "maximum context", "exceeds the context", "413"};
  for (const char* pattern : kPatterns) {
    if (text.find(pattern) != std::string::npos) return true;
  }
  return false;
}

}  // namespace

bool IsCompactionSummaryMessage(const agent_runtime::Message& message) {
  const auto* user = std::get_if<agent_runtime::UserMessage>(&message);
  if (user == nullptr) return false;
  return user->text.rfind(kSummaryPrefix, 0) == 0;
}

agent_runtime::Message MakeCompactionSummaryMessage(const CompactionSummary& summary) {
  return agent_runtime::UserMessage{std::string(kSummaryPrefix) + summary.summary +
                                        kSummarySuffix,
                                    summary.timestamp};
}

CheckpointDecision Checkpoint(const std::vector<agent_runtime::Message>& messages,
                              std::int64_t context_window, std::int64_t per_turn_max_tokens,
                              const std::string& model_id, const Settings& settings,
                              const SummaryGenerator& summarize, bool recovery) {
  CheckpointDecision decision;
  const std::int64_t window =
      context_window > 0 ? context_window : settings.context_window_fallback;
  const std::int64_t trigger_at =
      ComputeCompactionTriggerAt(model_id, window, per_turn_max_tokens, settings.reserve_tokens,
                                 settings.safety_margin_tokens);

  if (!settings.enabled) {
    decision.reason = "context_manager_disabled";
    return decision;
  }
  if (messages.size() <= 1 ||
      messages.size() < static_cast<std::size_t>(settings.min_messages_to_compact)) {
    decision.reason = "context_manager_not_enough_messages";
    return decision;
  }

  const std::int64_t tokens = EstimateMessages(messages);
  if (!recovery && tokens <= trigger_at) {
    decision.reason = "context_manager_below_threshold";
    return decision;
  }

  const std::int64_t max_output =
      CheckpointMaxOutputTokens(settings.reserve_tokens, per_turn_max_tokens, window);
  const std::int64_t input_limit =
      ResolveCompactionBudget(window, per_turn_max_tokens).provider_input_limit;
  // A candidate fits when the checkpoint request (protocol, history, control message)
  // is within the provider input limit (compact-context.ts checkpointRequest).
  const auto fits = [input_limit](const std::vector<agent_runtime::Message>& candidate) {
    const agent_runtime::Context request = BuildCheckpointRequest(candidate);
    return EstimateTextTokens(request.system_prompt) + EstimateMessages(request.messages) <=
           input_limit;
  };
  // One request for a candidate: nullopt when the provider could not take it (a size
  // rejection, or output spent before any text), the generation otherwise. Other
  // failures propagate and fail the checkpoint open.
  const auto attempt =
      [&summarize, max_output](
          const std::vector<agent_runtime::Message>& candidate) -> std::optional<CheckpointGeneration> {
    if (!summarize) return std::nullopt;
    CheckpointGeneration generated = summarize(candidate, max_output);
    if (generated.stop_reason == agent_runtime::StopReason::kError) {
      if (IsOverflowMessage(generated.error_message)) return std::nullopt;
      throw std::runtime_error(generated.error_message.value_or("checkpoint provider failed"));
    }
    if (generated.stop_reason == agent_runtime::StopReason::kLength &&
        shared::Trim(generated.text).empty()) {
      return std::nullopt;
    }
    return generated;
  };

  std::optional<CheckpointGeneration> generated;
  try {
    // compact-context.ts ladder: the whole history, then the tool-result-cleared
    // history (Hall), then middle deletion (Hmid), then the latest query only (Hmin).
    const AllToolResultsCandidate hall = BuildAllToolResultsCandidate(messages);
    const auto try_candidate = [&](const std::vector<agent_runtime::Message>& candidate) {
      if (!fits(candidate)) return false;
      generated = attempt(candidate);
      return generated.has_value();
    };
    if (!try_candidate(messages) &&
        !(hall.trimmed_result_count > 0 && try_candidate(hall.messages))) {
      const std::optional<std::vector<agent_runtime::Message>> hmid =
          BuildMiddleDeletionCandidate(hall.messages, fits);
      if (!(hmid && try_candidate(*hmid))) {
        const std::optional<std::vector<agent_runtime::Message>> hmin =
            BuildMinimalGenuineQueryCandidate(hall.messages);
        if (hmin) try_candidate(*hmin);
      }
    }
  } catch (const std::exception&) {
    decision.reason = "context_manager_summary_failed";
    return decision;
  }
  if (!generated) {
    decision.reason = "context_manager_input_too_large";
    return decision;
  }
  ValidCheckpoint valid;
  try {
    valid = ValidateCheckpointGeneration(*generated, max_output);
  } catch (const InvalidCheckpoint&) {
    decision.reason = generated->text.find_first_not_of(" \t\r\n") == std::string::npos
                          ? "context_manager_summary_empty"
                          : "context_manager_summary_invalid";
    return decision;
  }

  // checkpoint-format.ts buildCheckpointMessage: the summary, the precedence note
  // when recent queries exist, then the appendix that records them.
  const std::vector<RecentUserQuery> queries = CollectRecentUserQueries(messages);
  std::string body = valid.summary;
  if (!queries.empty()) body += "\n\n" + RecentQueryPrecedenceNote();

  CompactionSummary record;
  record.summary = AppendCompactionState(body, queries);
  record.tokens_before = tokens;
  record.timestamp = agent_runtime::NowMillis();
  record.kept_message_count = 0;

  decision.messages.push_back(MakeCompactionSummaryMessage(record));
  decision.kind = CheckpointDecision::Kind::kReplaceMessages;
  decision.tokens_before = tokens;
  decision.tokens_after = EstimateMessages(decision.messages);
  decision.schema = valid.schema;
  return decision;
}

}  // namespace mcode::agent_modules::context_manager
