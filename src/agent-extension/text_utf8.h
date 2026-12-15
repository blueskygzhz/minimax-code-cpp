#pragma once

// UTF-8 text helpers with the JavaScript semantics the reference adapters use
// (code points, `\s` whitespace, `JSON.stringify` of a string). Byte budgets are
// cut on code point boundaries, never inside a sequence.

#include <cstddef>
#include <string>

namespace mcode::agent_extension::utf8 {

// Whole code points from the head while they fit in `budget_bytes`.
std::string TakeStart(const std::string& value, std::size_t budget_bytes);

// Whole code points from the tail while they fit in `budget_bytes`.
std::string TakeEnd(const std::string& value, std::size_t budget_bytes);

// At most `max_bytes`: a longer value keeps its head and ends with U+2026.
std::string TruncateBytes(const std::string& value, std::size_t max_bytes);

// The first `max_points` code points.
std::string CapCodePoints(const std::string& value, std::size_t max_points);

// Every run of JavaScript `\s` becomes one space and the ends are trimmed.
std::string CollapseWhitespace(const std::string& value);

// `JSON.stringify` of a string: quotes, backslashes and control characters escaped.
std::string JsonString(const std::string& value);

}  // namespace mcode::agent_extension::utf8
