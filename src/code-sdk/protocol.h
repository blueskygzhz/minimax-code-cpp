#pragma once

// Event-line parsing and validation for `--output-format stream-json`
// (schemaVersion 1). Mirrors packages/code-sdk/src/protocol.ts.

#include <string>

#include <nlohmann/json.hpp>

#include "code-sdk/errors.h"

namespace mcode::sdk {

inline constexpr int kSupportedSchemaVersion = 1;

// Parses one stdout line. Returns false for a blank line (`blank` set) and
// throws Error(kProtocol) for a violation of the shared envelope.
bool ParseEventLine(const std::string& line, nlohmann::json& event, bool& blank);

// Merges one `item.*` event into `items` (keyed by item id, insertion ordered).
// `last_message_id` receives the id of an agent_message item.
void MergeItemEvent(const nlohmann::json& event, std::vector<ThreadItem>& items,
                    std::string& last_message_id);

// Reads `exec.completed.result` into `out`; throws Error(kProtocol) on a
// malformed result.
ExecResult ParseExecResult(const nlohmann::json& result);

}  // namespace mcode::sdk
