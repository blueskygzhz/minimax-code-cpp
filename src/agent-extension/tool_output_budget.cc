#include "agent-extension/tool_output_budget.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <vector>

#include "agent-extension/text_utf8.h"
#include "shared/strings.h"

namespace mcode::agent_extension {

namespace {

const char* const kReceiptTail =
    "Recover the needed facts from this artifact now, before answering, inferring, or searching "
    "another source.\n"
    "Search this artifact first with bounded rg/grep when available, then read the relevant "
    "ranges with read(path, offset, limit).\n"
    "If artifact search is unavailable, use bounded read directly.\n"
    "Do not read or print the entire artifact in a single call.\n"
    "When complete content is required, continue with bounded reads until all of it has been "
    "read.\n"
    "Do not treat this receipt as evidence.]";

constexpr std::size_t kSourceFieldBytes = 512;  // bounded before whitespace normalization
constexpr std::size_t kSourceLineBytes = 256;
constexpr std::size_t kToolNameBytes = 64;
constexpr std::int64_t kDefaultFallbackCap = 2048;

// `readReceiptSourceField`: `key="value"` for a non-empty string argument.
std::string ReceiptSourceField(const nlohmann::json& args, const char* key) {
  if (!args.contains(key) || !args[key].is_string()) return "";
  const std::string normalized = utf8::CollapseWhitespace(
      utf8::TakeStart(args[key].get<std::string>(), kSourceFieldBytes));
  return normalized.empty() ? "" : std::string(key) + "=" + utf8::JsonString(normalized);
}

// `readReceiptSource`: a short "where did this come from" anchor. A grep names its
// pattern and path together; other tools name the first of their known fields.
std::string ReceiptSource(const std::string& tool_name, const nlohmann::json& args) {
  if (!args.is_object()) return "";
  const std::string canonical = shared::ToLower(utf8::CollapseWhitespace(tool_name));
  if (canonical == "grep") {
    const std::string pattern = ReceiptSourceField(args, "pattern");
    std::string path = ReceiptSourceField(args, "path");
    if (path.empty()) path = ReceiptSourceField(args, "file_path");
    std::string joined;
    for (const std::string& field : {pattern, path}) {
      if (field.empty()) continue;
      if (!joined.empty()) joined += "; ";
      joined += field;
    }
    if (!joined.empty()) return joined;
  }
  for (const char* key : {"query", "url", "pattern", "path", "file_path"}) {
    const std::string source = ReceiptSourceField(args, key);
    if (!source.empty()) return source;
  }
  return "";
}

std::string ArtifactFormatInstruction(const ToolOutputArtifact& artifact) {
  return artifact.read_format == "chunked_jsonl_v1"
             ? "Artifact format: chunked JSONL; concatenate each chunk row's text field in index "
               "order."
             : "";
}

std::int64_t PositiveOrThrow(std::int64_t value, const std::string& field) {
  if (value <= 0) {
    throw std::invalid_argument("toolOutputBudgetExtension: " + field +
                                " must be a positive integer");
  }
  return value;
}

// The live override applies when it is a positive integer; anything else keeps the default.
std::int64_t ReadLiveMaxInlineBytes(const std::function<std::optional<std::int64_t>()>& get,
                                    std::int64_t fallback) {
  if (!get) return fallback;
  try {
    const std::optional<std::int64_t> value = get();
    return value && *value > 0 ? *value : fallback;
  } catch (...) {
    return fallback;
  }
}

void NotifyArtifactError(
    const std::function<void(const std::string&, const ToolOutputArtifactInput&)>& on_error,
    const std::string& message, const ToolOutputArtifactInput& input) {
  if (!on_error) return;
  try {
    on_error(message, input);
  } catch (...) {
    // Observability must not change the ToolResult returned to History.
  }
}

// Writes one artifact. A thrown error and an empty optional both report through on_error.
std::optional<ToolOutputArtifact> TryWrite(
    const std::function<std::optional<ToolOutputArtifact>(const ToolOutputArtifactInput&)>& write,
    const std::function<void(const std::string&, const ToolOutputArtifactInput&)>& on_error,
    const ToolOutputArtifactInput& input) {
  std::string message;
  try {
    if (std::optional<ToolOutputArtifact> artifact = write(input)) return artifact;
    message = "artifact write returned no reference";
  } catch (const std::exception& error) {
    message = error.what();
  } catch (...) {
    message = "unknown_error";
  }
  NotifyArtifactError(on_error, message, input);
  return std::nullopt;
}

ToolOutputArtifactInput BuildArtifactInput(const TurnCtx& turn, const std::string& tool_call_id,
                                           const std::string& tool_name,
                                           const nlohmann::json& args, const std::string& text,
                                           std::int64_t original_bytes, bool sensitive,
                                           const std::string& part = "") {
  ToolOutputArtifactInput input;
  input.turn = turn;
  input.tool_call_id = tool_call_id;
  input.tool_name = tool_name;
  input.args = args;
  input.text = text;
  input.original_bytes = original_bytes;
  input.sensitive = sensitive;
  input.part = part;
  return input;
}

}  // namespace

std::string RenderExternalizedReceipt(const ToolOutputArtifact& artifact,
                                      const std::string& tool_name,
                                      const nlohmann::json& args, bool is_error) {
  const std::string name = utf8::TruncateBytes(utf8::CollapseWhitespace(tool_name), kToolNameBytes);
  const std::string source = ReceiptSource(tool_name, args);
  const std::string format = ArtifactFormatInstruction(artifact);
  std::string text = "[Tool output externalized\nTool: " + (name.empty() ? "tool" : name) + "\n";
  if (!source.empty()) {
    text += "Source: " + utf8::TruncateBytes(source, kSourceLineBytes) + "\n";
  }
  if (is_error) text += "Result: error\n";
  text += "Artifact: " + artifact.reference;
  if (!format.empty()) text += "\n" + format;
  text += "\n\n";
  text += kReceiptTail;
  return text;
}

// Known reference behaviour, kept on purpose: when each half of the budget (ceil and
// floor of budget/2) covers the whole text, the head and the tail both take all of it,
// so the preview is text + notice + text (takeUtf8Start / takeUtf8End of
// tool-output-budget.ts).
std::string HeadTailPreview(const std::string& text, std::int64_t budget_bytes,
                            const std::string& notice) {
  const auto budget = static_cast<std::size_t>(budget_bytes);
  const std::size_t head = (budget + 1) / 2;
  const std::size_t tail = budget / 2;
  return utf8::TakeStart(text, head) + notice + utf8::TakeEnd(text, tail);
}

AgentExtension ToolOutputBudgetExtension(ToolOutputBudgetExtensionOptions options) {
  const std::int64_t max_inline = PositiveOrThrow(options.max_inline_bytes, "max_inline_bytes");
  const std::int64_t preview = PositiveOrThrow(
      options.fallback_preview_bytes.value_or(std::min(max_inline, kDefaultFallbackCap)),
      "fallback_preview_bytes");
  for (const auto& [tool, limit] : options.per_tool_max_inline_bytes) {
    PositiveOrThrow(limit, "perToolMaxInlineBytes." + tool);
  }
  auto per_tool = std::move(options.per_tool_max_inline_bytes);
  auto sensitive_tools = std::move(options.sensitive_tools);
  const bool read_available = options.read_tool_available;
  auto get_max = std::move(options.get_max_inline_bytes);
  auto write_artifact = std::move(options.write_artifact);
  auto on_error = std::move(options.on_artifact_error);

  return AgentExtension{
      options.id,
      options.description,
      [max_inline, preview, per_tool, sensitive_tools, read_available, get_max, write_artifact,
       on_error](ExtensionApi& api) {
        api.AfterToolCallHandler([max_inline, preview, per_tool, sensitive_tools, read_available,
                                  get_max, write_artifact, on_error](
                                     const ToolCallCtx& ctx, const std::string& text,
                                     bool is_error) -> std::optional<std::string> {
          // A receipt is only useful when this Turn can read the artifact back.
          if (text.empty() || !read_available) return std::nullopt;
          const auto tool = per_tool.find(ctx.tool_name);
          const std::int64_t limit = tool != per_tool.end()
                                         ? tool->second
                                         : ReadLiveMaxInlineBytes(get_max, max_inline);
          const auto original_bytes = static_cast<std::int64_t>(text.size());
          if (original_bytes <= limit) return std::nullopt;

          const nlohmann::json args = ctx.args != nullptr ? *ctx.args : nlohmann::json();
          const ToolOutputArtifactInput input =
              BuildArtifactInput(ctx.turn, ctx.tool_call_id, ctx.tool_name, args, text,
                                 original_bytes, sensitive_tools.count(ctx.tool_name) > 0);
          if (write_artifact) {
            if (std::optional<ToolOutputArtifact> artifact =
                    TryWrite(write_artifact, on_error, input)) {
              return RenderExternalizedReceipt(*artifact, ctx.tool_name, args, is_error);
            }
          }
          // Fallback: keep a bounded head/tail preview when the artifact is not persisted.
          const std::string notice = "\n\n[tool output truncated: " +
                                     std::to_string(original_bytes) +
                                     " bytes; artifact persistence failed]\n\n";
          return HeadTailPreview(text, preview, notice);
        });
      }};
}

AgentExtension WebSearchContentBudgetExtension(WebSearchContentBudgetExtensionOptions options) {
  if (options.max_content_bytes <= 0) {
    throw std::invalid_argument(
        "webSearchContentBudgetExtension: max_content_bytes must be a positive integer");
  }
  const std::int64_t max_content = options.max_content_bytes;
  const bool read_available = options.read_tool_available;
  auto write_artifact = std::move(options.write_artifact);
  auto on_error = std::move(options.on_artifact_error);

  return AgentExtension{
      "web-search-content-budget",
      "Write every web_search page content to its own artifact and keep a bounded head/tail "
      "inline.",
      [max_content, read_available, write_artifact, on_error](ExtensionApi& api) {
        api.AfterToolCallHandler([max_content, read_available, write_artifact, on_error](
                                     const ToolCallCtx& ctx, const std::string& text,
                                     bool is_error) -> std::optional<std::string> {
          if (ctx.tool_name != "web_search" || is_error || !read_available || !write_artifact) {
            return std::nullopt;
          }
          nlohmann::ordered_json payload = nlohmann::ordered_json::parse(text, nullptr, false);
          if (payload.is_discarded() || !payload.is_object() || !payload.contains("results") ||
              !payload["results"].is_array()) {
            return std::nullopt;
          }
          const nlohmann::json args = ctx.args != nullptr ? *ctx.args : nlohmann::json();
          nlohmann::ordered_json results = payload["results"];

          struct Page {
            std::size_t index;
            std::string text;
          };
          std::vector<Page> pages;
          for (std::size_t i = 0; i < results.size(); ++i) {
            const nlohmann::ordered_json& result = results[i];
            if (result.is_object() && result.contains("content") && result["content"].is_string() &&
                !result["content"].get<std::string>().empty()) {
              pages.push_back(Page{i, result["content"].get<std::string>()});
            }
          }
          if (pages.empty()) return std::nullopt;

          std::vector<ToolOutputArtifact> artifacts;
          for (const Page& page : pages) {
            char part[16];
            std::snprintf(part, sizeof(part), "result-%02zu", page.index + 1);
            const ToolOutputArtifactInput input = BuildArtifactInput(
                ctx.turn, ctx.tool_call_id, "web_search", args, page.text,
                static_cast<std::int64_t>(page.text.size()), false, part);
            std::optional<ToolOutputArtifact> artifact = TryWrite(write_artifact, on_error, input);
            // A failed page leaves the whole result alone.
            if (!artifact) return std::nullopt;
            artifacts.push_back(*artifact);
          }

          for (std::size_t position = 0; position < pages.size(); ++position) {
            const Page& page = pages[position];
            const ToolOutputArtifact& artifact = artifacts[position];
            const auto bytes = static_cast<std::int64_t>(page.text.size());
            std::string inline_text = page.text;
            if (bytes > max_content) {
              const std::string format = ArtifactFormatInstruction(artifact);
              const std::string notice = "\n\n[web_search content truncated: " +
                                         std::to_string(bytes) +
                                         " bytes; middle omitted. Full content: content_file" +
                                         (format.empty() ? "" : ". " + format) + "]\n\n";
              inline_text = HeadTailPreview(page.text, max_content, notice);
            }
            // Same field order as the service's page, with `content_file` right after `content`.
            const nlohmann::ordered_json original = results[page.index];
            nlohmann::ordered_json next = nlohmann::ordered_json::object();
            for (auto it = original.begin(); it != original.end(); ++it) {
              const std::string key = it.key();
              if (key == "content_file") continue;
              if (key == "content") {
                next["content"] = inline_text;
                next["content_file"] = artifact.reference;
              } else {
                next[key] = it.value();
              }
            }
            results[page.index] = next;
          }
          payload["results"] = results;
          return payload.dump(2);
        });
      }};
}

}  // namespace mcode::agent_extension
