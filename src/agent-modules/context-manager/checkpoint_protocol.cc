#include "agent-modules/context-manager/checkpoint_protocol.h"

#include <algorithm>
#include <cstddef>
#include <stdexcept>

#include <nlohmann/json.hpp>


namespace mcode::agent_modules::context_manager {
namespace {

#include "tables/checkpoint_texts.inc"

// Lines of `text` that begin with "## ", as positions of the first character.
std::vector<std::size_t> HeadingStarts(const std::string& text) {
  std::vector<std::size_t> starts;
  for (std::size_t p = 0; p + 3 <= text.size(); ++p) {
    if ((p == 0 || text[p - 1] == '\n') && text.compare(p, 3, "## ") == 0) starts.push_back(p);
  }
  return starts;
}

std::string TrimWhitespace(const std::string& value) {
  const std::size_t first = value.find_first_not_of(" \t\r\n\v\f");
  if (first == std::string::npos) return "";
  const std::size_t last = value.find_last_not_of(" \t\r\n\v\f");
  return value.substr(first, last - first + 1);
}

// The heading names of the prompt: the last contiguous block of "## " lines.
std::vector<std::string> DeriveHeadings(const std::string& prompt) {
  std::vector<std::string> lines;
  std::size_t begin = 0;
  while (begin <= prompt.size()) {
    std::size_t end = prompt.find('\n', begin);
    if (end == std::string::npos) end = prompt.size();
    std::string line = prompt.substr(begin, end - begin);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    lines.push_back(line);
    begin = end + 1;
  }
  auto is_heading = [](const std::string& line) {
    return line.size() > 3 && line.compare(0, 3, "## ") == 0;
  };
  std::size_t last = lines.size();
  for (std::size_t i = lines.size(); i-- > 0;) {
    if (is_heading(lines[i])) {
      last = i;
      break;
    }
  }
  if (last == lines.size()) throw std::logic_error("checkpoint prompt has no heading list");
  std::size_t first = last;
  while (first > 0 && is_heading(lines[first - 1])) --first;
  std::vector<std::string> headings;
  for (std::size_t i = first; i <= last; ++i) headings.push_back(lines[i].substr(3));
  return headings;
}

// Whether the response carries the eight sections exactly once, in order, each
// with content (matchAll over /^## ([^\r\n]+)\r?\n([\s\S]*?)(?=^## |(?![\s\S]))/gmu).
bool HasExactSections(const std::string& summary) {
  const std::vector<std::string>& headings = CheckpointHeadings();
  const std::string first = "## " + headings.front();
  if (summary.compare(0, first.size() + 1, first + "\n") != 0 &&
      summary.compare(0, first.size() + 2, first + "\r\n") != 0) {
    return false;
  }
  const std::vector<std::size_t> starts = HeadingStarts(summary);
  struct Section {
    std::string name;
    std::string content;
  };
  std::vector<Section> sections;
  for (std::size_t k = 0; k < starts.size(); ++k) {
    const std::size_t line_end = summary.find('\n', starts[k]);
    if (line_end == std::string::npos) continue;  // no line break: not a section
    std::size_t name_end = line_end;
    if (name_end > starts[k] + 3 && summary[name_end - 1] == '\r') --name_end;
    // The heading needs at least one character ([^\r\n]+): an empty one is no section.
    if (name_end <= starts[k] + 3) continue;
    const std::size_t content_end = k + 1 < starts.size() ? starts[k + 1] : summary.size();
    Section section;
    section.name = summary.substr(starts[k] + 3, name_end - starts[k] - 3);
    section.content = line_end + 1 <= content_end
                          ? summary.substr(line_end + 1, content_end - line_end - 1)
                          : "";
    sections.push_back(section);
  }
  if (sections.size() != headings.size()) return false;
  for (std::size_t i = 0; i < headings.size(); ++i) {
    if (sections[i].name != headings[i] || TrimWhitespace(sections[i].content).empty()) {
      return false;
    }
  }
  return true;
}

std::string RenderScalarText(const std::string& text) { return nlohmann::json(text).dump(); }

}  // namespace

const std::vector<std::string>& CheckpointHeadings() {
  static const std::vector<std::string> headings = DeriveHeadings(kCheckpointSystemPrompt);
  return headings;
}

ValidCheckpoint ValidateCheckpointGeneration(const CheckpointGeneration& generation,
                                             std::int64_t max_output_tokens) {
  if (max_output_tokens < 0) throw std::invalid_argument("checkpoint max output must be >= 0");
  // Checked before the text: a tool call or an oversized output says nothing
  // about a usable summary.
  if (generation.stop_reason != agent_runtime::StopReason::kStop &&
      generation.stop_reason != agent_runtime::StopReason::kLength) {
    throw InvalidCheckpoint("Checkpoint LLM returned a non-terminal or oversized response.");
  }
  if (generation.has_tool_call || generation.output_tokens < 0 ||
      generation.output_tokens > max_output_tokens) {
    throw InvalidCheckpoint("Checkpoint LLM returned a non-terminal or oversized response.");
  }
  const std::string summary = TrimWhitespace(generation.text);
  if (summary.empty()) throw InvalidCheckpoint("Checkpoint LLM returned an empty response.");
  ValidCheckpoint valid;
  valid.summary = summary;
  valid.schema = HasExactSections(summary) ? CheckpointSchema::kExact
                                           : CheckpointSchema::kSoftFallback;
  return valid;
}

std::int64_t CheckpointMaxOutputTokens(std::int64_t reserve_tokens,
                                       std::int64_t model_max_output_tokens,
                                       std::int64_t context_window) {
  constexpr std::int64_t kMaxSafeInteger = 9007199254740991LL;
  if (reserve_tokens < 0 || reserve_tokens > kMaxSafeInteger) {
    throw std::invalid_argument(
        "Checkpoint prompt reserveTokens must be a non-negative safe integer.");
  }
  if (model_max_output_tokens < 0 || model_max_output_tokens > kMaxSafeInteger) {
    throw std::invalid_argument(
        "Checkpoint prompt modelMaxOutputTokens must be a non-negative safe integer.");
  }
  // Decompose before multiplying so the 4/5 calculation cannot overflow int64_t.
  const std::int64_t reserve_cap =
      (reserve_tokens / 5) * 4 + (reserve_tokens % 5) * 4 / 5;
  const std::int64_t window_share = context_window > 0 ? context_window / 8 : 0;
  return std::min(std::max(reserve_cap, window_share), model_max_output_tokens);
}

agent_runtime::Context BuildCheckpointRequest(const std::vector<agent_runtime::Message>& history) {
  agent_runtime::Context context;
  context.system_prompt = kCheckpointSystemPrompt;
  context.messages = history;
  // The control message is timed like the last message of the history.
  std::int64_t timestamp = agent_runtime::NowMillis();
  if (!history.empty()) {
    const agent_runtime::Message& last = history.back();
    if (const auto* user = std::get_if<agent_runtime::UserMessage>(&last)) {
      timestamp = user->timestamp_ms;
    } else if (const auto* assistant = std::get_if<agent_runtime::AssistantMessage>(&last)) {
      timestamp = assistant->timestamp_ms;
    }
  }
  context.messages.push_back(agent_runtime::UserMessage{kCheckpointControl, timestamp});
  return context;
}

const std::string& RecentQueryPrecedenceNote() {
  static const std::string note = kRecentQueryPrecedenceNote;
  return note;
}

std::string AppendCompactionState(const std::string& body,
                                  const std::vector<RecentUserQuery>& queries) {
  std::string rows;
  if (queries.empty()) {
    rows = "_None_";
  } else {
    for (std::size_t i = 0; i < queries.size(); ++i) {
      if (i > 0) rows += "\n\n";
      rows += "### Query\n- Text: " + RenderScalarText(queries[i].text) +
              "\n- Timestamp ms: " + std::to_string(queries[i].timestamp_ms);
    }
  }
  const std::string section = "## Recent user queries\n" + rows;
  return body + "\n\n" + kAppendixStartV6 + "\n" + section + "\n" + kAppendixEnd;
}

std::vector<RecentUserQuery> ParseRecentUserQueries(const std::string& text) {
  std::vector<RecentUserQuery> queries;
  const std::string start = std::string(kAppendixStartV6) + "\n";
  const std::size_t open = text.rfind(start);
  if (open == std::string::npos) return queries;
  const std::string heading = "## Recent user queries\n";
  const std::size_t section = text.find(heading, open + start.size());
  if (section == std::string::npos) return queries;
  std::size_t end = text.find(std::string("\n") + kAppendixEnd, section);
  if (end == std::string::npos) return queries;
  const std::string rows = text.substr(section + heading.size(), end - section - heading.size());
  if (rows == "_None_") return queries;
  std::size_t position = 0;
  while (position < rows.size()) {
    std::size_t next = rows.find("### Query\n", position);
    if (next == std::string::npos) break;
    std::size_t block_end = rows.find("\n\n### Query\n", next);
    if (block_end == std::string::npos) block_end = rows.size();
    const std::string block = rows.substr(next, block_end - next);
    RecentUserQuery query;
    const std::string text_key = "- Text: ";
    const std::string time_key = "\n- Timestamp ms: ";
    const std::size_t text_at = block.find(text_key);
    const std::size_t time_at = block.find(time_key);
    if (text_at == std::string::npos || time_at == std::string::npos) {
      position = block_end;
      continue;
    }
    try {
      query.text = nlohmann::json::parse(
                       block.substr(text_at + text_key.size(), time_at - text_at - text_key.size()))
                       .get<std::string>();
    } catch (const std::exception&) {
      position = block_end;
      continue;
    }
    const std::string stamp = block.substr(time_at + time_key.size());
    query.timestamp_ms = stamp == "null" ? 0 : std::stoll(stamp);
    queries.push_back(query);
    position = block_end;
  }
  return queries;
}

}  // namespace mcode::agent_modules::context_manager
