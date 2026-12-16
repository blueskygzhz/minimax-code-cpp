#pragma once

// The segment checkpoint protocol (coordinator-text/segment-compaction.ts and
// algorithm/output-parser.ts): the checkpoint's system prompt, the host control message that
// ends the request, and the strict parser of the answer. Texts come from tables/segment_texts.inc,
// generated from the reference (tables/gen_segment_texts.js).

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace mcode::agent_modules::segment_compaction {

// The five summary headings, in protocol order.
const std::vector<std::string>& SummaryHeadings();

// The system prompt of an isolated checkpoint request (SEGMENT_PROTOCOL).
const std::string& SegmentProtocol();

// One line of the message index the compactor cites by number.
struct ControlIndexLine {
  int number = 0;
  // "user" or "coordinator" (the protocol's label is "bunny"), or "report".
  std::string role;
  std::string text;
};

struct ControlInput {
  std::vector<ControlIndexLine> index;
  std::int64_t summary_budget_tokens = 0;
};

// buildSegmentControlText. The ledger, spaces and attachment lists are empty in this port
// (no ledger, spaces or assets exist here), so they render as the empty marker.
std::string BuildControlText(const ControlInput& input);

// buildSegmentSharedPrefixControlText: the protocol wrapper carried as the one appended control
// message when a checkpoint reuses the main request's system prompt, tools and message prefix.
std::string BuildSharedPrefixControlText(const ControlInput& input);

// The sections of an answer, in protocol order, with their trimmed bodies.
struct CheckpointSection {
  std::string heading;
  std::string body;
};

// A ledger_delta line, parsed and validated; the message number is `source`.
struct LedgerOperation {
  std::string op;  // add | update | close
  std::string kind;
  std::string scope;
  std::string text;
  std::string replaces;
  std::string entry_id;
  std::string reason;
  std::string note;
  std::optional<std::int64_t> source;
};

struct MediaDescription {
  std::string asset_id;
  std::int64_t source = 0;
  std::string description;
  bool seen = false;
};

struct ParsedCheckpoint {
  std::vector<CheckpointSection> sections;
  std::vector<LedgerOperation> ledger;
  std::vector<MediaDescription> media;
};

// Thrown when the answer broke the protocol; the whole result is discarded. The message names
// the broken rule and nothing the answer wrote.
class SegmentFormatError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Strict parser: any deviation (missing, reordered, duplicated or empty sections, stray text,
// malformed JSON lines, unknown operations) throws. The one tolerated slip is output that stops
// right after opening an empty media block.
ParsedCheckpoint ParseCheckpoint(const std::string& text);

}  // namespace mcode::agent_modules::segment_compaction
