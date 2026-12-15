#include "agent-tools/builtin_tools.h"

#include <algorithm>
#include <fstream>
#include <regex>
#include <vector>

#include "agent-tools/fs_util.h"
#include "shared/strings.h"

namespace mcode::agent_tools {
namespace fs = std::filesystem;
namespace {

using json = nlohmann::json;

// Removes read's "  12\u2192" prefixes when every non-empty line carries one.
// Returns nullopt when the block is not read-shaped.
std::optional<std::string> StripLineNumberPrefixes(const std::string& text) {
  if (text.empty()) return std::nullopt;
  // Keep the trailing empty piece so a block's final newline survives.
  std::vector<std::string> lines = shared::Split(text, '\n');
  std::vector<std::string> stripped;
  bool saw_prefix = false;
  static const std::regex kPrefix("^\\s*\\d+\xe2\x86\x92(.*)$");
  for (const std::string& line : lines) {
    if (line.empty()) {
      stripped.push_back(line);
      continue;
    }
    std::smatch match;
    if (!std::regex_match(line, match, kPrefix)) return std::nullopt;
    saw_prefix = true;
    stripped.push_back(match[1].str());
  }
  if (!saw_prefix) return std::nullopt;
  return JoinLines(stripped, 0, stripped.size());
}

class WriteTool : public agent_core::Tool {
 public:
  explicit WriteTool(fs::path workspace) : workspace_(std::move(workspace)) {
    definition_.name = "write";
    definition_.execution_mode = agent_core::ToolExecutionMode::kSequential;
    definition_.description =
        "Writes a file to the local filesystem, overwriting if it exists and creating parent "
        "directories as needed.\n\n"
        "- Use for new files or complete rewrites; use `edit` for partial changes.\n"
        "- Read existing content before overwriting it. Provide the complete replacement "
        "content.\n"
        "- Content is written literally, including line endings.";
    definition_.schema = {
        {"type", "object"},
        {"properties",
         {{"path", {{"type", "string"}, {"description", "Workspace-relative or absolute local file path."}}},
          {"content", {{"type", "string"}, {"description", "Full file content to write."}}}}},
        {"required", json::array({"path", "content"})}};
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const json& args) override {
    std::string path_text;
    std::string content;
    if (std::string error = ReadRequiredString(args, "path", path_text); !error.empty()) {
      return {definition_.name, error, true};
    }
    if (std::string error = ReadRequiredString(args, "content", content); !error.empty()) {
      return {definition_.name, error, true};
    }
    fs::path path = ResolvePath(workspace_, path_text);
    std::error_code ec;
    const bool existed = fs::exists(path, ec);
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    if (ec) return {definition_.name, "Cannot create parent directories: " + ec.message(), true};

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return {definition_.name, "Cannot open file for writing: " + path_text, true};
    out << content;
    out.flush();
    if (!out) return {definition_.name, "Failed to write file: " + path_text, true};

    std::string text = "Successfully wrote " + std::to_string(content.size()) + " bytes to " +
                       path_text;
    if (!existed) text += " (created)";
    return {definition_.name, text, false};
  }

 private:
  fs::path workspace_;
  agent_core::ToolDefinition definition_;
};

class EditTool : public agent_core::Tool {
 public:
  explicit EditTool(fs::path workspace) : workspace_(std::move(workspace)) {
    definition_.name = "edit";
    definition_.execution_mode = agent_core::ToolExecutionMode::kSequential;
    definition_.description =
        "Performs exact string replacement in a local file.\n\n"
        "- `file_path` must be a workspace-relative or absolute local path.\n"
        "- Use current file content from `read` or your own successful edit/write.\n"
        "- `old_string` must be non-empty and match the file exactly, including whitespace and "
        "indentation. It must be unique unless `replace_all` is true; otherwise the edit fails.\n"
        "- `replace_all: true` replaces every occurrence instead.";
    definition_.schema = {
        {"type", "object"},
        {"properties",
         {{"file_path", {{"type", "string"}, {"description", "The path of the file to modify."}}},
          {"old_string", {{"type", "string"}, {"description", "The text to replace."}}},
          {"new_string", {{"type", "string"}, {"description", "The text to replace it with (must be different from old_string)."}}},
          {"replace_all", {{"type", "boolean"}, {"description", "Replace all occurrences of old_string. Default is false."}}}}},
        {"required", json::array({"file_path", "old_string", "new_string"})},
        {"additionalProperties", false}};
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const json& args) override {
    std::string path_text;
    std::string old_text;
    std::string new_text;
    if (std::string error = ReadRequiredString(args, "file_path", path_text); !error.empty()) {
      return {definition_.name, error, true};
    }
    if (std::string error = ReadRequiredString(args, "old_string", old_text); !error.empty()) {
      return {definition_.name, error, true};
    }
    if (std::string error = ReadRequiredString(args, "new_string", new_text); !error.empty()) {
      return {definition_.name, error, true};
    }
    if (old_text.empty()) return {definition_.name, "old_string must not be empty", true};
    if (old_text == new_text) {
      return {definition_.name, "old_string and new_string are identical", true};
    }
    const bool replace_all = ReadOptionalBool(args, "replace_all", false);

    fs::path path = ResolvePath(workspace_, path_text);
    std::optional<std::string> original = ReadFileBytes(path);
    if (!original) return {definition_.name, "File not found or unreadable: " + path_text, true};

    auto replace_once = [&](const std::string& from, const std::string& to, std::string& out,
                            std::size_t& count, std::string& error) {
      count = 0;
      out = *original;
      std::size_t pos = 0;
      while ((pos = out.find(from, pos)) != std::string::npos) {
        out.replace(pos, from.size(), to);
        pos += to.size();
        ++count;
        if (!replace_all) break;
      }
      if (count == 0) {
        error = "old_string not found in " + path_text;
        return false;
      }
      if (!replace_all && original->find(from, original->find(from) + 1) != std::string::npos) {
        error = "old_string matches more than once in " + path_text +
                "; include more surrounding context to make it unique, or set replace_all";
        return false;
      }
      return true;
    };

    std::string updated;
    std::size_t count = 0;
    std::string error;
    if (!replace_once(old_text, new_text, updated, count, error)) {
      // Models paste read output with its line-number prefixes; retry once
      // with them stripped before failing.
      if (std::optional<std::string> stripped = StripLineNumberPrefixes(old_text)) {
        error.clear();
        if (replace_once(*stripped, new_text, updated, count, error)) {
          std::ofstream out(path, std::ios::binary | std::ios::trunc);
          if (!out) return {definition_.name, "Cannot open file for writing: " + path_text, true};
          out << updated;
          out.flush();
          if (!out) return {definition_.name, "Failed to write file: " + path_text, true};
          return {definition_.name,
                  "Successfully replaced " + std::to_string(count) + " block(s) in " +
                      path_text + ".",
                  false};
        }
      }
      return {definition_.name, error, true};
    }

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return {definition_.name, "Cannot open file for writing: " + path_text, true};
    out << updated;
    out.flush();
    if (!out) return {definition_.name, "Failed to write file: " + path_text, true};
    return {definition_.name,
            "Successfully replaced " + std::to_string(count) + " block(s) in " + path_text + ".",
            false};
  }

 private:
  fs::path workspace_;
  agent_core::ToolDefinition definition_;
};

}  // namespace

std::unique_ptr<agent_core::Tool> MakeWriteTool(fs::path workspace) {
  return std::make_unique<WriteTool>(std::move(workspace));
}

std::unique_ptr<agent_core::Tool> MakeEditTool(fs::path workspace) {
  return std::make_unique<EditTool>(std::move(workspace));
}

}  // namespace mcode::agent_tools
