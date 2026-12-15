#pragma once

// Bounded fingerprints for tool observations. Volatile transport arguments
// (timeouts, display descriptions) do not define action identity, matching
// packages/agent-modules/runaway-guard/src/fingerprint.ts.

#include <cstddef>
#include <string>

#include <nlohmann/json.hpp>

namespace mcode::agent_modules::runaway_guard {

std::string ActionKey(const std::string& tool_name, const nlohmann::json& arguments,
                      std::size_t max_bytes);

std::string ResultKey(const std::string& result_text, bool is_error);

std::string ErrorFamily(const std::string& tool_name, const std::string& error_text);

}  // namespace mcode::agent_modules::runaway_guard
