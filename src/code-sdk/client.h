#pragma once

// Entry point of the SDK. Mirrors packages/code-sdk/src/mcode.ts: the CLI is resolved and
// version-checked lazily, on the first Run, and that result is reused by every Thread.

#include <map>
#include <memory>
#include <string>

#include "code-sdk/thread.h"
#include "code-sdk/types.h"

namespace mcode::sdk {

struct ClientOptions {
  std::string bin;                         // explicit CLI path; a bare name is looked up on PATH
  std::string data_dir;                    // MINIMAX_DATA_DIR
  std::string config_path;                 // --config
  Environment env;                         // unset inherits; a map replaces, including empty
  bool resolve_from_cwd = false;           // also search the working directory (cli_resolver.h)
};

class MCode {
 public:
  // Does no I/O. The CLI is located and checked on the first Run; a failed check is not
  // cached, so a later Run succeeds once the CLI is installed or upgraded.
  explicit MCode(ClientOptions options = {});

  Thread NewThread(const ThreadOptions& options);
  Thread ResumeThread(const std::string& session_id, const ThreadOptions& options);

 private:
  struct CliState;

  // Returns the verified CLI path, resolving and checking it on first use. Throws Error
  // (kNotFound or kVersion) and leaves the state empty on failure.
  static std::string EnsureCli(const ClientOptions& options, CliState& state);

  ClientOptions options_;
  std::shared_ptr<CliState> state_;
};

}  // namespace mcode::sdk
