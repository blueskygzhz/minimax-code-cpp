#pragma once

// Mini App failure diagnostics: the stable reason catalog, its projection onto a
// lifecycle error, and the bounded Host-only log view. Mirrors
// packages/agent-extension/src/miniapp-diagnostics.ts.
//
// The view is Host memory only: it keeps Host-generated records and never plugin
// business logs or raw stdout/stderr, which are only counted as omitted.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace mcode::agent_extension {

struct MiniAppFailureDiagnostic {
  std::string stage;        // workspace | runtime | mcp | connector | host
  std::string reason_code;  // a key of the catalog
  std::string recovery;     // edit_workspace | retry | user_action
  std::string hint;
};

struct MiniAppFailureProjection {
  std::string message;
  bool retryable = false;
  MiniAppFailureDiagnostic diagnostic;
};

// The catalog entry for `reason_code` when its lifecycle code matches
// `lifecycle_code` (for example PREPARATION_FAILED); nullopt otherwise.
std::optional<MiniAppFailureProjection> ProjectMiniAppFailure(
    const std::string& lifecycle_code, const std::optional<std::string>& reason_code);

// Host-only, bounded record of Mini App runtime diagnostics.
class MiniAppDiagnosticsLog {
 public:
  // The newest `capacity` records are kept (at least one).
  explicit MiniAppDiagnosticsLog(std::size_t capacity = 200);

  // A Host-generated record (for example a lifecycle failure).
  void AppendHost(const std::string& code, const std::string& message, std::int64_t at_ms);

  // A plugin runtime event, business log or raw stdout/stderr: never stored here.
  void OmitPluginEvent();

  // The `diagnostics` object of an inspect result (MiniAppInspectDiagnostics).
  nlohmann::json View() const;

 private:
  struct Entry {
    std::int64_t sequence = 0;
    std::int64_t at_ms = 0;
    std::string code;
    std::string message;
  };
  std::size_t capacity_;
  std::deque<Entry> entries_;
  std::int64_t sequence_ = 0;
  bool truncated_ = false;
  std::int64_t omitted_ = 0;
};

}  // namespace mcode::agent_extension
