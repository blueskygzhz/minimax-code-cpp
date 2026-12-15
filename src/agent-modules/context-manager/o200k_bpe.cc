#include "agent-modules/context-manager/o200k_bpe.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "agent-modules/context-manager/unicode_classes.h"

namespace mcode::agent_modules::context_manager::o200k {
namespace {

#include "tables/o200k_vocab.inc"

// gpt-tokenizer encodingParams/o200k_base.ts special tokens.
constexpr std::size_t kSpecialTokenCount = 8;
const char* const kSpecialTokens[kSpecialTokenCount] = {
    "<|endoftext|>", "<|fim_prefix|>", "<|fim_middle|>", "<|fim_suffix|>",
    "<|im_start|>",  "<|im_end|>",     "<|im_sep|>",     "<|endofprompt|>"};

constexpr std::uint32_t kReplacementCodePoint = 0xFFFD;

std::string DecodeBase64(const char* text) {
  auto value = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  std::string out;
  std::uint32_t buffer = 0;
  int bits = 0;
  for (const char* p = text; *p != '\0'; ++p) {
    const int v = value(*p);
    if (v < 0) continue;
    buffer = (buffer << 6) | static_cast<std::uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<char>((buffer >> bits) & 0xFF));
    }
  }
  return out;
}

// isValidUTF8 of gpt-tokenizer utfUtil.ts (strict: no overlongs, surrogates or
// code points above U+10FFFF).
bool IsValidUtf8(std::string_view bytes) {
  std::size_t i = 0;
  while (i < bytes.size()) {
    const auto byte1 = static_cast<unsigned char>(bytes[i]);
    std::size_t count = 0;
    std::uint32_t code_point = 0;
    if (byte1 <= 0x7f) {
      count = 1;
      code_point = byte1;
    } else if ((byte1 & 0xe0) == 0xc0) {
      count = 2;
      code_point = byte1 & 0x1f;
      if (byte1 <= 0xc1) return false;
    } else if ((byte1 & 0xf0) == 0xe0) {
      count = 3;
      code_point = byte1 & 0x0f;
    } else if ((byte1 & 0xf8) == 0xf0) {
      count = 4;
      code_point = byte1 & 0x07;
      if (byte1 > 0xf4) return false;
    } else {
      return false;
    }
    if (i + count > bytes.size()) return false;
    for (std::size_t j = 1; j < count; ++j) {
      const auto continuation = static_cast<unsigned char>(bytes[i + j]);
      if ((continuation & 0xc0) != 0x80) return false;
      code_point = (code_point << 6) | (continuation & 0x3f);
    }
    if (count == 2 && code_point < 0x80) return false;
    if (count == 3 && code_point < 0x800) return false;
    if (count == 4 && code_point < 0x10000) return false;
    if (code_point >= 0xD800 && code_point <= 0xDFFF) return false;
    if (code_point > 0x10FFFF) return false;
    i += count;
  }
  return true;
}

bool StartsWithBom(std::string_view bytes) {
  return bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
         static_cast<unsigned char>(bytes[1]) == 0xBB &&
         static_cast<unsigned char>(bytes[2]) == 0xBF;
}

// The library's rank tables. A token is a string entry when its bytes are valid
// UTF-8 and do not start with a BOM (the generator's TextDecoder drops the BOM,
// so BOM-prefixed tokens fall back to bytes); the rest are byte entries.
struct Vocabulary {
  std::string storage;  // token bytes, one length byte then the bytes, per rank
  std::unordered_map<std::string_view, std::uint32_t> string_rank;
  std::unordered_map<std::string_view, std::uint32_t> binary_rank;

  // getBpeRankFromBytes: a valid UTF-8 key is decoded (one leading BOM is
  // dropped, as TextDecoder does) and looked up as a string; any other key is
  // looked up among the byte entries.
  bool Lookup(std::string_view key, std::uint32_t& rank) const {
    if (IsValidUtf8(key)) {
      const std::string_view text = StartsWithBom(key) ? key.substr(3) : key;
      const auto it = string_rank.find(text);
      if (it == string_rank.end()) return false;
      rank = it->second;
      return true;
    }
    const auto it = binary_rank.find(key);
    if (it == binary_rank.end()) return false;
    rank = it->second;
    return true;
  }
};

const Vocabulary& GetVocabulary() {
  static const Vocabulary vocabulary = [] {
    Vocabulary built;
    built.storage = DecodeBase64(kO200kVocabBase64);
    built.string_rank.reserve(kO200kVocabTokenCount);
    std::size_t position = 0;
    for (std::uint32_t rank = 0; rank < kO200kVocabTokenCount; ++rank) {
      const std::size_t length = static_cast<unsigned char>(built.storage[position]);
      const std::string_view token(built.storage.data() + position + 1, length);
      if (IsValidUtf8(token) && !StartsWithBom(token)) {
        built.string_rank.emplace(token, rank);
      } else {
        built.binary_rank.emplace(token, rank);
      }
      position += 1 + length;
    }
    return built;
  }();
  return vocabulary;
}

// o200k_base pre-tokenizer classes (gpt-tokenizer encodingParams/constants.ts,
// O200K_TOKEN_SPLIT_REGEX):
//   A = [\p{Lu}\p{Lt}\p{Lm}\p{Lo}\p{M}]   B = [\p{Ll}\p{Lm}\p{Lo}\p{M}]
//   prefix = [^\r\n\p{L}\p{N}]            symbol = [^\s\p{L}\p{N}]
bool InA(char32_t c) {
  return unicode::IsUpper(c) || unicode::IsTitle(c) || unicode::IsModifierLetter(c) ||
         unicode::IsOtherLetter(c) || unicode::IsMark(c);
}
bool InB(char32_t c) {
  return unicode::IsLower(c) || unicode::IsModifierLetter(c) || unicode::IsOtherLetter(c) ||
         unicode::IsMark(c);
}
bool InPrefix(char32_t c) {
  return c != '\r' && c != '\n' && !unicode::IsLetter(c) && !unicode::IsNumber(c);
}
bool InSymbol(char32_t c) {
  return !unicode::IsJsWhitespace(c) && !unicode::IsLetter(c) && !unicode::IsNumber(c);
}
bool InCrLf(char32_t c) { return c == '\r' || c == '\n'; }

// Optional contraction `'(?:[sS]|[dD]|[mM]|[tT]|[lL][lL]|[vV][eE]|[rR][eE])` at `e`.
std::size_t Contraction(const std::vector<char32_t>& cps, std::size_t e) {
  const std::size_t n = cps.size();
  if (e >= n || cps[e] != '\'') return e;
  auto lower = [](char32_t c) -> char32_t { return c >= 'A' && c <= 'Z' ? c + 32 : c; };
  if (e + 1 >= n) return e;
  const char32_t first = lower(cps[e + 1]);
  if (first == 's' || first == 'd' || first == 'm' || first == 't') return e + 2;
  if (e + 2 < n) {
    const char32_t second = lower(cps[e + 2]);
    if ((first == 'l' && second == 'l') || (first == 'v' && second == 'e') ||
        (first == 'r' && second == 'e')) {
      return e + 3;
    }
  }
  return e;
}

// `[A]*[B]+ contraction?` at `s`; -1 when it does not match.
std::ptrdiff_t MatchUpperThenLower(const std::vector<char32_t>& cps, std::size_t s) {
  const std::size_t n = cps.size();
  std::size_t a_end = s;
  while (a_end < n && InA(cps[a_end])) ++a_end;
  // Greedy A* backtracks from its longest run to the last position where B+ starts.
  for (std::size_t j = a_end + 1; j-- > s;) {
    if (j >= n || !InB(cps[j])) continue;
    std::size_t e = j;
    while (e < n && InB(cps[e])) ++e;
    return static_cast<std::ptrdiff_t>(Contraction(cps, e));
  }
  return -1;
}

// `[A]+[B]* contraction?` at `s`; -1 when it does not match.
std::ptrdiff_t MatchAFollowedByB(const std::vector<char32_t>& cps, std::size_t s) {
  const std::size_t n = cps.size();
  std::size_t a_end = s;
  while (a_end < n && InA(cps[a_end])) ++a_end;
  if (a_end == s) return -1;
  std::size_t e = a_end;
  while (e < n && InB(cps[e])) ++e;
  return static_cast<std::ptrdiff_t>(Contraction(cps, e));
}

// The optional prefix character is taken first, then the match without it.
template <typename Core>
std::ptrdiff_t WithOptionalPrefix(const std::vector<char32_t>& cps, std::size_t s, Core core) {
  if (s < cps.size() && InPrefix(cps[s])) {
    const std::ptrdiff_t taken = core(cps, s + 1);
    if (taken >= 0) return taken;
  }
  return core(cps, s);
}

// The first alternative of the o200k pattern that matches at `s`, as its end index.
std::size_t MatchAt(const std::vector<char32_t>& cps, std::size_t s) {
  const std::size_t n = cps.size();
  const char32_t c = cps[s];
  std::ptrdiff_t end = WithOptionalPrefix(cps, s, MatchUpperThenLower);
  if (end >= 0) return static_cast<std::size_t>(end);
  end = WithOptionalPrefix(cps, s, MatchAFollowedByB);
  if (end >= 0) return static_cast<std::size_t>(end);

  if (unicode::IsNumber(c)) {  // \p{N}{1,3}
    std::size_t e = s;
    while (e < n && e - s < 3 && unicode::IsNumber(cps[e])) ++e;
    return e;
  }

  // ` ?[^\s\p{L}\p{N}]+[\r\n/]*`
  {
    bool matched = false;
    std::size_t start = s;
    if (c == ' ') {
      if (s + 1 < n && InSymbol(cps[s + 1])) {
        start = s + 1;
        matched = true;
      }
    } else if (InSymbol(c)) {
      matched = true;
    }
    if (matched) {
      std::size_t e = start;
      while (e < n && InSymbol(cps[e])) ++e;
      while (e < n && (cps[e] == '\r' || cps[e] == '\n' || cps[e] == '/')) ++e;
      return e;
    }
  }

  // The whitespace run [s, w). Every character matches one of the alternatives
  // above or here, so the run is never empty.
  std::size_t w = s;
  while (w < n && unicode::IsJsWhitespace(cps[w])) ++w;
  if (w == s) return s + 1;

  // `\s*[\r\n]+`: the last CR/LF of the run ends the match.
  for (std::size_t q = w; q-- > s;) {
    if (InCrLf(cps[q])) return q + 1;
  }
  // `\s+(?!\S)`: the run without its last character, unless the run reaches the end.
  if (w == n) return w;
  if (w - s >= 2) return w - 1;
  // `\s+`
  return w;
}

// BytePairEncodingCore.bytePairMerge: repeatedly merge the adjacent pair with the
// lowest rank (leftmost on ties). nullopt when a final part has no token.
std::optional<std::int64_t> MergeCount(const std::string& piece, const Vocabulary& vocabulary) {
  constexpr std::uint32_t kInfinite = std::numeric_limits<std::uint32_t>::max();
  const std::size_t n = piece.size();
  std::vector<std::size_t> starts;
  std::vector<std::uint32_t> ranks;
  starts.reserve(n + 1);
  ranks.reserve(n + 1);
  auto rank_of = [&](std::size_t from, std::size_t to) -> std::uint32_t {
    std::uint32_t rank = 0;
    if (!vocabulary.Lookup(std::string_view(piece).substr(from, to - from), rank)) {
      return kInfinite;
    }
    return rank;
  };
  for (std::size_t i = 0; i <= n; ++i) {
    starts.push_back(i);
    ranks.push_back(i + 2 <= n ? rank_of(i, i + 2) : kInfinite);
  }
  auto rank_at = [&](std::size_t k) -> std::uint32_t {
    if (k + 2 >= starts.size()) return kInfinite;
    return rank_of(starts[k], starts[k + 2]);
  };
  while (starts.size() > 1) {
    std::uint32_t lowest = kInfinite;
    std::size_t index = 0;
    for (std::size_t i = 0; i + 1 < ranks.size(); ++i) {
      if (ranks[i] < lowest) {
        lowest = ranks[i];
        index = i;
      }
    }
    if (lowest == kInfinite) break;
    starts.erase(starts.begin() + static_cast<std::ptrdiff_t>(index + 1));
    ranks.erase(ranks.begin() + static_cast<std::ptrdiff_t>(index));
    ranks[index] = rank_at(index);
    if (index > 0) ranks[index - 1] = rank_at(index - 1);
  }
  for (std::size_t i = 0; i + 1 < starts.size(); ++i) {
    std::uint32_t rank = 0;
    if (!vocabulary.Lookup(std::string_view(piece).substr(starts[i], starts[i + 1] - starts[i]),
                           rank)) {
      return std::nullopt;
    }
  }
  return static_cast<std::int64_t>(starts.size() - 1);
}

// Token count of one piece (BytePairEncodingCore.countNative): a piece the string
// table holds whole counts as one token; a piece with a lone surrogate never does,
// because the library keys its table by JavaScript strings.
std::optional<std::int64_t> CountPiece(const std::string& piece, bool has_lone_surrogate,
                                       const Vocabulary& vocabulary) {
  if (!has_lone_surrogate && vocabulary.string_rank.count(piece) != 0) return 1;
  return MergeCount(piece, vocabulary);
}

// UTF-16 code units to UTF-8 as TextEncoder writes them (lone surrogate: U+FFFD).
std::string ToUtf8(const std::u16string& units) {
  std::string out;
  out.reserve(units.size());
  for (std::size_t i = 0; i < units.size(); ++i) {
    std::uint32_t c = units[i];
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < units.size() && units[i + 1] >= 0xDC00 &&
        units[i + 1] <= 0xDFFF) {
      c = 0x10000 + ((c - 0xD800) << 10) + (units[i + 1] - 0xDC00);
      ++i;
    } else if (c >= 0xD800 && c <= 0xDFFF) {
      c = kReplacementCodePoint;
    }
    if (c < 0x80) {
      out.push_back(static_cast<char>(c));
    } else if (c < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (c >> 6)));
      out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    } else if (c < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (c >> 12)));
      out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (c >> 18)));
      out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
  }
  return out;
}

// The text as code points over UTF-16 code units. A lone surrogate is its own
// code point (the library's regular expressions run in 'u' mode and see it as a
// symbol). `offsets` gives each code point's first unit, plus the end.
struct CodePoints {
  std::vector<char32_t> values;
  std::vector<std::size_t> offsets;
};

CodePoints Split(const std::u16string& units) {
  CodePoints out;
  for (std::size_t i = 0; i < units.size();) {
    const char32_t c = units[i];
    std::size_t width = 1;
    char32_t value = c;
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < units.size() && units[i + 1] >= 0xDC00 &&
        units[i + 1] <= 0xDFFF) {
      value = 0x10000 + ((c - 0xD800) << 10) + (units[i + 1] - 0xDC00);
      width = 2;
    }
    out.values.push_back(value);
    out.offsets.push_back(i);
    i += width;
  }
  out.offsets.push_back(units.size());
  return out;
}

std::optional<std::int64_t> CountSegment(const std::u16string& units,
                                         const Vocabulary& vocabulary) {
  const CodePoints text = Split(units);
  std::int64_t total = 0;
  std::size_t position = 0;
  while (position < text.values.size()) {
    const std::size_t end = MatchAt(text.values, position);
    const std::u16string piece_units =
        units.substr(text.offsets[position], text.offsets[end] - text.offsets[position]);
    bool lone = false;
    for (std::size_t k = position; k < end; ++k) {
      if (text.values[k] >= 0xD800 && text.values[k] <= 0xDFFF) lone = true;
    }
    const std::optional<std::int64_t> count =
        CountPiece(ToUtf8(piece_units), lone, vocabulary);
    if (!count) return std::nullopt;
    total += *count;
    position = end;
  }
  return total;
}

// UTF-8 to UTF-16 code units (the reference indexes its text in UTF-16 units).
std::u16string ToUtf16(const std::string& utf8) {
  std::u16string units;
  std::size_t i = 0;
  while (i < utf8.size()) {
    const auto lead = static_cast<unsigned char>(utf8[i]);
    std::size_t count = 1;
    char32_t value = kReplacementCodePoint;
    if (lead < 0x80) {
      value = lead;
    } else if (lead >= 0xC2 && lead <= 0xDF) {
      count = 2;
      value = lead & 0x1F;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
      count = 3;
      value = lead & 0x0F;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
      count = 4;
      value = lead & 0x07;
    }
    bool valid = count > 1 && i + count <= utf8.size();
    for (std::size_t k = 1; valid && k < count; ++k) {
      const auto continuation = static_cast<unsigned char>(utf8[i + k]);
      if ((continuation & 0xC0) != 0x80) {
        valid = false;
        break;
      }
      value = (value << 6) | (continuation & 0x3F);
    }
    if (count == 1 && lead < 0x80) valid = true;
    if (valid && count == 3 && (value < 0x800 || (value >= 0xD800 && value <= 0xDFFF))) {
      valid = false;
    }
    if (valid && count == 4 && (value < 0x10000 || value > 0x10FFFF)) valid = false;
    if (!valid) {
      value = kReplacementCodePoint;
      count = 1;
    }
    if (value < 0x10000) {
      units.push_back(static_cast<char16_t>(value));
    } else {
      const char32_t v = value - 0x10000;
      units.push_back(static_cast<char16_t>(0xD800 + (v >> 10)));
      units.push_back(static_cast<char16_t>(0xDC00 + (v & 0x3FF)));
    }
    i += count;
  }
  return units;
}

}  // namespace

// countNative of gpt-tokenizer. Its special-token pattern is compiled with the
// sticky flag 'y' and the match index is read as `lastIndex + lastIndex`, so a
// special token is recognized only at the current scan position, and the segment
// before it ends at twice that position. Texts with special-token literals
// therefore count as the reference does, not as the raw o200k encoding would.
std::optional<std::int64_t> CountTokens(const std::string& utf8) {
  const Vocabulary& vocabulary = GetVocabulary();
  const std::u16string units = ToUtf16(utf8);
  const std::size_t size = units.size();
  std::vector<std::u16string> literals;
  for (const char* special : kSpecialTokens) {
    literals.emplace_back(special, special + std::char_traits<char>::length(special));
  }
  auto special_length_at = [&](std::size_t position) -> std::size_t {
    if (position >= size) return 0;
    for (const std::u16string& literal : literals) {
      if (position + literal.size() <= size &&
          units.compare(position, literal.size(), literal) == 0) {
        return literal.size();
      }
    }
    return 0;
  };
  std::int64_t total = 0;
  std::size_t start = 0;
  while (true) {
    const std::size_t special_length = special_length_at(start);
    const std::size_t end = special_length != 0 ? 2 * start : size;
    // JavaScript slice(start, end): clamped to the text, empty when reversed.
    const std::size_t from = std::min(start, size);
    const std::size_t to = std::min(end, size);
    if (to > from) {
      const std::optional<std::int64_t> count =
          CountSegment(units.substr(from, to - from), vocabulary);
      if (!count) return std::nullopt;
      total += *count;
    }
    if (special_length == 0) break;
    total += 1;
    start = 2 * start + special_length;
  }
  return total;
}

}  // namespace mcode::agent_modules::context_manager::o200k
