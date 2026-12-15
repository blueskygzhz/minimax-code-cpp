#include "agent-extension/source_reference.h"

#include <algorithm>

#include "agent-extension/source_reference_utils.h"
#include "shared/strings.h"

namespace mcode::agent_extension {

namespace {

std::string FileDisplayName(const std::string& path) {
  const std::size_t slash = path.find_last_of("/\\");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string NormalizeFilePath(const std::string& value) {
  std::string out = shared::ReplaceAll(value, "\\", "/");
  while (out.size() > 1 && out.back() == '/') out.pop_back();
  return out;
}

bool IsFileReadTool(const std::string& name) {
  const std::string normalized = NormalizeToolName(name);
  return normalized == "read" || normalized == "read_file";
}

bool IsTemporaryPath(const std::string& path) {
  for (const char* marker : {"/tmp/", "/var/tmp/", "/.cache/"}) {
    if (path.find(marker) != std::string::npos) return true;
  }
  return false;
}

// Paths a shell command names literally, minus obvious non-file words.
std::vector<std::string> ShellPaths(const std::string& command) {
  std::vector<std::string> paths;
  std::string token;
  auto flush = [&paths, &token]() {
    if (token.empty()) return;
    const bool looks_like_path =
        token.find('/') != std::string::npos ||
        (token.find('.') != std::string::npos && token.front() != '-' && token.front() != '.');
    if (looks_like_path && token.rfind("http", 0) != 0 && !IsTemporaryPath(token) &&
        token.size() < 512) {
      paths.push_back(token);
    }
    token.clear();
  };
  for (char c : command) {
    if (c == ' ' || c == '\t' || c == '\n' || c == ';' || c == '|' || c == '&' || c == '>' ||
        c == '<' || c == '(' || c == ')' || c == '"' || c == '\'') {
      flush();
      continue;
    }
    token.push_back(c);
  }
  flush();
  return paths;
}

void AddUrl(const std::string& value, std::vector<std::string>& urls) {
  const std::string trimmed = shared::Trim(value);
  if (!SafeHttpUrl(trimmed)) return;
  if (std::find(urls.begin(), urls.end(), trimmed) != urls.end()) return;
  urls.push_back(trimmed);
}

// Scans a result text for http(s) URLs, stopping at whitespace or quotes.
void AddUrlsFromText(const std::string& text, std::vector<std::string>& urls) {
  std::size_t i = 0;
  while (i < text.size()) {
    const std::size_t http = text.find("http", i);
    if (http == std::string::npos) return;
    std::size_t end = http;
    while (end < text.size()) {
      const char c = text[end];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '"' || c == '\'' || c == '<' ||
          c == '>' || c == ')' || c == ']' || c == '`') {
        break;
      }
      ++end;
    }
    AddUrl(text.substr(http, end - http), urls);
    i = end == http ? http + 4 : end;
  }
}

std::string NormalizeMcpServerName(const std::string& value) {
  std::string server = value;
  // The host appends an `_h<16 hex>` instance suffix.
  const std::size_t hash = server.rfind("_h");
  if (hash != std::string::npos && server.size() - hash >= 18) {
    bool hex = true;
    for (std::size_t i = hash + 2; i < server.size(); ++i) {
      if (!std::isxdigit(static_cast<unsigned char>(server[i]))) hex = false;
    }
    if (hex) server = server.substr(0, hash);
  }
  return shared::ReplaceAll(server, "_", "-");
}

}  // namespace

ToolSourceAdapter FileSourceAdapter() {
  return [](const ToolSourceAdapterInput& input) {
    std::vector<ToolSourceReference> references;
    std::vector<std::string> paths;
    if (IsFileReadTool(input.tool_name) && input.args.is_object()) {
      for (const char* key : {"path", "file_path", "filePath"}) {
        if (!input.args.contains(key)) continue;
        if (std::optional<std::string> path = ReadNonEmptyString(input.args[key])) {
          paths.push_back(*path);
          break;
        }
      }
    }
    if (NormalizeToolName(input.tool_name) == "bash" && input.args.is_object()) {
      if (std::optional<std::string> command = ReadNonEmptyString(input.args.value("command",
                                                                                   nlohmann::json()))) {
        for (const std::string& path : ShellPaths(*command)) paths.push_back(path);
      }
    }
    for (const std::string& path : paths) {
      if (IsTemporaryPath(path)) continue;
      ToolSourceReference reference;
      reference.type = "file";
      reference.source_id = "file:" + Base64Url(NormalizeFilePath(path));
      reference.name = FileDisplayName(path);
      reference.tool_call_id = input.tool_call_id;
      reference.tool_name = input.tool_name;
      reference.path = path;
      references.push_back(std::move(reference));
    }
    return references;
  };
}

ToolSourceAdapter WebSourceAdapter() {
  return [](const ToolSourceAdapterInput& input) {
    std::vector<std::string> urls;
    if (input.args.is_object()) {
      for (const char* key : {"url", "uri"}) {
        if (input.args.contains(key)) {
          if (std::optional<std::string> value = ReadNonEmptyString(input.args[key])) {
            AddUrl(*value, urls);
          }
        }
      }
      for (const char* key : {"query", "q"}) {
        if (input.args.contains(key)) {
          if (std::optional<std::string> value = ReadNonEmptyString(input.args[key])) {
            AddUrlsFromText(*value, urls);
          }
        }
      }
    }
    AddUrlsFromText(input.result_text, urls);
    std::vector<ToolSourceReference> references;
    for (const std::string& url : urls) {
      ToolSourceReference reference;
      reference.type = "web";
      reference.source_id = "web:" + Base64Url(url);
      reference.name = url;
      reference.tool_call_id = input.tool_call_id;
      reference.tool_name = input.tool_name;
      reference.url = url;
      references.push_back(std::move(reference));
    }
    return references;
  };
}

ToolSourceAdapter McpSourceAdapter() {
  return [](const ToolSourceAdapterInput& input) {
    std::vector<ToolSourceReference> references;
    std::optional<McpToolName> parsed = ParseMcpToolName(input.tool_name);
    if (!parsed) return references;
    const std::string server = NormalizeMcpServerName(parsed->server);
    ToolSourceReference reference;
    reference.type = "mcp";
    reference.source_id = "mcp:" + Base64Url(server);
    reference.name = server;
    if (server != parsed->server) reference.provider = parsed->server;
    reference.tool_call_id = input.tool_call_id;
    reference.tool_name = parsed->tool;
    references.push_back(std::move(reference));
    return references;
  };
}

std::vector<ToolSourceAdapter> DefaultSourceAdapters() {
  return {FileSourceAdapter(), WebSourceAdapter(), McpSourceAdapter()};
}

AgentExtension SourceReferenceExtension(SourceReferenceExtensionOptions options) {
  auto adapters = options.adapters.empty() ? DefaultSourceAdapters()
                                           : std::move(options.adapters);
  auto on_references = std::move(options.on_references);

  return AgentExtension{
      options.id,
      options.description,
      [adapters, on_references](ExtensionApi& api) {
        api.AfterToolCallHandler([adapters, on_references](const ToolCallCtx& ctx,
                                                           const std::string& text, bool is_error)
                                     -> std::optional<std::string> {
          ToolSourceAdapterInput input;
          input.tool_call_id = ctx.tool_call_id;
          input.tool_name = ctx.tool_name;
          input.args = ctx.args != nullptr ? *ctx.args : nlohmann::json();
          input.result_text = text;
          input.is_error = is_error;
          input.turn = ctx.turn;
          std::vector<ToolSourceReference> references;
          for (const ToolSourceAdapter& adapter : adapters) {
            for (ToolSourceReference& reference : adapter(input)) {
              references.push_back(std::move(reference));
            }
          }
          if (!references.empty() && on_references) on_references(references);
          // Provenance never changes the model-visible tool text.
          return std::nullopt;
        });
      }};
}

}  // namespace mcode::agent_extension
