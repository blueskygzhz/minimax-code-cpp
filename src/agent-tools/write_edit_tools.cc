#include "agent-tools/builtin_tools.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <initializer_list>
#include <regex>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "agent-tools/fs_util.h"
#include "shared/strings.h"

namespace mcode::agent_tools {
namespace fs = std::filesystem;
namespace {

using json = nlohmann::json;

enum class TextEncoding { kUtf8, kUtf16Le };

struct FileFormat {
  TextEncoding encoding = TextEncoding::kUtf8;
  bool bom = false;
};

bool StartsWithBytes(std::string_view text, std::initializer_list<unsigned char> bytes) {
  if (text.size() < bytes.size()) return false;
  std::size_t i = 0;
  for (unsigned char byte : bytes) {
    if (static_cast<unsigned char>(text[i++]) != byte) return false;
  }
  return true;
}

FileFormat DetectFileFormat(std::string_view bytes) {
  if (StartsWithBytes(bytes, {0xff, 0xfe})) return {TextEncoding::kUtf16Le, true};
  if (StartsWithBytes(bytes, {0xef, 0xbb, 0xbf})) return {TextEncoding::kUtf8, true};
  return {};
}

void AppendUtf8(std::string& out, char32_t code_point) {
  if (code_point <= 0x7f) {
    out.push_back(static_cast<char>(code_point));
  } else if (code_point <= 0x7ff) {
    out.push_back(static_cast<char>(0xc0 | (code_point >> 6)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
  } else if (code_point <= 0xffff) {
    out.push_back(static_cast<char>(0xe0 | (code_point >> 12)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3f)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
  } else {
    out.push_back(static_cast<char>(0xf0 | (code_point >> 18)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3f)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3f)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
  }
}

std::string DecodeUtf16Le(std::string_view bytes) {
  std::string out;
  std::size_t offset = StartsWithBytes(bytes, {0xff, 0xfe}) ? 2 : 0;
  auto read_unit = [&bytes](std::size_t at) {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[at])) |
           static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[at + 1]) << 8);
  };
  while (offset + 1 < bytes.size()) {
    const std::uint16_t first = read_unit(offset);
    offset += 2;
    char32_t code_point = first;
    if (first >= 0xd800 && first <= 0xdbff) {
      if (offset + 1 < bytes.size()) {
        const std::uint16_t second = read_unit(offset);
        if (second >= 0xdc00 && second <= 0xdfff) {
          code_point = 0x10000 + ((first - 0xd800) << 10) + (second - 0xdc00);
          offset += 2;
        } else {
          code_point = 0xfffd;
        }
      } else {
        code_point = 0xfffd;
      }
    } else if (first >= 0xdc00 && first <= 0xdfff) {
      code_point = 0xfffd;
    }
    AppendUtf8(out, code_point);
  }
  return out;
}

std::string EncodeUtf16Le(std::string_view text, bool bom) {
  std::string out;
  out.reserve((text.size() + (bom ? 1 : 0)) * 2);
  if (bom) {
    out.push_back(static_cast<char>(0xff));
    out.push_back(static_cast<char>(0xfe));
  }
  for (std::size_t i = 0; i < text.size();) {
    const auto lead = static_cast<unsigned char>(text[i]);
    char32_t code_point = 0xfffd;
    std::size_t count = 1;
    if (lead < 0x80) {
      code_point = lead;
    } else if (lead >= 0xc2 && lead <= 0xdf) {
      code_point = lead & 0x1f;
      count = 2;
    } else if (lead >= 0xe0 && lead <= 0xef) {
      code_point = lead & 0x0f;
      count = 3;
    } else if (lead >= 0xf0 && lead <= 0xf4) {
      code_point = lead & 0x07;
      count = 4;
    }
    bool valid = count == 1 ? lead < 0x80 : i + count <= text.size();
    for (std::size_t j = 1; valid && j < count; ++j) {
      const auto continuation = static_cast<unsigned char>(text[i + j]);
      if ((continuation & 0xc0) != 0x80) {
        valid = false;
      } else {
        code_point = (code_point << 6) | (continuation & 0x3f);
      }
    }
    if (valid && ((count == 3 && (code_point < 0x800 || (code_point >= 0xd800 && code_point <= 0xdfff))) ||
                  (count == 4 && (code_point < 0x10000 || code_point > 0x10ffff)))) {
      valid = false;
    }
    if (!valid) {
      code_point = 0xfffd;
      count = 1;
    }
    i += count;
    auto append_unit = [&out](std::uint16_t unit) {
      out.push_back(static_cast<char>(unit & 0xff));
      out.push_back(static_cast<char>(unit >> 8));
    };
    if (code_point <= 0xffff) {
      append_unit(static_cast<std::uint16_t>(code_point));
    } else {
      code_point -= 0x10000;
      append_unit(static_cast<std::uint16_t>(0xd800 + (code_point >> 10)));
      append_unit(static_cast<std::uint16_t>(0xdc00 + (code_point & 0x3ff)));
    }
  }
  return out;
}

std::string DecodeFileText(std::string_view bytes, FileFormat format) {
  std::string text = format.encoding == TextEncoding::kUtf16Le ? DecodeUtf16Le(bytes) : std::string(bytes);
  if (text.rfind("\xef\xbb\xbf", 0) == 0) text.erase(0, 3);
  return text;
}

std::string EncodeFileText(std::string_view text, FileFormat format) {
  std::string body(text);
  const bool next_bom = body.rfind("\xef\xbb\xbf", 0) == 0;
  if (next_bom) body.erase(0, 3);
  if (format.encoding == TextEncoding::kUtf16Le) return EncodeUtf16Le(body, true);
  if (format.bom || next_bom) body.insert(0, "\xef\xbb\xbf");
  return body;
}

bool AtomicWriteFile(const fs::path& input_path, std::string_view bytes, std::string& error) {
  fs::path path = input_path;
  std::error_code ec;
  if (fs::exists(path, ec)) {
    fs::path canonical = fs::canonical(path, ec);
    if (ec) {
      error = ec.message();
      return false;
    }
    path = std::move(canonical);
  }
  if (path.parent_path().empty()) path = fs::current_path() / path;
  static std::atomic<unsigned long> counter{0};
  const fs::path temporary = path.parent_path() /
      ("." + path.filename().string() + ".tmp-" + std::to_string(::getpid()) + "-" +
       std::to_string(counter.fetch_add(1, std::memory_order_relaxed)));

  struct stat original_stat {};
  const bool preserve_mode = ::stat(path.c_str(), &original_stat) == 0;
  const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
  if (fd < 0) {
    error = std::strerror(errno);
    return false;
  }
  bool success = true;
  int saved_errno = 0;
  if (preserve_mode && ::fchmod(fd, original_stat.st_mode & 07777) != 0) {
    success = false;
    saved_errno = errno;
  }
  std::size_t written = 0;
  while (success && written < bytes.size()) {
    const ssize_t count = ::write(fd, bytes.data() + written, bytes.size() - written);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) {
      success = false;
      saved_errno = count < 0 ? errno : EIO;
      break;
    }
    written += static_cast<std::size_t>(count);
  }
  if (::close(fd) != 0 && success) {
    success = false;
    saved_errno = errno;
  }
  if (success && ::rename(temporary.c_str(), path.c_str()) != 0) {
    success = false;
    saved_errno = errno;
  }
  if (!success) {
    error = std::strerror(saved_errno);
    ::unlink(temporary.c_str());
  }
  return success;
}

std::string NormalizeLineEndings(std::string_view text) {
  std::string normalized;
  normalized.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r') {
      if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
      normalized.push_back('\n');
    } else {
      normalized.push_back(text[i]);
    }
  }
  return normalized;
}

bool UsesCrLf(std::string_view text) {
  const std::size_t first_lf = text.find('\n');
  return first_lf != std::string_view::npos && first_lf > 0 && text[first_lf - 1] == '\r';
}

std::string RestoreLineEndings(std::string_view text, bool crlf) {
  if (!crlf) return std::string(text);
  std::string restored;
  restored.reserve(text.size() + std::count(text.begin(), text.end(), '\n'));
  for (char c : text) {
    if (c == '\n') restored.push_back('\r');
    restored.push_back(c);
  }
  return restored;
}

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
    if (ec) return {definition_.name, "Cannot inspect file: " + path_text, true};
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    if (ec) return {definition_.name, "Cannot create parent directories: " + ec.message(), true};

    FileFormat format;
    if (existed) {
      std::ifstream in(path, std::ios::binary);
      std::array<char, 3> prefix{};
      if (in) {
        in.read(prefix.data(), prefix.size());
        format = DetectFileFormat(std::string_view(prefix.data(), static_cast<std::size_t>(in.gcount())));
      }
    }
    const std::string encoded = EncodeFileText(content, format);
    std::string write_error;
    if (!AtomicWriteFile(path, encoded, write_error)) {
      return {definition_.name, "Failed to write file: " + path_text + ": " + write_error, true};
    }

    std::string text = "Successfully wrote " + std::to_string(encoded.size()) + " bytes to " +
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
    const FileFormat format = DetectFileFormat(*original);
    const std::string decoded = DecodeFileText(*original, format);
    const bool crlf = UsesCrLf(decoded);
    const std::string normalized_original = NormalizeLineEndings(decoded);
    const std::string normalized_old = NormalizeLineEndings(old_text);
    const std::string normalized_new = NormalizeLineEndings(new_text);

    auto replace_once = [&](const std::string& from, const std::string& to, std::string& out,
                            std::size_t& count, std::string& error) {
      count = 0;
      if (from.empty()) {
        error = "old_string must not be empty";
        return false;
      }
      out = normalized_original;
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
      const std::size_t first = normalized_original.find(from);
      if (!replace_all && normalized_original.find(from, first + 1) != std::string::npos) {
        error = "old_string matches more than once in " + path_text +
                "; include more surrounding context to make it unique, or set replace_all";
        return false;
      }
      if (out == normalized_original) {
        error = "old_string and new_string are identical";
        return false;
      }
      return true;
    };

    std::string updated;
    std::size_t count = 0;
    std::string error;
    if (!replace_once(normalized_old, normalized_new, updated, count, error)) {
      const std::string original_error = error;
      // Retry once only after a failed match; normalize prefixes in both old
      // and replacement text, just like the read-to-edit wrapper.
      const std::optional<std::string> stripped_old = StripLineNumberPrefixes(normalized_old);
      const std::optional<std::string> stripped_new = StripLineNumberPrefixes(normalized_new);
      if (stripped_old || stripped_new) {
        const std::string retry_old = stripped_old.value_or(normalized_old);
        const std::string retry_new = stripped_new.value_or(normalized_new);
        if (replace_once(retry_old, retry_new, updated, count, error)) {
          // Continue below with the normalized replacement result.
        } else {
          error = original_error;
          return {definition_.name, error, true};
        }
      } else {
        return {definition_.name, original_error, true};
      }
    }

    const std::string restored = RestoreLineEndings(updated, crlf);
    const std::string encoded = EncodeFileText(restored, format);
    std::string write_error;
    if (!AtomicWriteFile(path, encoded, write_error)) {
      return {definition_.name, "Failed to write file: " + path_text + ": " + write_error, true};
    }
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
