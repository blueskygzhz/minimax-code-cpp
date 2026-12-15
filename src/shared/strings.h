#pragma once

// Small string helpers shared by every layer. Kept dependency-free so the
// protocol, config and tool layers do not pull in JSON or the filesystem.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mcode::shared {

std::string Trim(const std::string& value);
std::string TrimLeft(const std::string& value);
std::string TrimRight(const std::string& value);
std::string ToLower(const std::string& value);

bool StartsWith(const std::string& value, const std::string& prefix);
bool EndsWith(const std::string& value, const std::string& suffix);
bool Contains(const std::string& value, const std::string& needle);

// Splits on every occurrence of `separator`; empty pieces are kept.
std::vector<std::string> Split(const std::string& value, char separator);

// Joins `parts` with `separator`.
std::string Join(const std::vector<std::string>& parts, const std::string& separator);

std::string ReplaceAll(const std::string& value, const std::string& from,
                       const std::string& to);

// Formats a byte count as "1.5KB", matching pi's formatSize().
std::string FormatSize(std::size_t bytes);

// Parses a duration such as "30s", "2m", "500ms" or "1h" into milliseconds.
// Returns false when the text is not a positive duration.
bool ParseDurationMs(const std::string& text, std::int64_t& out);

}  // namespace mcode::shared
