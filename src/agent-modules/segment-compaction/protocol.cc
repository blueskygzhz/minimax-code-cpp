#include "agent-modules/segment-compaction/protocol.h"

#include <cctype>
#include <cmath>
#include <set>

#include <nlohmann/json.hpp>

#include "shared/strings.h"

namespace mcode::agent_modules::segment_compaction {
namespace {

#include "tables/segment_texts.inc"

// The reference's length limit for one text field (UTF-16 units there; code points here).
constexpr std::size_t kMaxTextCodePoints = 4000;
constexpr std::size_t kIndexPreviewCodePoints = 240;
const char kEllipsis[] = "\xE2\x80\xA6";  // U+2026

std::size_t CodePointCount(const std::string& text) {
  std::size_t count = 0;
  for (unsigned char c : text) {
    if ((c & 0xC0) != 0x80) ++count;
  }
  return count;
}

// The first `count` code points of `text`.
std::string CodePointPrefix(const std::string& text, std::size_t count) {
  std::size_t seen = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) {
      if (seen == count) return text.substr(0, i);
      ++seen;
    }
  }
  return text;
}

// oneLine of the reference: whitespace runs become one space, then the text is cut to
// `max_chars` with an ellipsis when it is longer.
std::string OneLine(const std::string& text, std::size_t max_chars) {
  std::string flat;
  bool pending_space = false;
  for (char c : text) {
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
      pending_space = true;
      continue;
    }
    if (pending_space && !flat.empty()) flat += ' ';
    pending_space = false;
    flat += c;
  }
  if (CodePointCount(flat) <= max_chars) return flat;
  return CodePointPrefix(flat, max_chars - 1) + kEllipsis;
}

std::string Lines(const std::vector<std::string>& lines) {
  return shared::Join(lines, "\n");
}

std::vector<std::string> LedgerLinesOrNone() { return {kSegmentNone}; }

std::string RenderIndexLine(const ControlIndexLine& line) {
  std::string label = line.role;
  if (line.role == "coordinator") label = "bunny";  // the protocol's name for the coordinator
  return "[" + std::to_string(line.number) + "] " + label + ": " +
         OneLine(line.text, kIndexPreviewCodePoints);
}

// ---- Parser -----------------------------------------------------------------

const std::string kLedgerOpen = std::string("<") + kSegmentLedgerBlock + ">";
const std::string kLedgerClose = std::string("</") + kSegmentLedgerBlock + ">";
const std::string kMediaOpen = std::string("<") + kSegmentMediaBlock + ">";
const std::string kMediaClose = std::string("</") + kSegmentMediaBlock + ">";

const std::set<std::string> kLedgerKinds = {"correction", "constraint", "open_question",
                                            "context_gap"};
const std::set<std::string> kCloseReasons = {"done", "answered", "withdrawn"};

[[noreturn]] void Fail(const std::string& rule) { throw SegmentFormatError(rule); }

std::string ReplaceLineEndings(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r') {
      out += '\n';
      if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
    } else {
      out += text[i];
    }
  }
  return out;
}

std::vector<CheckpointSection> ParseSections(const std::string& head) {
  struct Raw {
    std::string heading;
    std::vector<std::string> body;
  };
  std::vector<Raw> sections;
  for (const std::string& line : shared::Split(shared::Trim(head), '\n')) {
    if (shared::StartsWith(line, "## ") && line.size() > 3) {
      sections.push_back(Raw{shared::Trim(line.substr(3)), {}});
      continue;
    }
    if (sections.empty()) {
      if (!shared::Trim(line).empty()) Fail("text before the first section");
      continue;
    }
    sections.back().body.push_back(line);
  }
  const std::vector<std::string>& headings = SummaryHeadings();
  if (sections.size() != headings.size()) Fail("summary must have exactly five sections");
  std::vector<CheckpointSection> out;
  for (std::size_t i = 0; i < sections.size(); ++i) {
    if (sections[i].heading != headings[i]) {
      Fail("section " + std::to_string(i + 1) + " heading is wrong");
    }
    const std::string body = shared::Trim(shared::Join(sections[i].body, "\n"));
    if (body.empty()) Fail("section \"" + sections[i].heading + "\" is empty");
    out.push_back(CheckpointSection{sections[i].heading, body});
  }
  return out;
}

// The text between two tags with the one newline the reference's `\n?` groups allow on each side.
std::string TrimOneNewlineEachSide(std::string body) {
  if (!body.empty() && body.front() == '\n') body.erase(0, 1);
  if (!body.empty() && body.back() == '\n') body.pop_back();
  return body;
}

// Splits the ledger and media blocks. The reference matches a lazy ledger group, so the first
// closing tag that is followed by the media block (and the media block ends the answer) wins.
void ParseBlocks(const std::string& tail, std::string& ledger_body, std::string& media_body) {
  std::string text = shared::Trim(tail);
  if (shared::EndsWith(text, kMediaOpen)) text += "\n" + kMediaClose;
  if (!shared::EndsWith(text, kMediaClose)) Fail("ledger and media blocks are malformed");
  const std::size_t media_close_at = text.size() - kMediaClose.size();
  std::size_t search = kLedgerOpen.size();
  while (true) {
    const std::size_t close = text.find(kLedgerClose, search);
    if (close == std::string::npos) Fail("ledger and media blocks are malformed");
    std::size_t after = close + kLedgerClose.size();
    while (after < text.size() && std::isspace(static_cast<unsigned char>(text[after]))) ++after;
    if (text.compare(after, kMediaOpen.size(), kMediaOpen) == 0) {
      const std::size_t media_begin = after + kMediaOpen.size();
      if (media_begin <= media_close_at) {
        ledger_body = TrimOneNewlineEachSide(
            text.substr(kLedgerOpen.size(), close - kLedgerOpen.size()));
        media_body = TrimOneNewlineEachSide(
            text.substr(media_begin, media_close_at - media_begin));
        return;
      }
    }
    search = close + 1;
  }
}

std::vector<std::string> BlockLines(const std::string& body) {
  std::vector<std::string> lines;
  for (const std::string& raw : shared::Split(body, '\n')) {
    const std::string line = shared::Trim(raw);
    if (!line.empty()) lines.push_back(line);
  }
  return lines;
}

nlohmann::json ParseObject(const std::string& line, const std::string& label) {
  nlohmann::json value;
  try {
    value = nlohmann::json::parse(line);
  } catch (const nlohmann::json::exception&) {
    Fail(label + " is not JSON");
  }
  if (!value.is_object()) Fail(label + " is not an object");
  return value;
}

void ExpectKeys(const nlohmann::json& value, const std::set<std::string>& allowed,
                const std::string& label) {
  for (auto it = value.begin(); it != value.end(); ++it) {
    if (allowed.count(it.key()) == 0) Fail(label + " has an unexpected field");
  }
}

std::string RequireText(const nlohmann::json& value, const std::string& label) {
  if (!value.is_string()) Fail(label + " text is invalid");
  const std::string text = value.get<std::string>();
  if (shared::Trim(text).empty() || CodePointCount(text) > kMaxTextCodePoints) {
    Fail(label + " text is invalid");
  }
  return shared::Trim(text);
}

std::int64_t RequireSource(const nlohmann::json& value, const std::string& label) {
  if (!value.is_number()) Fail(label + " source must be a message number");
  const double number = value.get<double>();
  if (!(number >= 1) || std::floor(number) != number || number > 9007199254740991.0) {
    Fail(label + " source must be a message number");
  }
  return static_cast<std::int64_t>(number);
}

bool IsValidScope(const std::string& kind, const std::string& scope) {
  if (kind == "context_gap") {
    // /^space:\S+$/
    const std::string prefix = "space:";
    if (!shared::StartsWith(scope, prefix) || scope.size() == prefix.size()) return false;
    for (std::size_t i = prefix.size(); i < scope.size(); ++i) {
      if (std::isspace(static_cast<unsigned char>(scope[i]))) return false;
    }
    return true;
  }
  return scope == "global";
}

LedgerOperation ParseLedgerLine(const std::string& line, std::size_t index) {
  const std::string label = "ledger line " + std::to_string(index + 1);
  const nlohmann::json value = ParseObject(line, label);
  if (!value.contains("op") || !value["op"].is_string()) Fail(label + " op is unknown");
  const std::string op = value["op"].get<std::string>();
  LedgerOperation out;
  out.op = op;
  if (op == "add") {
    ExpectKeys(value, {"op", "kind", "scope", "text", "replaces", "source"}, label);
    if (!value.contains("kind") || !value["kind"].is_string() ||
        kLedgerKinds.count(value["kind"].get<std::string>()) == 0) {
      Fail(label + " kind is unknown");
    }
    out.kind = value["kind"].get<std::string>();
    std::string scope = "global";
    if (value.contains("scope")) {
      if (!value["scope"].is_string() || !IsValidScope(out.kind, value["scope"].get<std::string>())) {
        Fail(label + " scope is invalid");
      }
      scope = value["scope"].get<std::string>();
    }
    out.scope = scope;
    if (value.contains("replaces") && out.kind != "correction") {
      Fail(label + " replaces is only for corrections");
    }
    out.text = RequireText(value.contains("text") ? value["text"] : nlohmann::json(), label);
    if (value.contains("replaces")) out.replaces = RequireText(value["replaces"], label);
    out.source = RequireSource(value.contains("source") ? value["source"] : nlohmann::json(), label);
    return out;
  }
  if (op == "update") {
    ExpectKeys(value, {"op", "id", "text", "source"}, label);
    out.entry_id = RequireText(value.contains("id") ? value["id"] : nlohmann::json(), label);
    out.text = RequireText(value.contains("text") ? value["text"] : nlohmann::json(), label);
    out.source = RequireSource(value.contains("source") ? value["source"] : nlohmann::json(), label);
    return out;
  }
  if (op == "close") {
    ExpectKeys(value, {"op", "id", "reason", "note", "source"}, label);
    if (!value.contains("reason") || !value["reason"].is_string() ||
        kCloseReasons.count(value["reason"].get<std::string>()) == 0) {
      Fail(label + " close reason is unknown");
    }
    out.reason = value["reason"].get<std::string>();
    out.entry_id = RequireText(value.contains("id") ? value["id"] : nlohmann::json(), label);
    // A blank note is no note: it must not void the whole checkpoint.
    if (value.contains("note") && !(value["note"].is_string() && value["note"].get<std::string>().empty())) {
      out.note = RequireText(value["note"], label);
    }
    if (value.contains("source")) out.source = RequireSource(value["source"], label);
    return out;
  }
  Fail(label + " op is unknown");
}

MediaDescription ParseMediaLine(const std::string& line, std::size_t index) {
  const std::string label = "media line " + std::to_string(index + 1);
  const nlohmann::json value = ParseObject(line, label);
  ExpectKeys(value, {"asset", "source", "description", "seen"}, label);
  if (!value.contains("seen") || !value["seen"].is_boolean()) {
    Fail(label + " seen must be a boolean");
  }
  MediaDescription out;
  out.description = RequireText(value.contains("description") ? value["description"] : nlohmann::json(), label);
  out.seen = value["seen"].get<bool>();
  if (!out.seen && !shared::StartsWith(out.description, kSegmentUnseenMediaPrefix)) {
    Fail(label + " must say the content was not seen");
  }
  out.asset_id = RequireText(value.contains("asset") ? value["asset"] : nlohmann::json(), label);
  out.source = RequireSource(value.contains("source") ? value["source"] : nlohmann::json(), label);
  return out;
}

}  // namespace

const std::vector<std::string>& SummaryHeadings() {
  static const std::vector<std::string> headings = {kSummaryHeading0, kSummaryHeading1,
                                                    kSummaryHeading2, kSummaryHeading3,
                                                    kSummaryHeading4};
  return headings;
}

const std::string& SegmentProtocol() {
  static const std::string protocol = kSegmentProtocol;
  return protocol;
}

std::string BuildControlText(const ControlInput& input) {
  std::vector<std::string> lines;
  lines.push_back(kControlHeader);
  lines.push_back("");
  lines.push_back("交接摘要的篇幅上限：约 " + std::to_string(input.summary_budget_tokens) +
                  " token（中文大致 1 个汉字 1 token）。超出的部分宿主从正文末尾截断，只有“检索线索”一节会保留下来。");
  lines.push_back("");
  lines.push_back("现行账本条目（可以 close 或 update）：");
  for (const std::string& line : LedgerLinesOrNone()) lines.push_back(line);
  lines.push_back("");
  lines.push_back("已写入、还没进交接头的账本条目（不要再新增它们）：");
  for (const std::string& line : LedgerLinesOrNone()) lines.push_back(line);
  lines.push_back("");
  lines.push_back("context_gap 的 scope 只能用下面这些事项的 ID（没有就不要写 context_gap）：");
  for (const std::string& line : LedgerLinesOrNone()) lines.push_back(line);
  lines.push_back("");
  lines.push_back("附件（每个写一行媒体描述）：");
  for (const std::string& line : LedgerLinesOrNone()) lines.push_back(line);
  lines.push_back("");
  lines.push_back("消息索引：");
  if (input.index.empty()) {
    lines.push_back(kSegmentNone);
  } else {
    for (const ControlIndexLine& line : input.index) lines.push_back(RenderIndexLine(line));
  }
  return Lines(lines);
}

std::string BuildSharedPrefixControlText(const ControlInput& input) {
  return Lines({kSegmentSharedPrefixPreamble, "", "<checkpoint-protocol>", SegmentProtocol(),
                "</checkpoint-protocol>", "", BuildControlText(input), "",
                kSegmentSharedPrefixTrailer});
}

ParsedCheckpoint ParseCheckpoint(const std::string& text) {
  const std::string normalized = shared::Trim(ReplaceLineEndings(text));
  const std::size_t ledger_start = normalized.find(kLedgerOpen);
  if (ledger_start == std::string::npos) Fail("ledger block is missing");
  ParsedCheckpoint parsed;
  parsed.sections = ParseSections(normalized.substr(0, ledger_start));
  std::string ledger_body;
  std::string media_body;
  ParseBlocks(normalized.substr(ledger_start), ledger_body, media_body);
  std::size_t index = 0;
  for (const std::string& line : BlockLines(ledger_body)) {
    parsed.ledger.push_back(ParseLedgerLine(line, index++));
  }
  index = 0;
  for (const std::string& line : BlockLines(media_body)) {
    parsed.media.push_back(ParseMediaLine(line, index++));
  }
  return parsed;
}

}  // namespace mcode::agent_modules::segment_compaction
