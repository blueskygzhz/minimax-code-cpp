#include "code-sdk/types.h"

namespace mcode::sdk {

const char* PolicyName(PermissionPolicy policy) {
  switch (policy) {
    case PermissionPolicy::kSmart:
      return "smart";
    case PermissionPolicy::kFull:
      return "full";
    case PermissionPolicy::kOff:
      return "off";
  }
  return "smart";
}

const char* ContextModeName(ContextMode mode) {
  return mode == ContextMode::kLightweight ? "lightweight" : "standard";
}

const char* PromptModeName(PromptMode mode) {
  switch (mode) {
    case PromptMode::kTui:
      return "tui";
    case PromptMode::kCoding:
      return "coding";
    case PromptMode::kWork:
      return "work";
  }
  return "tui";
}

}  // namespace mcode::sdk
