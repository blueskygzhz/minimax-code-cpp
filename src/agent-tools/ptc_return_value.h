#pragma once

// run_code return values that do not fit the outer result (64 KiB). Mirrors
// packages/harness/src/agent-host/execution/ptc/structured-return.ts and
// return-spill.ts: the value is re-rendered from its JSON tree (long strings
// keep start and end, arrays and objects keep their first and last children,
// then depth is limited), and the whole value can be saved as an artifact.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mcode::agent_tools {

inline constexpr std::int64_t kPtcReturnNoticeReserveBytes = 1024;

struct PtcReturnPathCount {
  std::string path;
  std::int64_t count = 0;
};

struct PtcReturnShortenReport {
  // none: fit as is; structured: re-rendered from the tree; head: only the beginning is kept.
  std::string mode;
  // strings | array_items | object_keys | depth (structured only).
  std::string phase;
  // parse_failed | too_deep | skeleton_over_budget | internal_error (head only).
  std::string head_reason;
  std::optional<std::int64_t> string_limit_bytes;
  std::optional<std::int64_t> array_item_limit;
  std::optional<std::int64_t> object_key_limit;
  std::optional<std::int64_t> depth_limit;
  std::int64_t cut_strings = 0;
  std::int64_t cut_chars = 0;
  std::int64_t omitted_items = 0;
  std::int64_t omitted_keys = 0;
  std::int64_t collapsed_values = 0;
  std::int64_t embedded_json = 0;
  std::vector<PtcReturnPathCount> cut_string_paths;
  std::vector<PtcReturnPathCount> omitted_item_paths;
  std::vector<PtcReturnPathCount> omitted_key_paths;
  std::vector<PtcReturnPathCount> collapsed_paths;
};

struct PtcReturnShortenResult {
  std::string text;
  PtcReturnShortenReport report;
};

// Shortens `value_json` (the guest's JSON.stringify of the return value) to at most
// `budget_bytes` UTF-8 bytes. Never throws; anything unexpected keeps the beginning.
PtcReturnShortenResult ShortenPtcReturnValue(const std::string& value_json,
                                             std::int64_t budget_bytes);

// Keeps the beginning of `value` within `maximum_bytes`, never splitting a character.
std::string TruncateUtf8(const std::string& value, std::int64_t maximum_bytes);

// Result of saving the whole value: the artifact reference, or the reason it failed.
struct PtcReturnSpill {
  std::string path;
  std::string error;
};

// Note after a shortened return value (return-spill.ts ptcReturnTruncationNotice).
// `spill` is null when no artifact writer is wired; `report` is null for head-only notes.
std::string PtcReturnTruncationNotice(std::int64_t shown_bytes, std::int64_t total_bytes,
                                      const PtcReturnSpill* spill,
                                      const PtcReturnShortenReport* report);

}  // namespace mcode::agent_tools
