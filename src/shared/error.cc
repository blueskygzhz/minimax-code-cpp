#include "shared/error.h"

namespace mcode::shared {

const char* ErrorCategoryName(ErrorCategory category) {
  switch (category) {
    case ErrorCategory::kConfig:
      return "config";
    case ErrorCategory::kRuntime:
      return "runtime";
    case ErrorCategory::kInternal:
      return "internal";
  }
  return "internal";
}

}  // namespace mcode::shared
