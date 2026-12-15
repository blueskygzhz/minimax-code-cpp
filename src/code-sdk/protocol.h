#pragma once

// Event-line parsing and validation for `--output-format stream-json`
// (schemaVersion 1). Mirrors packages/code-sdk/src/protocol.ts.

#include <map>
#include <string>

#include <nlohmann/json.hpp>

#include "code-sdk/errors.h"

namespace mcode::sdk {

inline constexpr int kSupportedSchemaVersion = 1;

// Parses one stdout line. Returns false for a blank line (`blank` set) and
// throws Error(kProtocol) for a violation of the shared envelope.
bool ParseEventLine(const std::string& line, nlohmann::json& event, bool& blank);

struct ItemSnapshotState {
  std::string type;
  std::string snapshot;
  bool completed = false;
};

// Merges one `item.*` event into `items` (keyed by item id, insertion ordered).
// `last_message_id` receives the id of an agent_message item. Returns false for an identical
// repeated `item.updated` snapshot; text deltas are never deduplicated.
bool MergeItemEvent(const nlohmann::json& event, std::vector<ThreadItem>& items,
                    std::string& last_message_id,
                    std::map<std::string, ItemSnapshotState>& snapshots);

// Reads `exec.completed.result` into `out`; throws Error(kProtocol) on a
// malformed result.
ExecResult ParseExecResult(const nlohmann::json& result);

}  // namespace mcode::sdk
