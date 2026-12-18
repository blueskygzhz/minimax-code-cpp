#include "local-runtime-v2/history_search.h"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace mcode::app {
namespace {

using json = nlohmann::json;
using agent_runtime::Message;

// Room for the note that says how many matches were left out.
constexpr std::size_t kNoteReserveBytes = 160;
// Both ends of an excerpt may carry "..." (three bytes each).
constexpr std::size_t kEllipsisBytes = 3;
// Tool names reach the header; a long one would crowd out the excerpt.
constexpr std::size_t kMaxRoleToolNameBytes = 64;

bool IsAsciiSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

bool IsContinuation(char c) { return (static_cast<unsigned char>(c) & 0xC0) == 0x80; }

std::string Trim(const std::string& text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && IsAsciiSpace(text[begin])) ++begin;
  while (end > begin && IsAsciiSpace(text[end - 1])) --end;
  return text.substr(begin, end - begin);
}

// Lower-cases ASCII letters only, so every byte offset of the text is unchanged.
std::string AsciiLower(std::string text) {
  for (char& c : text) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return text;
}

std::size_t CodePoints(const std::string& text) {
  std::size_t count = 0;
  for (char c : text) {
    if (!IsContinuation(c)) ++count;
  }
  return count;
}

std::vector<std::string> Terms(const std::string& trimmed_query) {
  std::vector<std::string> terms;
  std::string current;
  for (char c : trimmed_query) {
    if (IsAsciiSpace(c)) {
      if (!current.empty()) terms.push_back(AsciiLower(current));
      current.clear();
    } else {
      current.push_back(c);
    }
  }
  if (!current.empty()) terms.push_back(AsciiLower(current));
  return terms;
}

// The searchable text of one archived message, and the label its header names.
std::string MessageText(const Message& message, std::string& role) {
  if (const auto* user = std::get_if<agent_runtime::UserMessage>(&message)) {
    role = "user";
    return user->text;
  }
  if (const auto* assistant = std::get_if<agent_runtime::AssistantMessage>(&message)) {
    role = "assistant";
    std::string text;
    for (const agent_runtime::ContentBlock& block : assistant->content) {
      if (const auto* part = std::get_if<agent_runtime::TextBlock>(&block)) {
        text += part->text + "\n";
      } else if (const auto* call = std::get_if<agent_runtime::ToolCallBlock>(&block)) {
        text += call->name + " " + call->arguments.dump() + "\n";
      }
    }
    return text;
  }
  if (const auto* result = std::get_if<agent_runtime::ToolResultMessage>(&message)) {
    std::size_t cut = std::min(result->tool_name.size(), kMaxRoleToolNameBytes);
    while (cut < result->tool_name.size() && IsContinuation(result->tool_name[cut])) --cut;
    role = "tool:" + result->tool_name.substr(0, cut);
    return result->text;
  }
  role = "unknown";
  return {};
}

// The part of `text` around `anchor` that fits `budget` bytes. Cut on UTF-8 boundaries; "..."
// marks each cut end. Newlines become spaces so the excerpt stays on one line.
std::string Excerpt(const std::string& text, std::size_t anchor, std::size_t budget) {
  const std::size_t size = text.size();
  std::size_t start = 0;
  std::size_t end = size;
  if (size > budget) {
    start = anchor > budget / 3 ? anchor - budget / 3 : 0;
    end = start + budget;
    if (end > size) {
      end = size;
      start = size - budget;
    }
    while (start < end && IsContinuation(text[start])) ++start;
    while (end > start && end < size && IsContinuation(text[end])) --end;
  }
  std::string excerpt;
  if (start > 0) excerpt += "...";
  for (std::size_t index = start; index < end; ++index) {
    const char c = text[index];
    excerpt.push_back(c == '\n' || c == '\r' || c == '\t' ? ' ' : c);
  }
  if (end < size) excerpt += "...";
  return excerpt;
}

}  // namespace

std::optional<std::string> HistoryQueryError(const std::string& query) {
  const std::string trimmed = Trim(query);
  if (trimmed.empty()) return "query must not be empty.";
  if (CodePoints(trimmed) > kHistorySearchMaxQueryChars) {
    return "query must be at most " + std::to_string(kHistorySearchMaxQueryChars) +
           " characters.";
  }
  return std::nullopt;
}

HistorySearchOutput SearchArchives(const std::vector<ArchivedCompaction>& archives,
                                   const std::string& query,
                                   const std::optional<std::string>& compaction_id) {
  if (std::optional<std::string> error = HistoryQueryError(query)) return {*error, true};
  const std::string trimmed = Trim(query);
  const std::vector<std::string> terms = Terms(trimmed);

  // Newest archive first: the latest replaced history is the most likely to be asked about.
  std::vector<const ArchivedCompaction*> scope;
  for (const ArchivedCompaction& archive : archives) {
    if (compaction_id && archive.compaction_id != *compaction_id) continue;
    scope.push_back(&archive);
  }
  if (compaction_id && scope.empty()) {
    return {"No archived compaction has id " + *compaction_id + ".", true};
  }
  std::stable_sort(scope.begin(), scope.end(),
                   [](const ArchivedCompaction* a, const ArchivedCompaction* b) {
                     return a->generation > b->generation;
                   });

  std::string text;
  std::size_t shown = 0;
  std::size_t omitted = 0;
  const std::size_t text_limit = kHistorySearchMaxOutputBytes - kNoteReserveBytes;
  for (const ArchivedCompaction* archive : scope) {
    for (std::size_t index = 0; index < archive->records.size(); ++index) {
      std::string role;
      const std::string raw = MessageText(archive->records[index], role);
      const std::string lower = AsciiLower(raw);
      std::size_t anchor = std::numeric_limits<std::size_t>::max();
      bool every_term = true;
      for (const std::string& term : terms) {
        const std::size_t at = lower.find(term);
        if (at == std::string::npos) {
          every_term = false;
          break;
        }
        anchor = std::min(anchor, at);
      }
      if (!every_term) continue;

      const std::string header = "[compaction " + archive->compaction_id + " | message " +
                                 std::to_string(index + 1) + " | " + role + "]";
      // Header, line break and excerpt stay within one excerpt's bound.
      const std::size_t reserved = header.size() + 1 + kEllipsisBytes * 2;
      const std::size_t budget = kHistorySearchMaxSnippetBytes > reserved
                                     ? kHistorySearchMaxSnippetBytes - reserved
                                     : 0;
      const std::string entry = header + "\n" + Excerpt(raw, anchor, budget);
      const std::size_t separator = text.empty() ? 0 : 2;
      if (shown >= kHistorySearchMaxResults ||
          text.size() + separator + entry.size() > text_limit) {
        ++omitted;
        continue;
      }
      if (separator > 0) text += "\n\n";
      text += entry;
      ++shown;
    }
  }

  if (shown == 0) return {"No archived history matches \"" + trimmed + "\".", false};
  if (omitted > 0) {
    text += "\n\n[" + std::to_string(omitted) +
            " more matching message(s) not shown; narrow the query or pass compaction_id.]";
  }
  return {text, false};
}

namespace {

class HistorySearchTool final : public agent_core::Tool {
 public:
  HistorySearchTool(const SessionStore& store, protocol::SessionMetadata session)
      : store_(store), session_(std::move(session)) {
    definition_.name = kHistorySearchToolName;
    definition_.execution_mode = agent_core::ToolExecutionMode::kParallel;
    definition_.description =
        "Search the history that earlier compactions replaced in this session. Use it when the "
        "summary lacks a detail you need (exact wording, a number, a path). Returns matching "
        "message excerpts, each labelled with its compaction_id; read-only.";
    definition_.schema = {
        {"type", "object"},
        {"properties",
         {{"query",
           {{"type", "string"},
            {"description",
             "Keywords; case-insensitive; a message matches when every word occurs in it. "
             "At most " +
                 std::to_string(kHistorySearchMaxQueryChars) + " characters."}}},
          {"compaction_id",
           {{"type", "string"},
            {"description", "Optional: search only the archive of this compaction."}}}}},
        {"required", json::array({"query"})},
        {"additionalProperties", false}};
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const json& arguments) override {
    const auto fail = [this](const std::string& text, const std::string& code) {
      return agent_core::ToolResult{definition_.name, text, true, false, code};
    };
    if (!arguments.is_object()) {
      return fail("history_search arguments must be an object.", "INVALID_ARGUMENT");
    }
    if (!arguments.contains("query") || !arguments.at("query").is_string()) {
      return fail("query must be a string.", "INVALID_ARGUMENT");
    }
    const std::string query = arguments.at("query").get<std::string>();
    if (std::optional<std::string> error = HistoryQueryError(query)) {
      return fail(*error, "INVALID_ARGUMENT");
    }
    std::optional<std::string> compaction_id;
    if (arguments.contains("compaction_id") && !arguments.at("compaction_id").is_null()) {
      if (!arguments.at("compaction_id").is_string()) {
        return fail("compaction_id must be a string.", "INVALID_ARGUMENT");
      }
      const std::string value = arguments.at("compaction_id").get<std::string>();
      if (!value.empty()) compaction_id = value;
    }

    std::vector<ArchivedCompaction> archives;
    std::string error;
    if (!store_.LoadArchives(session_, archives, error)) {
      // The path and the parse detail stay out of the model's view.
      return fail("The archived history of this session could not be read.", "ARCHIVE_UNREADABLE");
    }
    const HistorySearchOutput output = SearchArchives(archives, query, compaction_id);
    return {definition_.name, output.text, output.is_error,
            false, output.is_error ? "INVALID_ARGUMENT" : ""};
  }

 private:
  const SessionStore& store_;
  protocol::SessionMetadata session_;
  agent_core::ToolDefinition definition_;
};

}  // namespace

std::unique_ptr<agent_core::Tool> MakeHistorySearchTool(const SessionStore& store,
                                                        protocol::SessionMetadata session) {
  return std::make_unique<HistorySearchTool>(store, std::move(session));
}

}  // namespace mcode::app
