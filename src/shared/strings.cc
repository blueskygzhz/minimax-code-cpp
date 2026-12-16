#include "shared/strings.h"

#include <cctype>
#include <cstdio>

namespace mcode::shared {
namespace {

bool IsSpace(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

}  // namespace

std::string TrimLeft(const std::string& value) {
  std::size_t start = 0;
  while (start < value.size() && IsSpace(value[start])) ++start;
  return value.substr(start);
}

std::string TrimRight(const std::string& value) {
  std::size_t end = value.size();
  while (end > 0 && IsSpace(value[end - 1])) --end;
  return value.substr(0, end);
}

std::string Trim(const std::string& value) { return TrimRight(TrimLeft(value)); }

std::string ToLower(const std::string& value) {
  std::string out = value;
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

bool StartsWith(const std::string& value, const std::string& prefix) {
  return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(const std::string& value, const std::string& suffix) {
  return value.size() >= suffix.size() &&
         value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool Contains(const std::string& value, const std::string& needle) {
  return value.find(needle) != std::string::npos;
}

std::vector<std::string> Split(const std::string& value, char separator) {
  std::vector<std::string> parts;
  std::string current;
  for (char c : value) {
    if (c == separator) {
      parts.push_back(current);
      current.clear();
    } else {
      current.push_back(c);
    }
  }
  parts.push_back(current);
  return parts;
}

std::string Join(const std::vector<std::string>& parts, const std::string& separator) {
  std::string out;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) out += separator;
    out += parts[i];
  }
  return out;
}

std::string ReplaceAll(const std::string& value, const std::string& from,
                       const std::string& to) {
  if (from.empty()) return value;
  std::string out;
  std::size_t start = 0;
  while (true) {
    std::size_t found = value.find(from, start);
    if (found == std::string::npos) {
      out.append(value, start, std::string::npos);
      break;
    }
    out.append(value, start, found - start);
    out += to;
    start = found + from.size();
  }
  return out;
}

std::string FormatSize(std::size_t bytes) {
  char buffer[64];
  if (bytes < 1024) {
    std::snprintf(buffer, sizeof(buffer), "%zuB", bytes);
  } else if (bytes < 1024 * 1024) {
    std::snprintf(buffer, sizeof(buffer), "%.1fKB", static_cast<double>(bytes) / 1024.0);
  } else {
    std::snprintf(buffer, sizeof(buffer), "%.1fMB",
                  static_cast<double>(bytes) / (1024.0 * 1024.0));
  }
  return buffer;
}

bool ParseDurationMs(const std::string& text, std::int64_t& out) {
  const std::string value = Trim(text);
  if (value.empty()) return false;
  std::size_t pos = 0;
  while (pos < value.size() && value[pos] >= '0' && value[pos] <= '9') ++pos;
  if (pos == 0) return false;

  const std::string unit = ToLower(value.substr(pos));
  std::int64_t multiplier = 0;
  if (unit.empty() || unit == "ms") {
    multiplier = 1;
  } else if (unit == "s") {
    multiplier = 1000;
  } else if (unit == "m") {
    multiplier = 60 * 1000;
  } else if (unit == "h") {
    multiplier = 60 * 60 * 1000;
  } else {
    return false;
  }

  // Match Number.isSafeInteger after applying the unit multiplier in the TS
  // invocation parser, while checking before multiplication to avoid overflow.
  constexpr std::int64_t kMaxSafeInteger = (1LL << 53) - 1;
  const std::uint64_t max_amount =
      static_cast<std::uint64_t>(kMaxSafeInteger / multiplier);
  std::uint64_t amount = 0;
  for (std::size_t i = 0; i < pos; ++i) {
    const std::uint64_t digit = static_cast<std::uint64_t>(value[i] - '0');
    if (amount > (max_amount - digit) / 10) return false;
    amount = amount * 10 + digit;
  }
  if (amount == 0) return false;
  out = static_cast<std::int64_t>(amount * static_cast<std::uint64_t>(multiplier));
  return true;
}

}  // namespace mcode::shared
