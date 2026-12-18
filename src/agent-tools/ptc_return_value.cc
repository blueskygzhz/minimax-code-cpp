#include "agent-tools/ptc_return_value.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>

#include <nlohmann/json.hpp>

namespace mcode::agent_tools {
namespace {

using json = nlohmann::ordered_json;

// Upstream PTC_RETURN_SHORTEN_LIMITS (structured-return.ts).
constexpr std::int64_t kMinStringBytes = 48;
constexpr std::int64_t kAtomicMaxBytes = 256;
constexpr std::int64_t kMinChildren = 2;
constexpr std::int64_t kEmbedMinBytes = 256;
constexpr std::int64_t kMaxDepth = 512;
constexpr std::int64_t kMaxEmbedDepth = 4;
constexpr std::size_t kMaxParseBytes = 16 * 1024 * 1024;
constexpr std::size_t kPathsReported = 3;
constexpr std::int64_t kNoticePaths = 3;
constexpr std::int64_t kNoticePathUnits = 120;
constexpr std::size_t kWholeCacheMaxBytes = 1024;
// Number.MAX_SAFE_INTEGER: "no limit" for L, Ka, Ko and D.
constexpr std::int64_t kUnlimited = 9007199254740991;

const std::string kEllipsis = "\xe2\x80\xa6";  // …
const std::string kEnDash = "\xe2\x80\x93";     // –

std::string JsonString(const std::string& text) { return json(text).dump(); }

int Utf8Units(unsigned char lead) {
  if (lead < 0x80) return 1;
  if (lead < 0xE0) return 2;
  if (lead < 0xF0) return 3;
  return 4;
}

bool IsContinuation(char c) { return (static_cast<unsigned char>(c) & 0xC0) == 0x80; }

std::int64_t CodePoints(const std::string& text) {
  std::int64_t count = 0;
  for (char c : text) {
    if (!IsContinuation(c)) ++count;
  }
  return count;
}

// JS string length: code points outside the BMP count as two UTF-16 units.
std::int64_t Utf16Units(const std::string& text) {
  std::int64_t units = 0;
  for (char c : text) {
    if (IsContinuation(c)) continue;
    units += Utf8Units(static_cast<unsigned char>(c)) == 4 ? 2 : 1;
  }
  return units;
}

std::uint32_t DecodeCodePoint(const std::string& text, std::size_t index, int& length) {
  const auto c = static_cast<unsigned char>(text[index]);
  length = Utf8Units(c);
  if (length == 1) return c;
  if (length == 2) {
    return ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(text[index + 1]) & 0x3Fu);
  }
  if (length == 3) {
    return ((c & 0x0Fu) << 12) | ((static_cast<unsigned char>(text[index + 1]) & 0x3Fu) << 6) |
           (static_cast<unsigned char>(text[index + 2]) & 0x3Fu);
  }
  return ((c & 0x07u) << 18) | ((static_cast<unsigned char>(text[index + 1]) & 0x3Fu) << 12) |
         ((static_cast<unsigned char>(text[index + 2]) & 0x3Fu) << 6) |
         (static_cast<unsigned char>(text[index + 3]) & 0x3Fu);
}

// JavaScript's \s: ASCII whitespace plus Unicode spaces and line separators.
bool IsJsWhitespace(std::uint32_t cp) {
  switch (cp) {
    case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x20: case 0xA0:
    case 0x1680: case 0x2028: case 0x2029: case 0x202F: case 0x205F: case 0x3000: case 0xFEFF:
      return true;
    default:
      return cp >= 0x2000 && cp <= 0x200A;
  }
}

bool HasJsWhitespace(const std::string& text) {
  for (std::size_t i = 0; i < text.size();) {
    int length = 1;
    if (IsJsWhitespace(DecodeCodePoint(text, i, length))) return true;
    i += static_cast<std::size_t>(length);
  }
  return false;
}

bool IsJsonWhitespace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

// Short strings without whitespace (URLs, ids, paths) are never cut.
bool IsAtomic(const std::string& text, std::int64_t bytes) {
  return bytes <= kAtomicMaxBytes && !HasJsWhitespace(text);
}

std::size_t ClosingQuote(const std::string& text, std::size_t open) {
  for (std::size_t i = open + 1; i < text.size(); ++i) {
    if (text[i] == '\\') {
      ++i;
    } else if (text[i] == '"') {
      return i;
    }
  }
  return text.size();
}

// Exclusive end of the JSON object or array starting at `start`, or -1 when it never closes.
std::int64_t JsonValueEnd(const std::string& text, std::size_t start) {
  std::int64_t depth = 0;
  for (std::size_t i = start; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '"') {
      i = ClosingQuote(text, i);
    } else if (c == '{' || c == '[') {
      ++depth;
    } else if (c == '}' || c == ']') {
      --depth;
      if (depth == 0) return static_cast<std::int64_t>(i + 1);
    }
  }
  return -1;
}

// ---------------------------------------------------------------------------
// Tree

struct Node;
using NodePtr = std::shared_ptr<Node>;

struct ObjectEntry {
  std::string key;
  std::string key_text;  // JSON key followed by ":"
  NodePtr value;
};

struct EmbeddedJson {
  std::string lead;  // whitespace before the JSON text
  NodePtr root;
  NodePtr trail;  // plain string after the JSON value, if any
};

enum class Kind { kPrimitive, kString, kArray, kObject };

struct Node {
  Kind kind = Kind::kPrimitive;
  // Primitive: its JSON text. String: its raw UTF-8 value.
  std::string text;
  std::int64_t bytes = 0;
  std::int64_t code_points = 0;
  bool atomic = false;
  std::optional<EmbeddedJson> embedded;
  std::vector<NodePtr> items;
  std::vector<ObjectEntry> entries;
  mutable std::optional<std::string> marker_key;
  mutable std::optional<std::string> whole_json;
};

struct TreeStats {
  std::int64_t max_string_bytes = 0;
  std::int64_t max_array_items = 0;
  std::int64_t max_object_keys = 0;
  std::int64_t max_depth = 0;
};

struct TooDeep {};

class TreeBuilder {
 public:
  NodePtr Build(const json& value, std::int64_t depth, std::int64_t embed_depth) {
    if (depth > kMaxDepth) throw TooDeep{};
    if (depth > stats_.max_depth) stats_.max_depth = depth;
    if (value.is_string()) return StringNode(value.get_ref<const std::string&>(), depth, embed_depth);
    if (value.is_object()) return ObjectOf(value, depth, embed_depth);
    if (value.is_array()) {
      stats_.max_array_items =
          std::max<std::int64_t>(stats_.max_array_items, static_cast<std::int64_t>(value.size()));
      auto node = std::make_shared<Node>();
      node->kind = Kind::kArray;
      for (const json& item : value) node->items.push_back(Build(item, depth + 1, embed_depth));
      return node;
    }
    auto node = std::make_shared<Node>();
    node->kind = Kind::kPrimitive;
    node->text = value.dump();
    return node;
  }

  const TreeStats& stats() const { return stats_; }

 private:
  NodePtr PlainString(const std::string& text) {
    auto node = std::make_shared<Node>();
    node->kind = Kind::kString;
    node->text = text;
    node->bytes = static_cast<std::int64_t>(text.size());
    node->code_points = CodePoints(text);
    node->atomic = IsAtomic(text, node->bytes);
    stats_.max_string_bytes = std::max(stats_.max_string_bytes, node->bytes);
    return node;
  }

  NodePtr StringNode(const std::string& text, std::int64_t depth, std::int64_t embed_depth) {
    const auto bytes = static_cast<std::int64_t>(text.size());
    const bool atomic = IsAtomic(text, bytes);
    if (!atomic && bytes >= kEmbedMinBytes && embed_depth < kMaxEmbedDepth) {
      std::optional<EmbeddedJson> embedded = Embedded(text, depth, embed_depth);
      if (embedded) {
        auto node = std::make_shared<Node>();
        node->kind = Kind::kString;
        node->text = text;
        node->bytes = bytes;
        node->code_points = CodePoints(text);
        node->atomic = atomic;
        node->embedded = std::move(embedded);
        return node;
      }
    }
    return PlainString(text);
  }

  std::optional<EmbeddedJson> Embedded(const std::string& text, std::int64_t depth,
                                       std::int64_t embed_depth) {
    std::size_t start = 0;
    while (start < text.size() && IsJsonWhitespace(text[start])) ++start;
    if (start >= text.size() || (text[start] != '{' && text[start] != '[')) return std::nullopt;
    const std::int64_t end = JsonValueEnd(text, start);
    if (end < 0) return std::nullopt;
    const std::string source = text.substr(start, static_cast<std::size_t>(end) - start);
    if (static_cast<std::int64_t>(source.size()) < kEmbedMinBytes) return std::nullopt;
    json parsed = json::parse(source, nullptr, false);
    if (parsed.is_discarded()) return std::nullopt;
    EmbeddedJson embedded;
    embedded.lead = text.substr(0, start);
    embedded.root = Build(parsed, depth + 1, embed_depth + 1);
    if (static_cast<std::size_t>(end) < text.size()) {
      embedded.trail = PlainString(text.substr(static_cast<std::size_t>(end)));
    }
    return embedded;
  }

  NodePtr ObjectOf(const json& object, std::int64_t depth, std::int64_t embed_depth) {
    stats_.max_object_keys =
        std::max<std::int64_t>(stats_.max_object_keys, static_cast<std::int64_t>(object.size()));
    auto node = std::make_shared<Node>();
    node->kind = Kind::kObject;
    for (auto it = object.begin(); it != object.end(); ++it) {
      ObjectEntry entry;
      entry.key = it.key();
      entry.key_text = JsonString(entry.key) + ":";
      entry.value = Build(it.value(), depth + 1, embed_depth);
      node->entries.push_back(std::move(entry));
    }
    return node;
  }

  TreeStats stats_;
};

// ---------------------------------------------------------------------------
// Rendering

struct RenderLimits {
  std::int64_t L = 0;   // long strings keep at most this many bytes, marker included
  std::int64_t Ka = 0;  // arrays keep at most this many items
  std::int64_t Ko = 0;  // objects keep at most this many keys
  std::int64_t D = 0;   // non-empty containers at this depth become a summary
};

struct OverBudget {};

class Sink {
 public:
  Sink(std::int64_t limit, bool collect) : limit_(limit), collect_(collect) {}

  void Push(const std::string& text) {
    bytes_ += static_cast<std::int64_t>(text.size());
    if (bytes_ > limit_) throw OverBudget{};
    if (collect_) out_ += text;
  }

  std::int64_t Remaining() const { return limit_ - bytes_; }
  const std::string& Text() const { return out_; }

 private:
  std::int64_t limit_;
  bool collect_;
  std::int64_t bytes_ = 0;
  std::string out_;
};

using Path = std::optional<std::string>;

// Counts per path, first seen first; the report keeps the most frequent.
class PathCounter {
 public:
  void Add(const Path& path, std::int64_t by = 1) {
    const std::string key = path ? *path : std::string("$");
    auto found = index_.find(key);
    if (found == index_.end()) {
      index_.emplace(key, entries_.size());
      entries_.emplace_back(key, by);
    } else {
      entries_[found->second].second += by;
    }
  }

  std::vector<PtcReturnPathCount> Top() const {
    std::vector<std::pair<std::string, std::int64_t>> sorted = entries_;
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](const auto& a, const auto& b) { return a.second > b.second; });
    std::vector<PtcReturnPathCount> top;
    for (std::size_t i = 0; i < sorted.size() && i < kPathsReported; ++i) {
      top.push_back({sorted[i].first, sorted[i].second});
    }
    return top;
  }

 private:
  std::vector<std::pair<std::string, std::int64_t>> entries_;
  std::unordered_map<std::string, std::size_t> index_;
};

struct Tally {
  std::int64_t cut_strings = 0;
  std::int64_t cut_chars = 0;
  std::int64_t omitted_items = 0;
  std::int64_t omitted_keys = 0;
  std::int64_t collapsed_values = 0;
  std::int64_t embedded_json = 0;
  PathCounter cut_at;
  PathCounter items_at;
  PathCounter keys_at;
  PathCounter collapsed_at;
};

std::string CutMarker(std::int64_t chars) {
  return kEllipsis + "[" + std::to_string(chars) + " chars cut]" + kEllipsis;
}

// Upstream IDENTIFIER: /^[A-Za-z_$][A-Za-z0-9_$]*$/, checked on bytes (non-ASCII never matches).
bool IsIdentifierKey(const std::string& key) {
  if (key.empty()) return false;
  for (std::size_t i = 0; i < key.size(); ++i) {
    const auto c = static_cast<unsigned char>(key[i]);
    const bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '$';
    const bool digit = c >= '0' && c <= '9';
    if (!letter && !(i > 0 && digit)) return false;
  }
  return true;
}

std::string KeyPath(const std::string& path, const std::string& key) {
  if (IsIdentifierKey(key)) return path + "." + key;
  return path + "[" + JsonString(key) + "]";
}

// "…", or "……" and so on when the object already has that key.
std::string OmittedKeysMarker(const std::vector<ObjectEntry>& entries) {
  std::unordered_map<std::string, bool> keys;
  for (const ObjectEntry& entry : entries) keys[entry.key] = true;
  std::string marker = kEllipsis;
  while (keys.count(marker) != 0) marker += kEllipsis;
  return marker;
}

std::string WholeJson(const Node& node) {
  if (node.whole_json) return *node.whole_json;
  std::string text = JsonString(node.text);
  if (static_cast<std::size_t>(node.bytes) <= kWholeCacheMaxBytes) node.whole_json = text;
  return text;
}

struct Span {
  std::size_t end = 0;
  std::int64_t bytes = 0;
  std::int64_t code_points = 0;
};

// Longest start of `text` within `max_bytes`.
Span TakeStart(const std::string& text, std::int64_t max_bytes) {
  Span span;
  while (span.end < text.size()) {
    const int length = Utf8Units(static_cast<unsigned char>(text[span.end]));
    if (span.bytes + length > max_bytes) break;
    span.bytes += length;
    span.end += static_cast<std::size_t>(length);
    span.code_points += 1;
  }
  return span;
}

struct TailSpan {
  std::size_t start = 0;
  std::int64_t code_points = 0;
};

// Longest end of `text` within `max_bytes` that starts at or after `floor`.
TailSpan TakeEnd(const std::string& text, std::int64_t max_bytes, std::size_t floor) {
  TailSpan tail{text.size(), 0};
  std::int64_t bytes = 0;
  while (tail.start > floor) {
    std::size_t index = tail.start - 1;
    while (index > floor && IsContinuation(text[index])) --index;
    const int length = Utf8Units(static_cast<unsigned char>(text[index]));
    if (bytes + length > max_bytes) break;
    bytes += length;
    tail.start = index;
    tail.code_points += 1;
  }
  return tail;
}

// Descriptor of one limit render: the output is discarded unless `tally` is set.
class Renderer {
 public:
  Renderer(const RenderLimits& limits, Tally* tally) : limits_(limits), tally_(tally) {}

  void Emit(const Node& node, std::int64_t depth, const Path& path, Sink& sink) {
    if (node.kind == Kind::kPrimitive) {
      sink.Push(node.text);
    } else if (node.kind == Kind::kString) {
      EmitString(node, depth, path, sink);
    } else {
      EmitContainer(node, depth, path, sink);
    }
  }

 private:
  bool ShownWhole(const Node& node) const { return node.atomic || node.bytes <= limits_.L; }

  void EmitString(const Node& node, std::int64_t depth, const Path& path, Sink& sink) {
    if (!node.embedded && ShownWhole(node)) {
      sink.Push(WholeJson(node));
      return;
    }
    sink.Push(JsonString(StringText(node, depth, path, sink)));
  }

  // The string's text after shortening, before JSON escaping.
  std::string StringText(const Node& node, std::int64_t depth, const Path& path, Sink& sink) {
    if (!node.embedded) {
      return ShownWhole(node) ? node.text : CutString(node, path);
    }
    const EmbeddedJson& embedded = *node.embedded;
    Sink inner(sink.Remaining(), true);
    Path child;
    if (path) child = *path + "<json>";
    Emit(*embedded.root, depth + 1, child, inner);
    if (tally_ != nullptr) tally_->embedded_json += 1;
    const std::string trail =
        embedded.trail ? StringText(*embedded.trail, depth, path, sink) : std::string();
    return embedded.lead + inner.Text() + trail;
  }

  // Keeps the start and end of a string within L bytes, marker included.
  std::string CutString(const Node& node, const Path& path) {
    const std::int64_t keep = std::max<std::int64_t>(
        0, limits_.L - static_cast<std::int64_t>(CutMarker(node.code_points).size()));
    const Span head = TakeStart(node.text, (keep + 1) / 2);
    const TailSpan tail = TakeEnd(node.text, keep - head.bytes, head.end);
    const std::int64_t cut = node.code_points - head.code_points - tail.code_points;
    if (tally_ != nullptr) {
      tally_->cut_strings += 1;
      tally_->cut_chars += cut;
      tally_->cut_at.Add(path);
    }
    return node.text.substr(0, head.end) + CutMarker(cut) + node.text.substr(tail.start);
  }

  void EmitContainer(const Node& node, std::int64_t depth, const Path& path, Sink& sink) {
    const auto length = static_cast<std::int64_t>(
        node.kind == Kind::kArray ? node.items.size() : node.entries.size());
    if (length > 0 && depth >= limits_.D) {
      if (tally_ != nullptr) {
        tally_->collapsed_values += 1;
        tally_->collapsed_at.Add(path);
      }
      const std::string summary =
          node.kind == Kind::kArray
              ? "[array of " + std::to_string(length) + " items]"
              : "[object with " + std::to_string(length) + " keys]";
      sink.Push(JsonString(summary));
      return;
    }
    const std::int64_t cap = node.kind == Kind::kArray ? limits_.Ka : limits_.Ko;
    std::int64_t head = length;
    std::int64_t tail_start = length;
    if (length > cap) {
      head = (cap + 1) / 2;
      tail_start = length - cap / 2;
    }
    sink.Push(node.kind == Kind::kArray ? "[" : "{");
    for (std::int64_t index = 0; index < head; ++index) {
      if (index > 0) sink.Push(",");
      EmitChild(node, index, depth, path, sink);
    }
    if (tail_start > head) {
      sink.Push(",");
      EmitOmitted(node, head, tail_start, path, sink);
      for (std::int64_t index = tail_start; index < length; ++index) {
        sink.Push(",");
        EmitChild(node, index, depth, path, sink);
      }
    }
    sink.Push(node.kind == Kind::kArray ? "]" : "}");
  }

  void EmitChild(const Node& node, std::int64_t index, std::int64_t depth, const Path& path,
                 Sink& sink) {
    if (node.kind == Kind::kArray) {
      Path child;
      if (path) child = *path + "[*]";
      Emit(*node.items[static_cast<std::size_t>(index)], depth + 1, child, sink);
      return;
    }
    const ObjectEntry& entry = node.entries[static_cast<std::size_t>(index)];
    sink.Push(entry.key_text);
    Path child;
    if (path) child = KeyPath(*path, entry.key);
    Emit(*entry.value, depth + 1, child, sink);
  }

  // The marker standing for the children between the kept start and end.
  void EmitOmitted(const Node& node, std::int64_t head, std::int64_t tail_start, const Path& path,
                   Sink& sink) {
    const std::int64_t omitted = tail_start - head;
    if (node.kind == Kind::kArray) {
      sink.Push(JsonString("…[" + std::to_string(omitted) + " items omitted: index " +
                           std::to_string(head) + kEnDash + std::to_string(tail_start - 1) +
                           "]…"));
      if (tally_ != nullptr) {
        tally_->omitted_items += omitted;
        tally_->items_at.Add(path, omitted);
      }
      return;
    }
    if (!node.marker_key) node.marker_key = OmittedKeysMarker(node.entries);
    sink.Push(JsonString(*node.marker_key) + ":" +
              JsonString("[" + std::to_string(omitted) + " keys omitted]"));
    if (tally_ != nullptr) {
      tally_->omitted_keys += omitted;
      tally_->keys_at.Add(path, omitted);
    }
  }

  const RenderLimits& limits_;
  Tally* tally_;
};

// Renders the tree under `limits`; throws OverBudget once the output passes `budget`.
std::string Render(const Node& root, const RenderLimits& limits, std::int64_t budget,
                   Tally* tally) {
  Sink sink(budget, tally != nullptr);
  Renderer renderer(limits, tally);
  renderer.Emit(root, 0, tally != nullptr ? Path(std::string("$")) : Path(), sink);
  return sink.Text();
}

// ---------------------------------------------------------------------------
// Limit search (structured-return.ts LimitSearch and chooseLimits)

class LimitSearch {
 public:
  LimitSearch(const Node& root, std::int64_t budget) : root_(root), budget_(budget) {}

  std::int64_t budget() const { return budget_; }
  std::int64_t passes() const { return passes_; }

  bool Fits(const RenderLimits& limits) {
    ++passes_;
    try {
      Render(root_, limits, budget_, nullptr);
      return true;
    } catch (const OverBudget&) {
      return false;
    }
  }

  // Largest value in [low, high] that fits, or nullopt when `low` does not.
  template <typename F>
  std::optional<std::int64_t> Largest(std::int64_t low, std::int64_t high, F limits_for) {
    std::int64_t lo = low;
    std::int64_t hi = std::max(low, high);
    if (!Fits(limits_for(lo))) return std::nullopt;
    while (lo < hi) {
      const std::int64_t mid = (lo + hi + 1) / 2;
      if (Fits(limits_for(mid))) {
        lo = mid;
      } else {
        hi = mid - 1;
      }
    }
    return lo;
  }

 private:
  const Node& root_;
  std::int64_t budget_;
  std::int64_t passes_ = 0;
};

struct ChosenLimits {
  RenderLimits limits;
  std::string phase;
};

std::optional<ChosenLimits> ChooseLimits(LimitSearch& search, const TreeStats& stats) {
  const std::int64_t floor = kMinStringBytes;
  const std::int64_t fewest = kMinChildren;
  // L past the budget cannot fit unless no string is that long, which L = max_string_bytes covers.
  const std::int64_t longest =
      std::min(stats.max_string_bytes, std::max<std::int64_t>(0, search.budget()));
  const RenderLimits unlimited{0, kUnlimited, kUnlimited, kUnlimited};

  // Strings first count at the floor; L then grows into what is left.
  auto with_largest_l = [&](RenderLimits limits) {
    const std::optional<std::int64_t> L = search.Largest(floor, longest, [&](std::int64_t value) {
      RenderLimits candidate = limits;
      candidate.L = value;
      return candidate;
    });
    limits.L = L ? *L : floor;
    return limits;
  };
  auto largest_items = [&](RenderLimits limits) {
    const std::optional<std::int64_t> Ka =
        search.Largest(fewest, stats.max_array_items, [&](std::int64_t value) {
          RenderLimits candidate = limits;
          candidate.Ka = value;
          return candidate;
        });
    return Ka ? *Ka : fewest;
  };
  auto largest_keys = [&](RenderLimits limits) {
    const std::optional<std::int64_t> Ko =
        search.Largest(fewest, stats.max_object_keys, [&](std::int64_t value) {
          RenderLimits candidate = limits;
          candidate.Ko = value;
          return candidate;
        });
    return Ko ? *Ko : fewest;
  };

  // 1. strings: every container is kept; only long strings are cut.
  {
    const std::optional<std::int64_t> L = search.Largest(floor, longest, [&](std::int64_t value) {
      return RenderLimits{value, kUnlimited, kUnlimited, kUnlimited};
    });
    if (L) return ChosenLimits{RenderLimits{*L, kUnlimited, kUnlimited, kUnlimited}, "strings"};
  }
  // 2. array_items: arrays keep their first and last items, then L grows.
  {
    const std::optional<std::int64_t> Ka =
        search.Largest(fewest, stats.max_array_items, [&](std::int64_t value) {
          return RenderLimits{floor, value, kUnlimited, kUnlimited};
        });
    if (Ka) {
      RenderLimits limits = unlimited;
      limits.Ka = *Ka;
      return ChosenLimits{with_largest_l(limits), "array_items"};
    }
  }
  // 3. object_keys: objects keep their first and last keys, then arrays, then L grow.
  {
    const std::optional<std::int64_t> Ko =
        search.Largest(fewest, stats.max_object_keys, [&](std::int64_t value) {
          return RenderLimits{floor, fewest, value, kUnlimited};
        });
    if (Ko) {
      RenderLimits base{floor, 0, *Ko, kUnlimited};
      base.Ka = largest_items(base);
      return ChosenLimits{with_largest_l(base), "object_keys"};
    }
  }
  // 4. depth: values below depth D become a summary, then keys, items and L grow.
  {
    const std::optional<std::int64_t> D = search.Largest(1, stats.max_depth, [&](std::int64_t value) {
      return RenderLimits{floor, fewest, fewest, value};
    });
    if (D) {
      RenderLimits base{floor, fewest, fewest, *D};
      base.Ko = largest_keys(base);
      base.Ka = largest_items(base);
      return ChosenLimits{with_largest_l(base), "depth"};
    }
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// Reports

PtcReturnShortenReport EmptyReport(const std::string& mode) {
  PtcReturnShortenReport report;
  report.mode = mode;
  return report;
}

PtcReturnShortenResult HeadResult(const std::string& value_json, std::int64_t budget,
                                  const std::string& head_reason) {
  PtcReturnShortenReport report = EmptyReport("head");
  report.head_reason = head_reason;
  return {TruncateUtf8(value_json, std::max<std::int64_t>(0, budget)), report};
}

PtcReturnShortenReport StructuredReport(const ChosenLimits& chosen, const Tally& tally) {
  PtcReturnShortenReport report = EmptyReport("structured");
  report.phase = chosen.phase;
  report.string_limit_bytes = chosen.limits.L;
  if (chosen.limits.Ka != kUnlimited) report.array_item_limit = chosen.limits.Ka;
  if (chosen.limits.Ko != kUnlimited) report.object_key_limit = chosen.limits.Ko;
  if (chosen.limits.D != kUnlimited) report.depth_limit = chosen.limits.D;
  report.cut_strings = tally.cut_strings;
  report.cut_chars = tally.cut_chars;
  report.omitted_items = tally.omitted_items;
  report.omitted_keys = tally.omitted_keys;
  report.collapsed_values = tally.collapsed_values;
  report.embedded_json = tally.embedded_json;
  report.cut_string_paths = tally.cut_at.Top();
  report.omitted_item_paths = tally.items_at.Top();
  report.omitted_key_paths = tally.keys_at.Top();
  report.collapsed_paths = tally.collapsed_at.Top();
  return report;
}

PtcReturnShortenResult ShortenUnchecked(const std::string& value_json, std::int64_t budget) {
  const auto bytes = static_cast<std::int64_t>(value_json.size());
  if (bytes <= budget) return {value_json, EmptyReport("none")};
  if (value_json.size() > kMaxParseBytes) return HeadResult(value_json, budget, "parse_failed");
  json parsed = json::parse(value_json, nullptr, false);
  if (parsed.is_discarded()) return HeadResult(value_json, budget, "parse_failed");
  TreeBuilder builder;
  NodePtr root;
  try {
    root = builder.Build(parsed, 0, 0);
  } catch (const TooDeep&) {
    return HeadResult(value_json, budget, "too_deep");
  }
  LimitSearch search(*root, budget);
  std::optional<ChosenLimits> chosen = ChooseLimits(search, builder.stats());
  if (!chosen) return HeadResult(value_json, budget, "skeleton_over_budget");
  Tally tally;
  std::string text = Render(*root, chosen->limits, budget, &tally);
  return {std::move(text), StructuredReport(*chosen, tally)};
}

// ---------------------------------------------------------------------------
// Notes (return-spill.ts)

std::string NoticePath(const std::string& path) {
  if (Utf16Units(path) <= kNoticePathUnits) return path;
  std::string kept;
  std::int64_t used = 0;
  for (std::size_t i = 0; i < path.size();) {
    const int length = Utf8Units(static_cast<unsigned char>(path[i]));
    const std::int64_t units = length == 4 ? 2 : 1;
    if (used + units > kNoticePathUnits - 1) break;
    kept.append(path, i, static_cast<std::size_t>(length));
    used += units;
    i += static_cast<std::size_t>(length);
  }
  return kept + kEllipsis;
}

std::string SpillTail(const PtcReturnSpill* spill) {
  if (spill != nullptr && !spill->path.empty()) {
    return " The full return value is saved as indented JSON at " + spill->path +
           "; read it with the read tool and continue with offset, or return a smaller value.";
  }
  const std::string lost = spill != nullptr
                               ? " The full return value could not be saved (" + spill->error +
                                     ") and is unavailable."
                               : std::string();
  return " Return a smaller value or aggregate inside the code." + lost;
}

// What a structured shortening kept and cut, in the order the proposal fixes.
std::string StructuredSummary(const PtcReturnShortenReport& report, std::int64_t paths) {
  auto plural = [](std::int64_t count, const std::string& one, const std::string& many) {
    return count == 1 ? one : many;
  };
  auto at = [&](const std::vector<PtcReturnPathCount>& list) -> std::string {
    if (paths <= 0 || list.empty()) return {};
    std::string out = " (at ";
    for (std::size_t i = 0; i < list.size() && static_cast<std::int64_t>(i) < paths; ++i) {
      if (i != 0) out += ", ";
      out += NoticePath(list[i].path);
    }
    return out + ")";
  };
  std::vector<std::string> parts;
  parts.push_back(report.omitted_keys > 0 || report.collapsed_values > 0
                      ? "Some keys or nested values are omitted, as marked."
                      : "Every key and the structure are kept.");
  if (report.cut_strings > 0) {
    parts.push_back(std::to_string(report.cut_strings) + " long " +
                    plural(report.cut_strings, "string keeps only its", "strings keep only their") +
                    " start and end, " + plural(report.cut_strings, "marked", "each marked") +
                    " \"" + kEllipsis + "[N chars cut]" + kEllipsis + "\"" +
                    at(report.cut_string_paths) + ".");
  }
  if (report.embedded_json > 0) {
    parts.push_back("JSON text inside " + std::to_string(report.embedded_json) + " " +
                    plural(report.embedded_json, "string is", "strings is") +
                    " shown parsed and compacted.");
  }
  if (report.omitted_items > 0) {
    parts.push_back(std::to_string(report.omitted_items) + " array " +
                    plural(report.omitted_items, "item is", "items are") +
                    " omitted, marked \"" + kEllipsis + "[N items omitted: index a" + kEnDash +
                    "b]" + kEllipsis + "\"" + at(report.omitted_item_paths) + ".");
  }
  if (report.omitted_keys > 0) {
    parts.push_back(std::to_string(report.omitted_keys) + " object " +
                    plural(report.omitted_keys, "key is", "keys are") +
                    " omitted, marked by a \"" + kEllipsis + "\" key" +
                    at(report.omitted_key_paths) + ".");
  }
  if (report.collapsed_values > 0) {
    parts.push_back(std::to_string(report.collapsed_values) + " nested " +
                    plural(report.collapsed_values, "value is", "values are") +
                    " replaced by \"[object with N keys]\" or \"[array of N items]\"" +
                    at(report.collapsed_paths) + ".");
  }
  std::string summary;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i != 0) summary += " ";
    summary += parts[i];
  }
  return summary;
}

}  // namespace

PtcReturnShortenResult ShortenPtcReturnValue(const std::string& value_json,
                                             std::int64_t budget_bytes) {
  try {
    return ShortenUnchecked(value_json, budget_bytes);
  } catch (...) {
    return HeadResult(value_json, budget_bytes, "internal_error");
  }
}

std::string TruncateUtf8(const std::string& value, std::int64_t maximum_bytes) {
  if (static_cast<std::int64_t>(value.size()) <= maximum_bytes) return value;
  std::size_t cut = maximum_bytes < 0 ? 0 : static_cast<std::size_t>(maximum_bytes);
  while (cut > 0 && IsContinuation(value[cut])) --cut;
  return value.substr(0, cut);
}

std::string PtcReturnTruncationNotice(std::int64_t shown_bytes, std::int64_t total_bytes,
                                      const PtcReturnSpill* spill,
                                      const PtcReturnShortenReport* report) {
  const std::string head = "[run_code result truncated: showing " + std::to_string(shown_bytes) +
                           " of " + std::to_string(total_bytes) + " bytes.";
  if (report == nullptr || report->mode == "head") return head + SpillTail(spill) + "]";
  std::string notice;
  for (std::int64_t paths = kNoticePaths; paths >= 0; --paths) {
    notice = head + " " + StructuredSummary(*report, paths) + SpillTail(spill) + "]";
    if (static_cast<std::int64_t>(notice.size()) <= kPtcReturnNoticeReserveBytes) break;
  }
  return notice;
}

}  // namespace mcode::agent_tools
