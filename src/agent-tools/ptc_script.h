#pragma once

#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "agent-core/tools.h"

namespace mcode::agent_tools {

// The largest script a program may import, and the largest code save_run_code_script accepts
// (upstream loads a whole module; the reference has no cap, this port bounds it).
inline constexpr std::size_t kPtcScriptMaxBytes = 256 * 1024;

// The direct tool that saves a run_code program as a script file. It is a direct-only name, so no
// run_code program can call it.
inline constexpr char kSaveRunCodeScriptName[] = "save_run_code_script";

// One script the host read for an import: the realpath it was read from, the SHA-256 of its bytes
// and its text.
struct PtcScriptImport {
  std::string path;
  std::string sha256;
  std::string source;
};

struct PtcScriptReadResult {
  bool ok = false;
  PtcScriptImport script;
  std::string error;  // the refusal text the program sees, when !ok
};

// The form a script root has in the allowlist: its realpath when it exists, else its absolute
// lexically normal path (a root that does not exist yet can hold no script).
std::filesystem::path CanonicalScriptRoot(const std::filesystem::path& root);

// Reads one script for `import()`. The file must exist, must be a .js or .mjs regular file, and its
// realpath (so a symlink is followed) must lie inside one of `roots`. It must be at most
// kPtcScriptMaxBytes and valid UTF-8. The file is opened without blocking, so a FIFO is refused
// rather than waited on.
PtcScriptReadResult ReadPtcScript(const std::filesystem::path& path,
                                  const std::vector<std::filesystem::path>& roots);

// save_run_code_script's name rule: 1 to 64 characters of ASCII letters, digits, '_' and '-'.
bool IsValidPtcScriptName(const std::string& name);

// Writes `code` as <dir>/<name>.js. The file is published with link(2) from a temporary file, so it
// appears whole or not at all, and an existing file is never replaced: that case returns
// PTC_SCRIPT_SAVE_EXISTS.
agent_core::ToolResult SavePtcScript(const std::filesystem::path& dir, const std::string& name,
                                     const std::string& code);

// The direct save_run_code_script tool, writing into `scripts_dir`.
std::unique_ptr<agent_core::Tool> MakeSaveRunCodeScriptTool(std::filesystem::path scripts_dir);

}  // namespace mcode::agent_tools
