#pragma once

// Error model shared by the runtime, the CLI and the persisted session. It
// mirrors the ExecError contract of mcode exec: a category decides the exit
// code, the code names the failure for machine readers.

#include <string>

namespace mcode::shared {

enum class ErrorCategory { kConfig, kRuntime, kInternal };

const char* ErrorCategoryName(ErrorCategory category);

struct Error {
  ErrorCategory category = ErrorCategory::kInternal;
  std::string code;
  std::string message;
  bool retryable = false;

  bool empty() const { return message.empty(); }
};

inline Error ConfigError(std::string code, std::string message) {
  return Error{ErrorCategory::kConfig, std::move(code), std::move(message), false};
}

inline Error RuntimeError(std::string code, std::string message, bool retryable = false) {
  return Error{ErrorCategory::kRuntime, std::move(code), std::move(message), retryable};
}

inline Error InternalError(std::string code, std::string message) {
  return Error{ErrorCategory::kInternal, std::move(code), std::move(message), false};
}

}  // namespace mcode::shared
