#include "agent-tools/ptc_sdk.h"

#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace mcode::agent_tools {
namespace {

using Json = nlohmann::ordered_json;

// Deepest schema the renderer follows before it gives up with `unknown` (schemaType depth > 12).
constexpr int kMaxSchemaDepth = 12;

// The ToolResult declaration printed before every SDK (the reference's header lines, verbatim).
const char* const kToolResultHeader[] = {
    R"SDK(type ToolResult<T = Record<string, unknown> | undefined> = {)SDK",
    R"SDK(  status: "complete" | "truncated" | "resized" | "omitted" | "failed" | "unverified"; // check it first)SDK",
    R"SDK(  isError: boolean; // always present; check it before using output or data)SDK",
    R"SDK(  output?: string; // tool text: command output, search results, read lines with line-number prefixes (file text is data.content); on failure the tool's own error text)SDK",
    R"SDK(  data: T; // native tools: the type below, {} when the call did not run or a hook changed the result; MCP: structuredContent or undefined)SDK",
    R"SDK(  refs?: Array<{ uri: string; mimeType?: string }>;)SDK",
    R"SDK(  // only says whether output was cut; it never contains the tool text)SDK",
    R"SDK(  truncation: { truncated: boolean | "unknown"; hasMore?: boolean; nextOffset?: number; offsetUnit?: string; fullOutputPath?: string; continuationHint?: Record<string, unknown> };)SDK",
    R"SDK(  error?: { code: string; message: string; retryable?: boolean; toolCallId: string; raw?: unknown }; // only when isError)SDK",
    R"SDK(};)SDK",
};

const char* const kDeclareOpen = R"SDK(declare const tools: {)SDK";
const char* const kDeclareClose = R"SDK(};)SDK";
const char* const kValidationNote =
    R"SDK(// Arguments are validated against each tool's schema when called; an invalid argument returns isError.)SDK";

// JSON.stringify of a string: the quoted JSON text.
std::string QuoteJson(const std::string& text) { return Json(text).dump(); }

// JSON.stringify of a number. Integral values print without a fraction, as in JavaScript.
std::string JsNumber(const Json& value) {
  if (value.is_number_integer()) return value.dump();
  const double number = value.get<double>();
  if (!std::isfinite(number)) return "null";
  if (number == 0) return "0";
  if (number == std::trunc(number) && std::fabs(number) < 1e21) {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.0f", number);
    return buffer;
  }
  return value.dump();
}

// literalType: JSON.stringify of a primitive literal; anything else is `unknown`.
std::string LiteralType(const Json& value) {
  if (value.is_null()) return "null";
  if (value.is_string()) return QuoteJson(value.get<std::string>());
  if (value.is_boolean()) return value.get<bool>() ? "true" : "false";
  if (value.is_number()) return JsNumber(value);
  return "unknown";
}

// Number of UTF-8 bytes of the code point that starts with `lead`.
std::size_t Utf8Length(unsigned char lead) {
  if (lead < 0x80) return 1;
  if ((lead >> 5) == 0x6) return 2;
  if ((lead >> 4) == 0xE) return 3;
  if ((lead >> 3) == 0x1E) return 4;
  return 1;
}

// `text.replace(/[^\w$]/gu, '_')`: each code point outside ASCII letters, digits, `_` and `$` becomes
// one underscore.
std::string SanitizeIdentifier(const std::string& text) {
  std::string out;
  for (std::size_t i = 0; i < text.size();) {
    const unsigned char lead = static_cast<unsigned char>(text[i]);
    const std::size_t length = Utf8Length(lead);
    const bool word = length == 1 && (std::isalnum(lead) || lead == '_' || lead == '$');
    out += word ? static_cast<char>(lead) : '_';
    i += length;
  }
  return out;
}

// `value.replace(/~1/gu, '/').replace(/~0/gu, '~')`, the JSON pointer unescape of the reference.
std::string UnescapePointer(const std::string& part) {
  std::string out;
  for (std::size_t i = 0; i < part.size(); ++i) {
    if (part[i] == '~' && i + 1 < part.size() && part[i + 1] == '1') {
      out += '/';
      ++i;
    } else if (part[i] == '~' && i + 1 < part.size() && part[i + 1] == '0') {
      out += '~';
      ++i;
    } else {
      out += part[i];
    }
  }
  return out;
}

// JavaScript's String.prototype.trim for the whitespace a schema description carries.
std::string JsTrim(const std::string& text) {
  auto is_space_at = [&text](std::size_t i, std::size_t& length) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    length = 1;
    if (c == ' ' || (c >= '\t' && c <= '\r')) return true;
    if (c == 0xC2 && i + 1 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0xA0) {
      length = 2;  // U+00A0
      return true;
    }
    if (c == 0xEF && i + 2 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0xBB &&
        static_cast<unsigned char>(text[i + 2]) == 0xBF) {
      length = 3;  // U+FEFF
      return true;
    }
    if (c == 0xE3 && i + 2 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0x80 &&
        static_cast<unsigned char>(text[i + 2]) == 0x80) {
      length = 3;  // U+3000
      return true;
    }
    return false;
  };
  std::size_t begin = 0;
  while (begin < text.size()) {
    std::size_t length = 0;
    if (!is_space_at(begin, length)) break;
    begin += length;
  }
  std::size_t end = text.size();
  while (end > begin) {
    // Walk back over one code point, then check whether it is whitespace.
    std::size_t start = end - 1;
    while (start > begin && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) --start;
    std::size_t length = 0;
    if (!is_space_at(start, length) || start + length != end) break;
    end = start;
  }
  return text.substr(begin, end - begin);
}

// schemaDescription: the trimmed description with every line break turned into a space; absent or
// empty descriptions give nothing.
std::optional<std::string> SchemaDescription(const Json& schema) {
  if (!schema.is_object()) return std::nullopt;
  auto it = schema.find("description");
  if (it == schema.end() || !it->is_string()) return std::nullopt;
  const std::string trimmed = JsTrim(it->get<std::string>());
  std::string out;
  for (std::size_t i = 0; i < trimmed.size(); ++i) {
    const char c = trimmed[i];
    if (c == '\r') {
      out += ' ';
      if (i + 1 < trimmed.size() && trimmed[i + 1] == '\n') ++i;
    } else if (c == '\n') {
      out += ' ';
    } else if (c == '\xE2' && i + 2 < trimmed.size() &&
               static_cast<unsigned char>(trimmed[i + 1]) == 0x80 &&
               (static_cast<unsigned char>(trimmed[i + 2]) == 0xA8 ||
                static_cast<unsigned char>(trimmed[i + 2]) == 0xA9)) {
      out += ' ';  // U+2028 or U+2029
      i += 2;
    } else {
      out += c;
    }
  }
  if (out.empty()) return std::nullopt;
  return out;
}

struct Alias {
  std::string name;
  std::string type;
};

// The local `$ref` aliases of one tool (RefAliases in the reference). `names` is shared by every
// tool of the SDK so alias names stay unique across the whole declaration block.
struct RefAliases {
  const Json* root = nullptr;
  std::string prefix;
  std::set<std::string>* names = nullptr;
  std::map<std::string, Alias> by_ref;
  std::vector<std::string> order;  // by_ref keys in first-use order
  std::map<std::string, std::set<std::string>> unguarded_uses;
};

struct RefScope {
  RefAliases* refs = nullptr;
  std::set<std::string> unguarded;  // refs being rendered that would be reached without a member
  std::optional<std::string> owner;  // the innermost of `unguarded`
};

struct Member {
  std::string text;
  std::optional<std::string> description;
};

std::string AliasName(const std::string& ref, RefAliases& refs) {
  const std::size_t slash = ref.rfind('/');
  const std::string raw = slash == std::string::npos ? ref : ref.substr(slash + 1);
  const std::string segment = SanitizeIdentifier(UnescapePointer(raw));
  const std::string base = refs.prefix + (segment.empty() ? std::string("Ref") : segment);
  std::string name = base;
  for (int suffix = 2; refs.names->count(name) != 0; ++suffix) {
    name = base + "_" + std::to_string(suffix);
  }
  refs.names->insert(name);
  return name;
}

// resolveLocalRef: `#/a/b` resolves against the tool's own schema; anything else resolves to nothing.
const Json* ResolveLocalRef(const Json& ref, const Json& root) {
  if (!ref.is_string()) return nullptr;
  const std::string text = ref.get<std::string>();
  if (text.rfind("#/", 0) != 0) return nullptr;
  const std::string path = text.substr(2);
  const Json* node = &root;
  std::size_t begin = 0;
  for (;;) {
    const std::size_t end = path.find('/', begin);
    const std::string part =
        UnescapePointer(path.substr(begin, end == std::string::npos ? std::string::npos : end - begin));
    if (!node->is_object()) return nullptr;
    auto it = node->find(part);
    if (it == node->end()) return nullptr;
    node = &*it;
    if (end == std::string::npos) break;
    begin = end + 1;
  }
  return node->is_object() ? node : nullptr;
}

// Whether `ref` is in `targets` or reaches one of them through unguarded uses.
bool ReachesAny(const std::string& ref, const std::set<std::string>& targets, const RefAliases& refs) {
  if (targets.empty()) return false;
  std::set<std::string> seen;
  std::vector<std::string> pending{ref};
  while (!pending.empty()) {
    const std::string next = pending.back();
    pending.pop_back();
    if (targets.count(next) != 0) return true;
    if (!seen.insert(next).second) continue;
    auto uses = refs.unguarded_uses.find(next);
    if (uses == refs.unguarded_uses.end()) continue;
    for (const std::string& use : uses->second) pending.push_back(use);
  }
  return false;
}

std::string SchemaType(const Json& value, int depth, RefScope& scope);

// refType: a `$ref` as the alias it names, rendering the alias on first use.
std::string RefType(const Json& ref, RefScope& scope) {
  const Json* target = ResolveLocalRef(ref, *scope.refs->root);
  if (target == nullptr || !ref.is_string() ||
      ReachesAny(ref.get<std::string>(), scope.unguarded, *scope.refs)) {
    return "unknown";
  }
  const std::string key = ref.get<std::string>();
  if (scope.owner) scope.refs->unguarded_uses[*scope.owner].insert(key);
  auto known = scope.refs->by_ref.find(key);
  if (known != scope.refs->by_ref.end()) return known->second.name;
  Alias alias{AliasName(key, *scope.refs), "unknown"};
  scope.refs->by_ref[key] = alias;
  scope.refs->order.push_back(key);
  RefScope inner{scope.refs, scope.unguarded, key};
  inner.unguarded.insert(key);
  const std::string type = SchemaType(*target, 0, inner);
  scope.refs->by_ref[key].type = type;
  return alias.name;
}

// compositeSchemaType: enum, anyOf/oneOf, allOf and a list of types. nullopt when none applies.
std::optional<std::string> CompositeSchemaType(const Json& value, int depth, RefScope& scope) {
  auto enum_it = value.find("enum");
  if (enum_it != value.end() && enum_it->is_array()) {
    std::string out;
    for (const Json& entry : *enum_it) {
      if (!out.empty()) out += " | ";
      out += LiteralType(entry);
    }
    return out.empty() ? std::string("never") : out;
  }
  // `value.anyOf ?? value.oneOf`: a null anyOf falls through to oneOf.
  const Json* union_value = nullptr;
  auto any_it = value.find("anyOf");
  auto one_it = value.find("oneOf");
  if (any_it != value.end() && !any_it->is_null()) {
    union_value = &*any_it;
  } else if (one_it != value.end()) {
    union_value = &*one_it;
  }
  if (union_value != nullptr && union_value->is_array()) {
    std::string out;
    for (const Json& entry : *union_value) {
      if (!out.empty()) out += " | ";
      out += "(" + SchemaType(entry, depth + 1, scope) + ")";
    }
    return out.empty() ? std::string("never") : out;
  }
  auto all_it = value.find("allOf");
  if (all_it != value.end() && all_it->is_array()) {
    std::string out;
    for (const Json& entry : *all_it) {
      if (!out.empty()) out += " & ";
      out += "(" + SchemaType(entry, depth + 1, scope) + ")";
    }
    return out.empty() ? std::string("unknown") : out;
  }
  auto type_it = value.find("type");
  if (type_it != value.end() && type_it->is_array()) {
    std::string out;
    for (const Json& type : *type_it) {
      Json copy = value;
      copy["type"] = type;
      if (!out.empty()) out += " | ";
      out += SchemaType(copy, depth + 1, scope);
    }
    return out;
  }
  return std::nullopt;
}

// objectMembers: one member per property, in declaration order, then the index signature.
std::vector<Member> ObjectMembers(const Json& value, int depth, RefScope& scope) {
  std::set<std::string> required;
  auto required_it = value.find("required");
  if (required_it != value.end() && required_it->is_array()) {
    for (const Json& name : *required_it) {
      if (name.is_string()) required.insert(name.get<std::string>());
    }
  }
  Json empty_properties = Json::object();
  auto properties_it = value.find("properties");
  const Json& properties =
      properties_it != value.end() && properties_it->is_object() ? *properties_it : empty_properties;
  // An object member may name an alias still being rendered, so it starts a fresh scope.
  RefScope member_scope{scope.refs, {}, std::nullopt};
  std::vector<Member> members;
  for (auto it = properties.begin(); it != properties.end(); ++it) {
    const std::string key = it.key();
    Member member;
    member.text = QuoteJson(key) + (required.count(key) != 0 ? "" : "?") + ": " +
                  SchemaType(it.value(), depth + 1, member_scope) + ";";
    member.description = SchemaDescription(it.value());
    members.push_back(std::move(member));
  }
  auto additional_it = value.find("additionalProperties");
  const bool additional_false =
      additional_it != value.end() && additional_it->is_boolean() && !additional_it->get<bool>();
  if (!members.empty() && !additional_false) {
    members.push_back(Member{"[key: string]: unknown;", std::nullopt});
  }
  return members;
}

// objectSchemaType: an inline object literal type, or a Record when there are no members.
std::string ObjectSchemaType(const Json& value, int depth, RefScope& scope) {
  const std::vector<Member> members = ObjectMembers(value, depth, scope);
  if (members.empty()) {
    auto additional_it = value.find("additionalProperties");
    std::string value_type;
    if (additional_it != value.end() && additional_it->is_boolean() && !additional_it->get<bool>()) {
      value_type = "never";
    } else if (additional_it != value.end()) {
      value_type = SchemaType(*additional_it, depth + 1, scope);
    } else {
      value_type = "unknown";
    }
    return "Record<string, " + value_type + ">";
  }
  std::string out = "{ ";
  for (std::size_t i = 0; i < members.size(); ++i) {
    if (i != 0) out += " ";
    out += members[i].text;
  }
  return out + " }";
}

// typedSchemaType: the `type` keyword of a schema that has no composite form.
std::string TypedSchemaType(const Json& value, int depth, RefScope& scope) {
  auto type_it = value.find("type");
  if (type_it == value.end() || !type_it->is_string()) return "unknown";
  const std::string type = type_it->get<std::string>();
  if (type == "null") return "null";
  if (type == "boolean" || type == "string") return type;
  if (type == "number" || type == "integer") return "number";
  if (type == "array") {
    // An array item may name an alias still being rendered.
    RefScope item_scope{scope.refs, {}, std::nullopt};
    auto items_it = value.find("items");
    const std::string item_type =
        items_it == value.end() ? std::string("unknown") : SchemaType(*items_it, depth + 1, item_scope);
    return "Array<" + item_type + ">";
  }
  if (type == "object") return ObjectSchemaType(value, depth, scope);
  return "unknown";
}

// schemaType: any schema as a TypeScript type.
std::string SchemaType(const Json& value, int depth, RefScope& scope) {
  if (value.is_boolean() && !value.get<bool>()) return "never";
  if (!value.is_object() || depth > kMaxSchemaDepth) return "unknown";
  if (value.contains("$ref")) return RefType(value["$ref"], scope);
  if (value.contains("const")) return LiteralType(value["const"]);
  if (std::optional<std::string> composite = CompositeSchemaType(value, depth, scope)) {
    return *composite;
  }
  return TypedSchemaType(value, depth, scope);
}

// topLevelMembers: the members of a root object type, or nullopt when the signature stays one line.
std::optional<std::vector<Member>> TopLevelMembers(const Json& schema, RefScope& scope) {
  if (!schema.is_object() || schema.contains("$ref") || schema.contains("const")) return std::nullopt;
  auto type_it = schema.find("type");
  if (type_it == schema.end() || !type_it->is_string() || type_it->get<std::string>() != "object") {
    return std::nullopt;
  }
  // The composite check runs first, and what it renders stays rendered even when it is discarded.
  if (CompositeSchemaType(schema, 0, scope)) return std::nullopt;
  std::vector<Member> members = ObjectMembers(schema, 0, scope);
  if (members.empty()) return std::nullopt;
  return members;
}

struct ToolSignature {
  std::vector<std::string> aliases;
  std::vector<std::string> lines;
};

// toolSignature: the member lines of one child tool, and the aliases its refs need.
ToolSignature RenderToolSignature(const std::string& name, const Json& schema,
                                  const std::string& result, std::set<std::string>& alias_names) {
  RefAliases refs;
  refs.root = &schema;
  refs.prefix = "T_" + SanitizeIdentifier(name) + "_";
  refs.names = &alias_names;
  RefScope scope{&refs, {}, std::nullopt};
  ToolSignature signature;
  if (std::optional<std::vector<Member>> members = TopLevelMembers(schema, scope)) {
    signature.lines.push_back("  " + QuoteJson(name) + ": (args: {");
    for (const Member& member : *members) {
      std::string line = "    " + member.text;
      if (member.description) line += " // " + *member.description;
      signature.lines.push_back(line);
    }
    signature.lines.push_back("  }) => " + result + ";");
  } else {
    signature.lines.push_back("  " + QuoteJson(name) + ": (args: " + SchemaType(schema, 0, scope) +
                              ") => " + result + ";");
  }
  for (const std::string& key : refs.order) {
    const Alias& alias = refs.by_ref[key];
    signature.aliases.push_back("type " + alias.name + " = " + alias.type + ";");
  }
  return signature;
}

}  // namespace

std::string RenderPtcToolSdk(const std::vector<PtcSdkTool>& tools) {
  std::set<std::string> alias_names;
  std::vector<ToolSignature> signatures;
  signatures.reserve(tools.size());
  for (const PtcSdkTool& tool : tools) {
    signatures.push_back(
        RenderToolSignature(tool.name, tool.schema, "Promise<ToolResult>", alias_names));
  }
  std::vector<std::string> lines;
  for (const char* header : kToolResultHeader) lines.emplace_back(header);
  for (const ToolSignature& signature : signatures) {
    lines.insert(lines.end(), signature.aliases.begin(), signature.aliases.end());
  }
  lines.emplace_back(kDeclareOpen);
  for (std::size_t i = 0; i < tools.size(); ++i) {
    // Each description line is a comment; split on '\n' only, as the reference does.
    const std::string& description = tools[i].description;
    std::size_t begin = 0;
    for (;;) {
      const std::size_t end = description.find('\n', begin);
      lines.push_back("  // " + description.substr(begin, end == std::string::npos
                                                          ? std::string::npos
                                                          : end - begin));
      if (end == std::string::npos) break;
      begin = end + 1;
    }
    lines.insert(lines.end(), signatures[i].lines.begin(), signatures[i].lines.end());
  }
  lines.emplace_back(kDeclareClose);
  lines.emplace_back(kValidationNote);
  std::string out;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (i != 0) out += "\n";
    out += lines[i];
  }
  return out;
}

}  // namespace mcode::agent_tools
