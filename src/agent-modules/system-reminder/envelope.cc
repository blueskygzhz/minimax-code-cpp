#include "agent-modules/system-reminder/envelope.h"

#include "shared/strings.h"

namespace mcode::agent_modules::system_reminder {
namespace {

constexpr const char* kOpen = "<system-reminder>";
constexpr const char* kClose = "</system-reminder>";
constexpr std::size_t kOpenLength = 17;   // strlen("<system-reminder>")
constexpr std::size_t kCloseLength = 18;  // strlen("</system-reminder>")

}  // namespace

std::string Wrap(const std::vector<std::string>& blocks) {
  std::string body;
  for (std::size_t i = 0; i < blocks.size(); ++i) {
    if (i > 0) body += "\n\n";
    body += blocks[i];
  }
  return std::string(kOpen) + "\n" + body + "\n" + kClose;
}

std::string Unwrap(const std::string& text) {
  std::string value = shared::Trim(text);
  if (shared::StartsWith(value, kOpen)) value = value.substr(kOpenLength);
  if (shared::EndsWith(value, kClose)) value.resize(value.size() - kCloseLength);
  return shared::Trim(value);
}

}  // namespace mcode::agent_modules::system_reminder
