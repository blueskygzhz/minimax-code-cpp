#include "agent-modules/runaway-guard/fingerprint.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <stdexcept>
#include <string_view>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

namespace mcode::agent_modules::runaway_guard {
namespace {

constexpr std::size_t kMaxResultBytes = 4096;
constexpr std::size_t kMaxErrorFamilyBytes = 200;
constexpr std::size_t kMaxSerializeDepth = 32;
constexpr std::size_t kMaxObjectKeys = 1024;

std::optional<std::string> HmacSha256(const Secret& secret, std::string_view value) {
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int digest_size = 0;
  if (HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
           reinterpret_cast<const unsigned char*>(value.data()), value.size(), digest,
           &digest_size) == nullptr ||
      digest_size != 32) {
    return std::nullopt;
  }

  static constexpr char kHex[] = "0123456789abcdef";
  std::string encoded;
  encoded.reserve(digest_size * 2);
  for (unsigned int i = 0; i < digest_size; ++i) {
    encoded.push_back(kHex[digest[i] >> 4]);
    encoded.push_back(kHex[digest[i] & 0x0f]);
  }
  return encoded;
}

bool Append(std::string_view value, std::size_t max_bytes, std::string& output) {
  if (value.size() > max_bytes - std::min(max_bytes, output.size())) return false;
  output.append(value.data(), value.size());
  return true;
}

bool WriteString(std::string_view value, std::size_t max_bytes, std::string& output) {
  if (!Append("\"", max_bytes, output)) return false;
  static constexpr char kHex[] = "0123456789abcdef";
  for (unsigned char c : value) {
    switch (c) {
      case '"':
        if (!Append("\\\"", max_bytes, output)) return false;
        break;
      case '\\':
        if (!Append("\\\\", max_bytes, output)) return false;
        break;
      case '\b':
        if (!Append("\\b", max_bytes, output)) return false;
        break;
      case '\f':
        if (!Append("\\f", max_bytes, output)) return false;
        break;
      case '\n':
        if (!Append("\\n", max_bytes, output)) return false;
        break;
      case '\r':
        if (!Append("\\r", max_bytes, output)) return false;
        break;
      case '\t':
        if (!Append("\\t", max_bytes, output)) return false;
        break;
      default:
        if (c < 0x20) {
          char escaped[] = {'\\', 'u', '0', '0', kHex[c >> 4], kHex[c & 0x0f]};
          if (!Append(std::string_view(escaped, sizeof(escaped)), max_bytes, output)) return false;
        } else if (!Append(std::string_view(reinterpret_cast<const char*>(&c), 1), max_bytes,
                           output)) {
          return false;
        }
    }
  }
  return Append("\"", max_bytes, output);
}

bool WriteStableValue(const nlohmann::json& value, std::size_t max_bytes,
                      std::string& output, std::size_t depth);

bool WriteStableObject(const nlohmann::json& value, std::size_t max_bytes,
                       std::string& output, std::size_t depth) {
  if (!Append("{", max_bytes, output)) return false;
  bool first = true;
  std::size_t key_count = 0;
  for (auto it = value.begin(); it != value.end(); ++it) {
    const std::string& key = it.key();
    if (key == "timeout" || key == "timeout_ms" || key == "description") continue;
    if (++key_count > kMaxObjectKeys) return false;
    if (!first && !Append(",", max_bytes, output)) return false;
    first = false;
    if (!WriteString(key, max_bytes, output) || !Append(":", max_bytes, output) ||
        !WriteStableValue(it.value(), max_bytes, output, depth + 1)) {
      return false;
    }
  }
  return Append("}", max_bytes, output);
}

bool WriteStableArray(const nlohmann::json& value, std::size_t max_bytes,
                      std::string& output, std::size_t depth) {
  if (!Append("[", max_bytes, output)) return false;
  for (std::size_t i = 0; i < value.size(); ++i) {
    if (i > 0 && !Append(",", max_bytes, output)) return false;
    if (!WriteStableValue(value[i], max_bytes, output, depth + 1)) return false;
  }
  return Append("]", max_bytes, output);
}

bool WriteStableValue(const nlohmann::json& value, std::size_t max_bytes,
                      std::string& output, std::size_t depth) {
  if (depth > kMaxSerializeDepth || value.is_discarded() || value.is_binary()) return false;
  if (value.is_string()) return WriteString(value.get_ref<const std::string&>(), max_bytes, output);
  if (value.is_object()) return WriteStableObject(value, max_bytes, output, depth);
  if (value.is_array()) return WriteStableArray(value, max_bytes, output, depth);
  if (value.is_number_float() && !std::isfinite(value.get<double>())) return false;

  const std::string scalar = value.dump();
  return Append(scalar, max_bytes, output);
}

std::optional<std::string> StableArguments(const nlohmann::json& arguments,
                                           std::size_t max_bytes) {
  if (max_bytes == 0) return std::nullopt;
  std::string serialized;
  serialized.reserve(std::min<std::size_t>(max_bytes, 1024));
  if (!WriteStableValue(arguments, max_bytes, serialized, 0)) return std::nullopt;
  return serialized;
}

std::string_view TrimView(const std::string& value) {
  std::size_t begin = 0;
  std::size_t end = value.size();
  auto is_space = [](char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
  };
  while (begin < end && is_space(value[begin])) ++begin;
  while (end > begin && is_space(value[end - 1])) --end;
  return std::string_view(value.data() + begin, end - begin);
}

}  // namespace

Secret NewSecret() {
  Secret secret{};
  if (RAND_bytes(secret.data(), static_cast<int>(secret.size())) != 1) {
    throw std::runtime_error("runaway guard could not initialize its HMAC secret");
  }
  return secret;
}

std::optional<std::string> ActionKey(const Secret& secret, const std::string& tool_name,
                                     const nlohmann::json& arguments, std::size_t max_bytes) {
  const std::optional<std::string> serialized = StableArguments(arguments, max_bytes);
  if (!serialized) return std::nullopt;
  std::string material = "action:";
  material += tool_name;
  material.push_back('\x1f');
  material += *serialized;
  return HmacSha256(secret, material);
}

std::optional<std::string> ResultKey(const Secret& secret, const std::string& result_text,
                                     bool is_error) {
  const std::string_view normalized = TrimView(result_text);
  if (normalized.size() > kMaxResultBytes) return std::nullopt;
  std::string material = is_error ? "error:" : "ok:";
  material.append(normalized.data(), normalized.size());
  return HmacSha256(secret, material);
}

std::optional<std::string> ErrorFamily(const Secret& secret, const std::string& tool_name,
                                       const std::string& error_text,
                                       const std::string& error_code,
                                       const std::string& action_key) {
  std::string family;
  if (!error_code.empty() && error_code.size() <= 128) {
    family = "code:" + error_code;
  } else {
    if (error_text.empty() || error_text.size() > 4096) return std::nullopt;
    std::string normalized;
    normalized.reserve(error_text.size());
    bool pending_space = false;
    for (unsigned char c : error_text) {
      if (std::isspace(c) != 0) {
        pending_space = !normalized.empty();
        continue;
      }
      if (pending_space) normalized.push_back(' ');
      pending_space = false;
      normalized.push_back(static_cast<char>(std::tolower(c)));
    }
    if (normalized.empty()) return std::nullopt;

    auto contains = [&normalized](std::string_view token) {
      return normalized.find(token) != std::string::npos;
    };
    auto has_status = [&normalized](std::string_view code) {
      std::size_t position = normalized.find(code);
      while (position != std::string::npos) {
        const auto is_word = [](unsigned char c) {
          return std::isalnum(c) != 0 || c == '_';
        };
        const bool left_boundary =
            position == 0 || !is_word(static_cast<unsigned char>(normalized[position - 1]));
        const std::size_t end = position + code.size();
        const bool right_boundary =
            end == normalized.size() || !is_word(static_cast<unsigned char>(normalized[end]));
        if (left_boundary && right_boundary) return true;
        position = normalized.find(code, position + 1);
      }
      return false;
    };

    std::string category;
    if (contains("timeout") || contains("timed out") || contains("deadline exceeded")) {
      category = "timeout";
    } else {
      const std::size_t rate = normalized.find("rate");
      const std::size_t limit = rate == std::string::npos ? std::string::npos
                                                           : normalized.find("limit", rate + 4);
      if ((limit != std::string::npos && limit - rate <= 5) ||
          contains("too many requests") || has_status("429")) {
        category = "rate_limit";
      } else if (contains("network") || contains("econn") || contains("socket") ||
                 contains("dns") || contains("connection reset")) {
        category = "network";
      } else if (contains("unauth") || contains("invalid api key") || has_status("401")) {
        category = "auth";
      } else if (contains("permission") || contains("forbidden") ||
                 contains("access denied") || has_status("403")) {
        category = "permission";
      } else if (contains("not found") || contains("enoent") || has_status("404")) {
        category = "not_found";
      } else if (contains("invalid argument") || contains("validation failed") ||
                 contains("bad request") || has_status("400")) {
        category = "invalid_argument";
      } else if (contains("exit code") || contains("non-zero") ||
                 contains("process failed")) {
        category = "process_exit";
      }
    }
    family = category.empty() ? "text:" + normalized.substr(0, 1024)
                              : "category:" + category;
  }

  std::string material = "error-family:";
  material += tool_name;
  material.push_back('\x1f');
  material += family;
  material.push_back('\x1f');
  material += "action:";
  material += action_key.empty() ? "null" : action_key;
  return HmacSha256(secret, material);
}

}  // namespace mcode::agent_modules::runaway_guard
