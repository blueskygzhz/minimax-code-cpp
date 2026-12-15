#pragma once

// Unicode classes used by the o200k pre-tokenizer: the general categories
// L (Lu, Ll, Lt, Lm, Lo), M and N, and the ECMAScript \s set. The tables are
// generated from this JavaScript engine's own \p{..} classes
// (tables/unicode_tables.inc, tables/gen_unicode_tables.js).

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mcode::agent_modules::context_manager::unicode {

// A UTF-8 string as code points, with the byte offset of each code point and a
// final entry for the end of the string. Invalid bytes read as U+FFFD, one per byte.
struct DecodedText {
  std::vector<char32_t> code_points;
  std::vector<std::size_t> offsets;
};

DecodedText DecodeUtf8(const std::string& text);

bool IsUpper(char32_t code_point);          // Lu
bool IsLower(char32_t code_point);          // Ll
bool IsTitle(char32_t code_point);          // Lt
bool IsModifierLetter(char32_t code_point);  // Lm
bool IsOtherLetter(char32_t code_point);    // Lo
bool IsMark(char32_t code_point);           // M
bool IsNumber(char32_t code_point);         // N
bool IsLetter(char32_t code_point);         // L = Lu | Ll | Lt | Lm | Lo
bool IsJsWhitespace(char32_t code_point);   // \s

}  // namespace mcode::agent_modules::context_manager::unicode
