#pragma once

// Current `llm-call.json` projection of a Session and its frozen copies.
// Mirrors packages/agent-modules/session-report/src/llm-call-report-store.ts:
// the file lives at the Session root, is written atomically, is skipped when
// the fingerprint is unchanged, and is frozen beside the matching compaction artifact.

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>

#include "agent-modules/session-report/contracts.h"

namespace mcode::agent_modules::session_report {

class LlmCallReportStore {
 public:
  LlmCallReportStore(std::filesystem::path session_dir, std::filesystem::path snapshots_dir,
                     std::int64_t max_envelope_bytes = 4 * 1024 * 1024);
  LlmCallReportStore(std::filesystem::path session_dir, std::filesystem::path snapshots_dir,
                     std::filesystem::path compactions_dir,
                     std::int64_t max_envelope_bytes = 4 * 1024 * 1024);

  bool WriteCurrent(const LlmCallEnvelope& envelope, std::string& error);

  // Copies the current envelope next to a precisely matching snapshot or compaction archive.
  bool FreezeCompletedCompaction(const std::string& compaction_id, std::string& error);

  const std::filesystem::path& current_file() const { return current_file_; }

 private:
  std::filesystem::path session_dir_;
  std::filesystem::path snapshots_dir_;
  std::filesystem::path compactions_dir_;
  std::filesystem::path current_file_;
  std::int64_t max_envelope_bytes_;
  std::map<std::string, std::string> fingerprints_;
};

}  // namespace mcode::agent_modules::session_report
