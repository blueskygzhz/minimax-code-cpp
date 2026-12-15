#include "config/yaml_subset.h"

#include <cctype>
#include <cstdlib>
#include <vector>

#include "shared/strings.h"

namespace mcode::config {
namespace {

using json = nlohmann::json;

struct Line {
  int number = 0;
  int indent = 0;
  std::string content;
};

// Splits `text` at the first ':' that is not inside quotes. Returns false when
// the line has no mapping colon.
bool SplitMapping(const std::string& text, std::string& key, std::string& value) {
  bool in_single = false;
  bool in_double = false;
  for (std::size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (c == '\'' && !in_double) in_single = !in_single;
    if (c == '"' && !in_single) in_double = !in_double;
    if (c == ':' && !in_single && !in_double) {
      key = shared::Trim(text.substr(0, i));
      value = shared::Trim(text.substr(i + 1));
      return !key.empty();
    }
  }
  return false;
}

// Removes a trailing " # comment" that is outside quotes.
std::string StripInlineComment(const std::string& value) {
  bool in_single = false;
  bool in_double = false;
  for (std::size_t i = 0; i < value.size(); ++i) {
    char c = value[i];
    if (c == '\'' && !in_double) in_single = !in_single;
    if (c == '"' && !in_single) in_double = !in_double;
    if (c == '#' && !in_single && !in_double && (i == 0 || value[i - 1] == ' ')) {
      return shared::Trim(value.substr(0, i));
    }
  }
  return value;
}

json ParseScalar(const std::string& raw) {
  std::string value = StripInlineComment(shared::Trim(raw));
  if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
                            (value.front() == '\'' && value.back() == '\''))) {
    return value.substr(1, value.size() - 2);
  }
  if (value == "true" || value == "True") return true;
  if (value == "false" || value == "False") return false;
  if (value == "null" || value == "Null" || value == "~") return nullptr;
  if (!value.empty()) {
    char* end = nullptr;
    const long long integer = std::strtoll(value.c_str(), &end, 10);
    if (end != nullptr && *end == '\0') return integer;
    const double number = std::strtod(value.c_str(), &end);
    if (end != nullptr && *end == '\0' && (value.find('.') != std::string::npos ||
                                           value.find('e') != std::string::npos ||
                                           value.find('E') != std::string::npos)) {
      return number;
    }
  }
  return value;
}

std::vector<Line> ReadLines(const std::string& text, std::string& error) {
  std::vector<Line> lines;
  std::vector<std::string> raw = shared::Split(text, '\n');
  for (std::size_t i = 0; i < raw.size(); ++i) {
    std::string line = raw[i];
    if (!line.empty() && line.back() == '\r') line.pop_back();
    int indent = 0;
    std::size_t pos = 0;
    while (pos < line.size() && line[pos] == ' ') {
      ++indent;
      ++pos;
    }
    if (pos < line.size() && line[pos] == '\t') {
      error = "tabs are not allowed for indentation (line " + std::to_string(i + 1) + ")";
      return lines;
    }
    std::string content = shared::Trim(line.substr(pos));
    if (content.empty() || content[0] == '#') continue;
    if (content == "---" || content == "...") {
      error = "multi-document YAML is not supported (line " + std::to_string(i + 1) + ")";
      return lines;
    }
    lines.push_back(Line{static_cast<int>(i + 1), indent, content});
  }
  return lines;
}

struct Frame {
  int indent;
  json* node;
};

}  // namespace

bool ParseYamlSubset(const std::string& text, json& out, std::string& error) {
  std::vector<Line> lines = ReadLines(text, error);
  if (!error.empty()) return false;

  out = json::object();
  std::vector<Frame> stack;
  stack.push_back(Frame{-1, &out});

  for (std::size_t i = 0; i < lines.size(); ++i) {
    const Line& line = lines[i];
    while (stack.size() > 1 && line.indent <= stack.back().indent) stack.pop_back();
    Frame& parent = stack.back();
    json* node = parent.node;

    if (shared::StartsWith(line.content, "-")) {
      if (!node->is_array()) {
        error = "list item outside a list (line " + std::to_string(line.number) + ")";
        return false;
      }
      std::string item = shared::Trim(line.content.substr(1));
      if (item.empty()) {
        node->push_back(json::object());
        stack.push_back(Frame{line.indent, &node->back()});
        continue;
      }
      std::string key;
      std::string value;
      if (SplitMapping(item, key, value)) {
        json object = json::object();
        object[key] = value.empty() ? json() : ParseScalar(value);
        node->push_back(std::move(object));
        stack.push_back(Frame{line.indent, &node->back()});
      } else {
        node->push_back(ParseScalar(item));
      }
      continue;
    }

    std::string key;
    std::string value;
    if (!SplitMapping(line.content, key, value)) {
      error = "expected 'key: value' (line " + std::to_string(line.number) + ")";
      return false;
    }
    if (!node->is_object()) {
      error = "mapping inside a list item needs indentation (line " +
              std::to_string(line.number) + ")";
      return false;
    }
    if (!value.empty()) {
      (*node)[key] = ParseScalar(value);
      continue;
    }

    // A key with no value opens either a map or a list; look at the next line.
    bool is_list = false;
    for (std::size_t next = i + 1; next < lines.size(); ++next) {
      if (lines[next].indent <= line.indent) break;
      is_list = shared::StartsWith(lines[next].content, "-");
      break;
    }
    (*node)[key] = is_list ? json::array() : json::object();
    stack.push_back(Frame{line.indent, &(*node)[key]});
  }
  return true;
}

}  // namespace mcode::config
