#include "shared/uuid.h"

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <random>

#include "shared/strings.h"

namespace mcode::shared {
namespace {

std::mt19937_64& Random() {
  static thread_local std::mt19937_64 engine{std::random_device{}()};
  return engine;
}

}  // namespace

std::string NewUuid() {
  std::uint64_t high = Random()();
  std::uint64_t low = Random()();
  unsigned char bytes[16];
  for (int i = 0; i < 8; ++i) bytes[i] = static_cast<unsigned char>((high >> (i * 8)) & 0xFF);
  for (int i = 0; i < 8; ++i) bytes[8 + i] = static_cast<unsigned char>((low >> (i * 8)) & 0xFF);
  bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);  // version 4
  bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);  // variant 10xx

  char out[37];
  std::snprintf(out, sizeof(out),
                "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
                bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14],
                bytes[15]);
  return out;
}

std::string SanitizePathSegment(const std::string& value, const std::string& fallback) {
  std::string out;
  for (char c : Trim(value)) {
    unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' ||
        c == '|' || c == '?' || c == '*') {
      out.push_back('-');
    } else {
      out.push_back(c);
    }
  }
  while (!out.empty() && out.front() == '.') out.erase(0, 1);
  if (out.empty()) out = fallback;
  if (out.size() > 180) out.resize(180);
  return out;
}

}  // namespace mcode::shared
