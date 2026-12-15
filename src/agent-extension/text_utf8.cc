#include "agent-extension/text_utf8.h"

#include <cstdint>

namespace mcode::agent_extension::utf8 {

namespace {

const char* const kEllipsis = "\xE2\x80\xA6";  // U+2026, three UTF-8 bytes.

bool IsContinuation(char byte) { return (static_cast<unsigned char>(byte) & 0xC0) == 0x80; }

// Byte length of the code point starting at `start`; a stray continuation byte counts alone.
std::size_t CodePointLength(const std::string& text, std::size_t start) {
  std::size_t end = start + 1;
  while (end < text.size() && IsContinuation(text[end])) ++end;
  return end - start;
}

// Code point of the sequence at `start` (U+FFFD for an invalid byte).
std::uint32_t DecodeCodePoint(const std::string& text, std::size_t start, std::size_t length) {
  const auto byte = [&text](std::size_t i) { return static_cast<unsigned char>(text[i]); };
  if (length == 1) return byte(start) < 0x80 ? byte(start) : 0xFFFD;
  std::uint32_t code = byte(start) & (0xFF >> (length + 1));
  for (std::size_t i = 1; i < length; ++i) code = (code << 6) | (byte(start + i) & 0x3F);
  return code;
}

// The code points JavaScript regular expressions match with `\s`.
bool IsJsWhitespace(std::uint32_t code) {
  if (code == 0x20 || (code >= 0x09 && code <= 0x0D)) return true;
  if (code == 0xA0 || code == 0x1680 || code == 0x2028 || code == 0x2029 || code == 0x202F ||
      code == 0x205F || code == 0x3000 || code == 0xFEFF) {
    return true;
  }
  return code >= 0x2000 && code <= 0x200A;
}

}  // namespace

std::string TakeStart(const std::string& value, std::size_t budget_bytes) {
  std::size_t used = 0;
  std::size_t end = 0;
  while (end < value.size()) {
    const std::size_t bytes = CodePointLength(value, end);
    if (used + bytes > budget_bytes) break;
    used += bytes;
    end += bytes;
  }
  return value.substr(0, end);
}

std::string TakeEnd(const std::string& value, std::size_t budget_bytes) {
  std::size_t used = 0;
  std::size_t start = value.size();
  while (start > 0) {
    std::size_t begin = start - 1;
    while (begin > 0 && IsContinuation(value[begin])) --begin;
    const std::size_t bytes = start - begin;
    if (used + bytes > budget_bytes) break;
    used += bytes;
    start = begin;
  }
  return value.substr(start);
}

std::string TruncateBytes(const std::string& value, std::size_t max_bytes) {
  if (value.size() <= max_bytes) return value;
  const std::size_t ellipsis_bytes = 3;
  if (max_bytes <= ellipsis_bytes) return "";
  return TakeStart(value, max_bytes - ellipsis_bytes) + kEllipsis;
}

std::string CapCodePoints(const std::string& value, std::size_t max_points) {
  std::size_t points = 0;
  for (std::size_t i = 0; i < value.size(); i += CodePointLength(value, i)) {
    if (points == max_points) return value.substr(0, i);
    ++points;
  }
  return value;
}

std::string CollapseWhitespace(const std::string& value) {
  std::string out;
  bool pending_space = false;
  for (std::size_t i = 0; i < value.size();) {
    const std::size_t length = CodePointLength(value, i);
    if (IsJsWhitespace(DecodeCodePoint(value, i, length))) {
      pending_space = !out.empty();
    } else {
      if (pending_space) out.push_back(' ');
      pending_space = false;
      out.append(value, i, length);
    }
    i += length;
  }
  return out;
}

std::string JsonString(const std::string& value) {
  static const char kHex[] = "0123456789abcdef";
  std::string out = "\"";
  for (const char c : value) {
    const auto byte = static_cast<unsigned char>(c);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (byte < 0x20) {
          out += "\\u00";
          out.push_back(kHex[byte >> 4]);
          out.push_back(kHex[byte & 0xF]);
        } else {
          out.push_back(c);
        }
    }
  }
  return out + "\"";
}

}  // namespace mcode::agent_extension::utf8
