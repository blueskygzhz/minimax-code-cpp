#include "shared/jsonl.h"

#include <cstdio>
#include <fstream>
#include <system_error>

namespace mcode::shared {
namespace fs = std::filesystem;

bool AppendJsonLine(const fs::path& file, const nlohmann::json& value, std::string& error) {
  std::error_code ec;
  if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
  std::ofstream out(file, std::ios::app | std::ios::binary);
  if (!out) {
    error = "cannot open " + file.string() + " for appending";
    return false;
  }
  out << value.dump() << '\n';
  out.flush();
  if (!out) {
    error = "failed to append to " + file.string();
    return false;
  }
  return true;
}

std::vector<nlohmann::json> ReadJsonLines(const fs::path& file, std::string& error) {
  std::vector<nlohmann::json> values;
  std::ifstream in(file, std::ios::binary);
  if (!in) return values;

  std::string line;
  int line_number = 0;
  while (std::getline(in, line)) {
    ++line_number;
    if (line.empty()) continue;
    nlohmann::json value = nlohmann::json::parse(line, nullptr, false);
    if (value.is_discarded()) {
      if (error.empty()) {
        error = "skipped malformed JSON on line " + std::to_string(line_number);
      }
      continue;
    }
    values.push_back(std::move(value));
  }
  return values;
}

bool ReadJsonLinesStrict(const fs::path& file, std::vector<nlohmann::json>& values,
                         std::string& error) {
  values.clear();
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    std::error_code ec;
    if (!fs::exists(file, ec) && !ec) return true;
    error = "cannot read " + file.string();
    return false;
  }

  std::vector<nlohmann::json> parsed;
  std::string line;
  int line_number = 0;
  while (std::getline(in, line)) {
    ++line_number;
    nlohmann::json value = nlohmann::json::parse(line, nullptr, false);
    if (value.is_discarded()) {
      error = "malformed JSON in " + file.string() + " on line " +
              std::to_string(line_number);
      return false;
    }
    parsed.push_back(std::move(value));
  }
  if (in.bad()) {
    error = "failed to read " + file.string();
    return false;
  }
  values = std::move(parsed);
  return true;
}

bool WriteFileAtomic(const fs::path& file, const std::string& content, std::string& error) {
  std::error_code ec;
  if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
  fs::path temporary = file;
  temporary += ".tmp";
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (!out) {
      error = "cannot open " + temporary.string() + " for writing";
      return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out) {
      error = "failed to write " + temporary.string();
      return false;
    }
  }
  fs::rename(temporary, file, ec);
  if (ec) {
    fs::remove(temporary, ec);
    error = "cannot rename " + temporary.string() + " to " + file.string();
    return false;
  }
  return true;
}

}  // namespace mcode::shared
