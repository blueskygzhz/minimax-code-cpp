#pragma once

#include <string>

namespace mcode::shared {

// Random UUIDv4 used for Session, Run and Turn ids.
std::string NewUuid();

// Turns an arbitrary label into a path-safe directory segment.
std::string SanitizePathSegment(const std::string& value, const std::string& fallback);

}  // namespace mcode::shared
