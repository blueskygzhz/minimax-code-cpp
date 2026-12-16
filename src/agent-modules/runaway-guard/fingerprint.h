#pragma once

// Bounded fingerprints for tool observations. Volatile transport arguments
// (timeouts, display descriptions) do not define action identity, matching
// packages/agent-modules/runaway-guard/src/fingerprint.ts.

#include <array>
#include <cstddef>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace mcode::agent_modules::runaway_guard {

using Secret = std::array<unsigned char, 32>;

Secret NewSecret();

std::optional<std::string> ActionKey(const Secret& secret, const std::string& tool_name,
                                     const nlohmann::json& arguments, std::size_t max_bytes);

std::optional<std::string> ResultKey(const Secret& secret, const std::string& result_text,
                                     bool is_error);

std::optional<std::string> ErrorFamily(const Secret& secret, const std::string& tool_name,
                                       const std::string& error_text,
                                       const std::string& error_code,
                                       const std::string& action_key);

}  // namespace mcode::agent_modules::runaway_guard
