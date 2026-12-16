#include "agent-tools/builtin_tools.h"

#include <algorithm>
#include <cstdio>
#include <iomanip>
#include <sstream>
#include <vector>

#include "agent-tools/fs_util.h"
#include "shared/strings.h"

namespace mcode::agent_tools {
namespace fs = std::filesystem;
namespace {

using json = nlohmann::json;

constexpr const char* kEmptyFileReminder =
    "<system-reminder>Warning: the file exists but the contents are empty.</system-reminder>";

std::string NumberLine(const std::string& line, std::size_t number) {
  std::ostringstream out;
  out << std::setw(6) << number << "\xe2\x86\x92" << line;
  return out.str();
}

// Prefixes each line with "<n>\u2192" (cat -n style, six wide). A trailing
// newline keeps its byte but is not itself numbered.
std::string AddLineNumbers(const std::string& content, std::size_t start_line) {
  if (content.empty()) return content;
  const bool ends_with_newline = content.back() == '\n';
  std::string body = ends_with_newline ? content.substr(0, content.size() - 1) : content;
  std::vector<std::string> lines = SplitLines(body);
  std::string out;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) out += '\n';
    out += NumberLine(lines[i], start_line + i);
  }
  if (ends_with_newline) out += '\n';
  return out;
}

class ReadTool : public agent_core::Tool {
 public:
  explicit ReadTool(fs::path workspace) : workspace_(std::move(workspace)) {
    definition_.name = "read";
    definition_.execution_mode = agent_core::ToolExecutionMode::kParallel;
    definition_.description =
        "Reads a file from the local filesystem.\n\n"
        "- `path` can be workspace-relative or absolute.\n"
        "- Text reads return up to 2000 lines, subject to byte limits. Use `offset` and `limit` "
        "to read only the part you need.\n"
        "- Text results include line numbers starting at 1.\n"
        "- Directories, missing files, unsupported binary files, and empty files return an error "
        "or system reminder.";
    definition_.schema = {
        {"type", "object"},
        {"properties",
         {{"path", {{"type", "string"}, {"description", "Workspace-relative or absolute local file path."}}},
          {"offset", {{"type", "number"}, {"description", "Starting line for text files (1-indexed)."}}},
          {"limit", {{"type", "number"}, {"description", "Maximum number of text lines to read."}}}}},
        {"required", json::array({"path"})}};
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const json& args) override {
    std::string path_text;
    if (std::string error = ReadRequiredString(args, "path", path_text); !error.empty()) {
      return {definition_.name, error, true};
    }
    fs::path path = ResolvePath(workspace_, path_text);
    const ReadFileKind kind = GetReadFileKind(path);
    if (kind == ReadFileKind::kDirectory) {
      return {definition_.name, "Path is a directory: " + path_text, true};
    }
    if (kind == ReadFileKind::kOther) {
      return {definition_.name, "Cannot read non-regular file: " + path_text, true};
    }
    std::optional<std::string> bytes = ReadFileBytes(path);
    if (!bytes) return {definition_.name, "File not found or unreadable: " + path_text, true};
    std::optional<std::string> decoded_text = DecodeReadText(*bytes);
    if (!decoded_text) {
      return {definition_.name, "Refusing to read binary or unsupported text encoding file: " + path_text,
              true};
    }

    std::vector<std::string> lines = SplitLines(*decoded_text);
    const std::size_t total = lines.size();
    if (total == 0) return {definition_.name, kEmptyFileReminder, false};

    std::size_t start = 0;
    if (std::optional<std::int64_t> offset = ReadOptionalInt(args, "offset");
        offset && *offset > 1) {
      start = static_cast<std::size_t>(*offset - 1);
    }
    if (start >= total) {
      return {definition_.name,
              "Offset " + std::to_string(start + 1) + " is beyond end of file (" +
                  std::to_string(total) + " lines total)",
              true};
    }

    std::size_t end = total;
    std::size_t user_limited = 0;
    if (std::optional<std::int64_t> limit = ReadOptionalInt(args, "limit");
        limit && *limit > 0) {
      end = std::min(total, start + static_cast<std::size_t>(*limit));
      user_limited = end - start;
    }

    const bool trailing_newline = end == total && !decoded_text->empty() && decoded_text->back() == '\n';
    Truncated body = TruncateHead(JoinLines(lines, start, end));
    std::string text = body.text;
    std::size_t shown = SplitLines(body.text).size();

    // Long lines are cut before numbering so the byte budget stays meaningful.
    std::vector<std::size_t> long_lines;
    std::vector<std::string> shown_lines = SplitLines(text);
    for (std::size_t i = 0; i < shown_lines.size(); ++i) {
      if (shown_lines[i].size() > kMaxLineChars) {
        shown_lines[i] = shown_lines[i].substr(0, kMaxLineChars) + "...";
        long_lines.push_back(start + i + 1);
      }
    }
    text = AddLineNumbers(JoinLines(shown_lines, 0, shown_lines.size()), start + 1);
    if (trailing_newline) text += '\n';
    if (!long_lines.empty()) {
      std::string list;
      for (std::size_t i = 0; i < long_lines.size(); ++i) {
        if (i > 0) list += ", ";
        list += std::to_string(long_lines[i]);
      }
      text += "\n\n[Lines [" + list + "] were truncated to 2000 chars.]";
    }

    const std::size_t end_display = start + shown;
    if (body.truncated) {
      const std::size_t next_offset = end_display + 1;
      if (body.lines >= kMaxLines || text.size() >= kMaxBytes) {
        text += "\n\n[Showing lines " + std::to_string(start + 1) + "-" +
                std::to_string(end_display) + " of " + std::to_string(total) + " (" +
                shared::FormatSize(kMaxBytes) + " limit). Use offset=" +
                std::to_string(next_offset) + " to continue.]";
      } else {
        text += "\n\n[Showing lines " + std::to_string(start + 1) + "-" +
                std::to_string(end_display) + " of " + std::to_string(total) +
                ". Use offset=" + std::to_string(next_offset) + " to continue.]";
      }
    } else if (user_limited > 0 && start + user_limited < total) {
      const std::size_t remaining = total - (start + user_limited);
      text += "\n\n[" + std::to_string(remaining) + " more lines in file. Use offset=" +
              std::to_string(start + user_limited + 1) + " to continue.]";
    }
    return {definition_.name, text, false};
  }

 private:
  fs::path workspace_;
  agent_core::ToolDefinition definition_;
};

}  // namespace

std::unique_ptr<agent_core::Tool> MakeReadTool(fs::path workspace) {
  return std::make_unique<ReadTool>(std::move(workspace));
}

}  // namespace mcode::agent_tools
