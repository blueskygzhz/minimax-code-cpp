#pragma once

// SDK errors and the stable `mcode exec` exit codes. Mirrors
// packages/code-sdk/src/errors.ts: the SDK distinguishes an invocation error,
// a non-success Run, a cancellation, a protocol violation and a missing CLI.

#include <optional>
#include <stdexcept>
#include <string>

#include "code-sdk/types.h"

namespace mcode::sdk {

inline constexpr int kExitSuccess = 0;
inline constexpr int kExitInvocation = 2;
inline constexpr int kExitConfig = 3;
inline constexpr int kExitRuntime = 4;
inline constexpr int kExitTimeout = 6;
inline constexpr int kExitLimit = 7;
inline constexpr int kExitInternal = 70;
inline constexpr int kExitCancelled = 130;
inline constexpr int kExitBrokenPipe = 141;

inline constexpr const char* kInstallHint = "npm install @minimax-ai/code@latest";

enum class ErrorKind {
  kInvocation,  // bad options, or the CLI rejected argv (exit 2)
  kRun,         // the Turn ended with a non-success status
  kAbort,       // cancellation (signal or exit 130)
  kProtocol,    // stdout violated the JSONL contract
  kNotFound,    // no usable mcode binary
  kVersion,     // the CLI is older than the SDK's minimum (or prints no version)
};

class Error : public std::runtime_error {
 public:
  Error(ErrorKind kind, const std::string& message, int exit_code = -1,
        std::string stderr_tail = "", std::string session_id = "")
      : std::runtime_error(message),
        kind_(kind),
        exit_code_(exit_code),
        stderr_(std::move(stderr_tail)),
        session_id_(std::move(session_id)) {}

  ErrorKind kind() const { return kind_; }
  // -1 when the process produced no exit status.
  int exit_code() const { return exit_code_; }
  const std::string& stderr_tail() const { return stderr_; }
  const std::string& session_id() const { return session_id_; }

  void set_result(ExecResult result) { result_ = std::move(result); }
  const std::optional<ExecResult>& result() const { return result_; }
  void set_items(std::vector<ThreadItem> items) { items_ = std::move(items); }
  const std::vector<ThreadItem>& items() const { return items_; }

  // `failed` | `timeout` | `cancelled` | `limit_exceeded` for a Run error.
  void set_status(std::string status) { status_ = std::move(status); }
  const std::string& status() const { return status_; }

 private:
  ErrorKind kind_;
  int exit_code_;
  std::string stderr_;
  std::string session_id_;
  std::string status_;
  std::optional<ExecResult> result_;
  std::vector<ThreadItem> items_;
};

}  // namespace mcode::sdk
