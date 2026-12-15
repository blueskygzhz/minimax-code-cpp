#pragma once

// JSON-lines helpers used by the session ledger and the event log. The format
// matches the runtime artifacts: one JSON value per line, UTF-8, LF.

#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace mcode::shared {

// Appends one compact JSON value plus '\n'. Creates parent directories.
bool AppendJsonLine(const std::filesystem::path& file, const nlohmann::json& value,
                    std::string& error);

// Reads every non-empty line. Malformed lines are skipped and reported through
// `error` (first problem wins); the valid lines are still returned.
std::vector<nlohmann::json> ReadJsonLines(const std::filesystem::path& file, std::string& error);

// Reads a canonical JSONL file without skipping malformed or blank lines. Returns false and
// clears `values` on the first malformed line or read failure. A missing file is an empty file.
bool ReadJsonLinesStrict(const std::filesystem::path& file,
                         std::vector<nlohmann::json>& values, std::string& error);

// Writes a file atomically (temporary file + rename). Creates parent directories.
bool WriteFileAtomic(const std::filesystem::path& file, const std::string& content,
                     std::string& error);

}  // namespace mcode::shared
