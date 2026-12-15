#include "agent-modules/context-manager/unicode_classes.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace mcode::agent_modules::context_manager::unicode {
namespace {

struct CodePointRange {
  std::uint32_t first;
  std::uint32_t last;
};

#include "tables/unicode_tables.inc"

constexpr char32_t kReplacement = 0xFFFD;

template <std::size_t N>
bool InRanges(const CodePointRange (&ranges)[N], char32_t code_point) {
  const auto it = std::upper_bound(
      ranges, ranges + N, static_cast<std::uint32_t>(code_point),
      [](std::uint32_t value, const CodePointRange& range) { return value < range.first; });
  if (it == ranges) return false;
  const CodePointRange& range = *(it - 1);
  return static_cast<std::uint32_t>(code_point) <= range.last;
}

}  // namespace

bool IsUpper(char32_t code_point) { return InRanges(kLu, code_point); }
bool IsLower(char32_t code_point) { return InRanges(kLl, code_point); }
bool IsTitle(char32_t code_point) { return InRanges(kLt, code_point); }
bool IsModifierLetter(char32_t code_point) { return InRanges(kLm, code_point); }
bool IsOtherLetter(char32_t code_point) { return InRanges(kLo, code_point); }
bool IsMark(char32_t code_point) { return InRanges(kM, code_point); }
bool IsNumber(char32_t code_point) { return InRanges(kN, code_point); }

bool IsLetter(char32_t code_point) {
  return IsUpper(code_point) || IsLower(code_point) || IsTitle(code_point) ||
         IsModifierLetter(code_point) || IsOtherLetter(code_point);
}

DecodedText DecodeUtf8(const std::string& text) {
  DecodedText decoded;
  std::size_t i = 0;
  while (i < text.size()) {
    const auto lead = static_cast<unsigned char>(text[i]);
    std::size_t length = 0;
    char32_t value = 0;
    if (lead < 0x80) {
      length = 1;
      value = lead;
    } else if (lead >= 0xC2 && lead <= 0xDF) {
      length = 2;
      value = lead & 0x1F;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
      length = 3;
      value = lead & 0x0F;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
      length = 4;
      value = lead & 0x07;
    }
    bool valid = length > 0 && i + length <= text.size();
    for (std::size_t k = 1; valid && k < length; ++k) {
      const auto continuation = static_cast<unsigned char>(text[i + k]);
      if ((continuation & 0xC0) != 0x80) {
        valid = false;
        break;
      }
      value = (value << 6) | (continuation & 0x3F);
    }
    if (valid && length == 3 && (value < 0x800 || (value >= 0xD800 && value <= 0xDFFF))) {
      valid = false;
    }
    if (valid && length == 4 && (value < 0x10000 || value > 0x10FFFF)) valid = false;
    if (!valid) {
      value = kReplacement;
      length = 1;
    }
    decoded.code_points.push_back(value);
    decoded.offsets.push_back(i);
    i += length;
  }
  decoded.offsets.push_back(text.size());
  return decoded;
}

bool IsJsWhitespace(char32_t c) {
  // ECMAScript WhiteSpace and LineTerminator (verified against /\s/u).
  if (c >= 0x9 && c <= 0xd) return true;
  switch (c) {
    case 0x20:
    case 0xa0:
    case 0x1680:
    case 0x2028:
    case 0x2029:
    case 0x202f:
    case 0x205f:
    case 0x3000:
    case 0xfeff:
      return true;
    default:
      return c >= 0x2000 && c <= 0x200a;
  }
}

}  // namespace mcode::agent_modules::context_manager::unicode
