#pragma once

// Session persistence in the V2 durable-storage layout:
//   <dataDir>/v2/sessions/<YYYY>/<MM>/<DD>/<sessionId>/
//     manifest.json   artifact index
//     snapshot.json   session metadata
//     ledger.jsonl    canonical model history
//     display.jsonl   user-facing transcript
//     reports/        Run artifacts
// Mirrors the layout contract of packages/local-runtime/src/persistence/layout.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "agent-runtime/types.h"
#include "config/data_dir.h"
#include "protocol/local.h"

namespace mcode::app {

struct SessionPaths {
  std::filesystem::path dir;
  std::filesystem::path manifest;
  std::filesystem::path snapshot;
  std::filesystem::path ledger;
  std::filesystem::path display;
  std::filesystem::path usage;
  std::filesystem::path reports;
};

// Generation marker of the active history (generation-marker.ts HistoryGenerationMarker).
struct HistoryGenerationMarker {
  std::int64_t generation = 0;
  std::string produced_by = "llm_checkpoint";
  // The archive the marker chains to: the history of generation - 1.
  std::int64_t parent_generation = 0;
  std::string parent_compaction_id;
  std::string parent_revision;
};

// One compaction that replaced the ledger (compaction record of compaction-records.ts and
// the replacement metadata of archive-plan.ts).
struct CompactionReplacement {
  std::string replacement_id;
  std::string strategy_version;
  std::string summary;
  // Messages the replacement summarized, and the kept messages after the summary.
  std::int64_t compacted_messages = 0;
  std::int64_t kept_messages = 0;
  std::int64_t first_kept_index = 0;
  std::int64_t tokens_before = 0;
  std::int64_t tokens_after = 0;
  // The active history the replacement replaced (the archive's records).
  std::vector<agent_runtime::Message> pre_image;
};

// One archived pre-image: the history one compaction replaced (compactions/<id>.json).
struct ArchivedCompaction {
  std::string compaction_id;
  std::int64_t generation = 0;
  std::vector<agent_runtime::Message> records;
};

// One line of the canonical history: the record and the id it is addressed by.
struct LedgerEntry {
  std::string id;
  agent_runtime::Message message;
};

// One Turn's usage as the Session's `usage.jsonl` keeps it. Append-only, so a compaction that
// rewrites the ledger does not change what the Turn spent.
struct TurnUsageRecord {
  std::string turn_id;
  // "coordinator" for a root Session, "worker" for a delegated child Session.
  std::string role;
  std::string model;
  agent_runtime::Usage usage;
};

class SessionStore {
 public:
  explicit SessionStore(config::RuntimePaths paths);

  const config::RuntimePaths& paths() const { return paths_; }

  // Creates the session directory, snapshot and manifest.
  bool Create(protocol::SessionMetadata& metadata, std::string& error);

  bool SaveMetadata(const protocol::SessionMetadata& metadata, std::string& error);

  // Finds a session by id anywhere under the dated sessions tree.
  bool Load(const std::string& session_id, protocol::SessionMetadata& out, std::string& error);

  // Latest session (by updatedAtMs) whose workspace matches.
  std::optional<protocol::SessionMetadata> FindLatest(const std::filesystem::path& workspace,
                                                      std::string& error);

  // Every session on disk, newest first.
  std::vector<protocol::SessionMetadata> List(std::size_t limit, std::string& error) const;

  bool AppendLedger(const protocol::SessionMetadata& metadata,
                    const std::vector<agent_runtime::Message>& messages, std::string& error);
  // Replaces the ledger with `messages` after a compaction. Each replacement
  // archives the history it replaced under `<session>/compactions/<id>.json`
  // (records, semantic revision, marker, successor revision), then the generation
  // marker moves to the replacement's generation (archive-plan.ts).
  bool ReplaceLedger(const protocol::SessionMetadata& metadata,
                     const std::vector<agent_runtime::Message>& messages,
                     const std::vector<CompactionReplacement>& replacements, std::string& error);
  // Generation of the active history: 0 before any compaction.
  std::int64_t ActiveGeneration(const protocol::SessionMetadata& metadata) const;
  // The active generation marker; nullopt at generation 0.
  std::optional<HistoryGenerationMarker> ActiveMarker(
      const protocol::SessionMetadata& metadata) const;
  // Verifies the chain from the active ledger back to generation 0: every archive's
  // revision, marker and successor revision (history-lineage.ts verifyHistoryLineage).
  bool VerifyLineage(const protocol::SessionMetadata& metadata, std::string& error) const;
  // True once a compaction of this Session has archived its pre-image.
  bool HasArchive(const protocol::SessionMetadata& metadata) const;
  // Every archived pre-image of this Session, oldest first. Reads only this Session's archive
  // directory, each file through the same validation as VerifyLineage.
  bool LoadArchives(const protocol::SessionMetadata& metadata,
                    std::vector<ArchivedCompaction>& out, std::string& error) const;
  std::vector<agent_runtime::Message> LoadLedger(const protocol::SessionMetadata& metadata,
                                                 std::string& error);
  // The same history with the id of every record (message-page cursors).
  std::vector<LedgerEntry> LoadLedgerEntries(const protocol::SessionMetadata& metadata,
                                             std::string& error);

  bool AppendDisplay(const protocol::SessionMetadata& metadata, const std::string& role,
                     const std::string& text, std::string& error);

  // Appends one Turn's usage to the Session's `usage.jsonl`.
  bool AppendUsage(const protocol::SessionMetadata& metadata, const TurnUsageRecord& record,
                   std::string& error);
  // Every Turn usage record of the Session, oldest first. A missing file is an empty list.
  bool LoadUsage(const protocol::SessionMetadata& metadata, std::vector<TurnUsageRecord>& out,
                 std::string& error) const;

  SessionPaths PathsFor(const protocol::SessionMetadata& metadata) const;

 private:
  config::RuntimePaths paths_;
};

}  // namespace mcode::app
