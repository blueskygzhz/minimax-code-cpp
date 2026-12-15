#include "agent-modules/runaway-guard/fingerprint.h"

#include <algorithm>
#include <cstdint>
#include <functional>

#include "shared/strings.h"

namespace mcode::agent_modules::runaway_guard {
namespace {

nlohmann::json Normalize(const nlohmann::json& value) {
  if (value.is_object()) {
    nlohmann::json out = nlohmann::json::object();
    for (auto it = value.begin(); it != value.end(); ++it) {
      const std::string& key = it.key();
      if (key == "timeout" || key == "timeout_ms" || key == "description") continue;
      out[key] = Normalize(it.value());
    }
    return out;
  }
  if (value.is_array()) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& item : value) out.push_back(Normalize(item));
    return out;
  }
  return value;
}

std::string Hash(const std::string& text) {
  const std::uint64_t value = std::hash<std::string>{}(text);
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%016llx",
                static_cast<unsigned long long>(value));
  return buffer;
}

}  // namespace

std::string ActionKey(const std::string& tool_name, const nlohmann::json& arguments,
                      std::size_t max_bytes) {
  std::string canonical = Normalize(arguments).dump();
  if (canonical.size() > max_bytes) canonical.resize(max_bytes);
  return tool_name + "\x1f" + canonical;
}

std::string ResultKey(const std::string& result_text, bool is_error) {
  std::string normalized = shared::Trim(result_text);
  if (normalized.size() > 4096) normalized.resize(4096);
  return std::string(is_error ? "error:" : "ok:") + Hash(normalized);
}

std::string ErrorFamily(const std::string& tool_name, const std::string& error_text) {
  std::string first_line = error_text.substr(0, error_text.find('\n'));
  if (first_line.size() > 200) first_line.resize(200);
  // Drop volatile numbers and paths from the family key.
  std::string family;
  for (char c : first_line) {
    if (c >= '0' && c <= '9') continue;
    family.push_back(c);
  }
  return tool_name + "\x1f" + Hash(family);
}

}  // namespace mcode::agent_modules::runaway_guard
