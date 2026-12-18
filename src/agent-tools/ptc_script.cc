#include "agent-tools/ptc_script.h"

#include <fcntl.h>
#include <openssl/sha.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <exception>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "shared/uuid.h"

namespace mcode::agent_tools {
namespace fs = std::filesystem;
namespace {

using json = nlohmann::json;

constexpr char kSaveFailed[] = "PTC_SCRIPT_SAVE_FAILED";
constexpr char kSaveExists[] = "PTC_SCRIPT_SAVE_EXISTS";
constexpr std::size_t kNameMaxChars = 64;

std::string Sha256Hex(const std::string& bytes) {
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest);
  static constexpr char kHex[] = "0123456789abcdef";
  std::string hex;
  hex.reserve(SHA256_DIGEST_LENGTH * 2);
  for (unsigned char byte : digest) {
    hex += kHex[byte >> 4];
    hex += kHex[byte & 0x0F];
  }
  return hex;
}

// nlohmann's dump rejects bytes that are not UTF-8, so a successful dump is the validity check the
// worker's JSON channel needs.
bool IsValidUtf8(const std::string& text) {
  try {
    (void)json(text).dump();
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

// Whether `candidate` is `directory` or lies below it (both already canonical).
bool IsWithin(const fs::path& directory, const fs::path& candidate) {
  const std::string dir = directory.string();
  const std::string cand = candidate.string();
  if (cand == dir) return true;
  const std::string prefix = (!dir.empty() && dir.back() == '/') ? dir : dir + "/";
  return cand.compare(0, prefix.size(), prefix) == 0;
}

// Upstream withDirectories: every refusal names the directories, so a program can report them.
std::string WithDirectories(const std::string& reason, const std::vector<fs::path>& roots) {
  if (roots.empty()) return reason;
  std::string listed;
  for (const fs::path& root : roots) {
    if (!listed.empty()) listed += ", ";
    listed += root.string();
  }
  return reason + " Allowed directories: " + listed + ".";
}

PtcScriptReadResult Refused(const std::string& error) {
  PtcScriptReadResult result;
  result.error = error;
  return result;
}

agent_core::ToolResult SaveFailure(const std::string& message, const char* code) {
  return {kSaveRunCodeScriptName, message, true, false, code};
}

// Copies the string argument `key` into `out`; false when it is missing or not a string.
bool ReadStringArgument(const json& arguments, const char* key, std::string& out) {
  if (!arguments.is_object() || !arguments.contains(key) || !arguments[key].is_string()) {
    return false;
  }
  out = arguments[key].get<std::string>();
  return true;
}

class SaveRunCodeScriptTool final : public agent_core::Tool {
 public:
  explicit SaveRunCodeScriptTool(fs::path scripts_dir) : scripts_dir_(std::move(scripts_dir)) {
    definition_.name = kSaveRunCodeScriptName;
    definition_.description =
        "Save a working run_code program as an ES module file, so a later run_code call can load "
        "it with await import(path). Pass name (letters, digits, underscore and dash, at most 64 "
        "characters; the file is <name>.js) and code (the complete module source, e.g. an "
        "export default async function). A script that already exists is refused with "
        "PTC_SCRIPT_SAVE_EXISTS and nothing is overwritten; choose another name. Saved scripts run "
        "inside run_code, not Node.js, so they cannot import Node modules. Save only when the user "
        "asks or the logic will clearly be reused, and tell the user the saved path.";
    definition_.execution_mode = agent_core::ToolExecutionMode::kSequential;
    definition_.schema = {
        {"type", "object"},
        {"properties",
         {{"name", {{"type", "string"},
                    {"minLength", 1},
                    {"maxLength", kNameMaxChars},
                    {"pattern", "^[A-Za-z0-9_-]+$"}}},
          {"code", {{"type", "string"}, {"minLength", 1}}}}},
        {"required", json::array({"name", "code"})},
        {"additionalProperties", false}};
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const json& arguments) override {
    std::string name;
    std::string code;
    if (!ReadStringArgument(arguments, "name", name) ||
        !ReadStringArgument(arguments, "code", code)) {
      return SaveFailure("save_run_code_script requires string arguments name and code.",
                         "PTC_INVALID_ARGUMENT");
    }
    try {
      return SavePtcScript(scripts_dir_, name, code);
    } catch (const std::exception& error) {
      return SaveFailure(std::string("save_run_code_script failed: ") + error.what(), kSaveFailed);
    }
  }

 private:
  fs::path scripts_dir_;
  agent_core::ToolDefinition definition_;
};

}  // namespace

fs::path CanonicalScriptRoot(const fs::path& root) {
  std::error_code ec;
  const fs::path real = fs::canonical(root, ec);
  if (!ec) return real;
  return fs::absolute(root).lexically_normal();
}

PtcScriptReadResult ReadPtcScript(const fs::path& path, const std::vector<fs::path>& roots) {
  std::error_code ec;
  // canonical() resolves every symlink and `..`, so the containment check below sees the file the
  // read will actually open.
  const fs::path real = fs::canonical(path, ec);
  if (ec) {
    return Refused(WithDirectories("run_code script was not found: " + path.string(), roots));
  }
  bool inside = false;
  for (const fs::path& root : roots) {
    if (IsWithin(CanonicalScriptRoot(root), real)) {
      inside = true;
      break;
    }
  }
  if (!inside) {
    return Refused(WithDirectories(
        "run_code script is outside the allowed directories: " + path.string(), roots));
  }
  std::string extension = real.extension().string();
  std::transform(extension.begin(), extension.end(), extension.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (extension != ".js" && extension != ".mjs") {
    return Refused(WithDirectories("run_code script must be a .mjs or .js file: " + path.string(),
                                   roots));
  }
  // O_NONBLOCK: a FIFO is refused by the fstat below instead of blocking the host on its writer.
  const int fd = open(real.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    return Refused(WithDirectories("run_code script was not found: " + path.string(), roots));
  }
  struct FdCloser {
    int fd;
    ~FdCloser() { close(fd); }
  } closer{fd};
  struct stat info {};
  if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
    return Refused(WithDirectories("run_code script is not a regular file: " + path.string(),
                                   roots));
  }
  const auto too_large = [&](std::size_t bytes) {
    return Refused("run_code script is " + std::to_string(bytes) + " bytes, over the " +
                   std::to_string(kPtcScriptMaxBytes) + "-byte limit: " + path.string());
  };
  if (static_cast<std::size_t>(info.st_size) > kPtcScriptMaxBytes) {
    return too_large(static_cast<std::size_t>(info.st_size));
  }
  // Read from the open descriptor, and stop one byte past the limit in case the file grew.
  std::string source;
  char buffer[64 * 1024];
  for (;;) {
    const ssize_t got = read(fd, buffer, sizeof(buffer));
    if (got < 0 && errno == EINTR) continue;
    if (got < 0) {
      return Refused(WithDirectories("run_code script could not be read: " + path.string(), roots));
    }
    if (got == 0) break;
    source.append(buffer, static_cast<std::size_t>(got));
    if (source.size() > kPtcScriptMaxBytes) return too_large(source.size());
  }
  if (!IsValidUtf8(source)) {
    return Refused("run_code script is not valid UTF-8: " + path.string());
  }
  PtcScriptReadResult result;
  result.ok = true;
  result.script.path = real.string();
  result.script.sha256 = Sha256Hex(source);
  result.script.source = std::move(source);
  return result;
}

bool IsValidPtcScriptName(const std::string& name) {
  if (name.empty() || name.size() > kNameMaxChars) return false;
  for (const char c : name) {
    const bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    const bool digit = c >= '0' && c <= '9';
    if (!letter && !digit && c != '_' && c != '-') return false;
  }
  return true;
}

agent_core::ToolResult SavePtcScript(const fs::path& dir, const std::string& name,
                                     const std::string& code) {
  if (!IsValidPtcScriptName(name)) {
    return SaveFailure(
        "save_run_code_script name must be 1 to 64 characters of letters, digits, underscore and "
        "dash: " +
            json(name).dump(),
        kSaveFailed);
  }
  if (code.empty()) {
    return SaveFailure("save_run_code_script code must be a non-empty string.", kSaveFailed);
  }
  if (code.size() > kPtcScriptMaxBytes) {
    return SaveFailure("save_run_code_script code is " + std::to_string(code.size()) +
                           " bytes, over the " + std::to_string(kPtcScriptMaxBytes) +
                           "-byte limit.",
                       kSaveFailed);
  }
  if (!IsValidUtf8(code)) {
    return SaveFailure("save_run_code_script code must be valid UTF-8.", kSaveFailed);
  }
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) {
    return SaveFailure("save_run_code_script could not create " + dir.string() + ": " +
                           ec.message(),
                       kSaveFailed);
  }
  const fs::path target = dir / (name + ".js");
  const std::string exists_text =
      "save_run_code_script: " + target.string() +
      " already exists, so nothing was written. Choose another name.";
  struct stat existing {};
  if (lstat(target.c_str(), &existing) == 0) return SaveFailure(exists_text, kSaveExists);

  // Written beside the target under a random exclusive name, then published with link(2): link
  // creates the target or fails with EEXIST, so a file that appeared after the check above is never
  // replaced, and the target never shows a partial write.
  const fs::path temporary = dir / ("." + name + "." + shared::NewUuid() + ".tmp");
  const int fd = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0) {
    return SaveFailure("save_run_code_script could not create a temporary file in " + dir.string() +
                           ": " + std::strerror(errno),
                       kSaveFailed);
  }
  bool written = true;
  std::size_t offset = 0;
  while (offset < code.size()) {
    const ssize_t put = write(fd, code.data() + offset, code.size() - offset);
    if (put < 0 && errno == EINTR) continue;
    if (put <= 0) {
      written = false;
      break;
    }
    offset += static_cast<std::size_t>(put);
  }
  if (written && fsync(fd) != 0) written = false;
  if (close(fd) != 0) written = false;
  if (!written) {
    const std::string message = std::string("save_run_code_script could not write ") +
                                temporary.string() + ": " + std::strerror(errno);
    fs::remove(temporary, ec);
    return SaveFailure(message, kSaveFailed);
  }
  if (link(temporary.c_str(), target.c_str()) != 0) {
    const int error = errno;
    fs::remove(temporary, ec);
    if (error == EEXIST) return SaveFailure(exists_text, kSaveExists);
    return SaveFailure("save_run_code_script could not publish " + target.string() + ": " +
                           std::strerror(error),
                       kSaveFailed);
  }
  fs::remove(temporary, ec);

  const std::string text = "Saved to " + target.string() + " (" + std::to_string(code.size()) +
                           " bytes, sha256 " + Sha256Hex(code) +
                           "). Import it in run_code with await import(" +
                           json(target.string()).dump() + ").";
  return {kSaveRunCodeScriptName, text, false, false, ""};
}

std::unique_ptr<agent_core::Tool> MakeSaveRunCodeScriptTool(fs::path scripts_dir) {
  return std::make_unique<SaveRunCodeScriptTool>(std::move(scripts_dir));
}

}  // namespace mcode::agent_tools
