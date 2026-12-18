#pragma once

// `history_search`: the model's read-only way back to the history a compaction replaced.
// Upstream grants the compaction snapshot directory to the Agent's `read` tool
// (session-readable-grants.ts compactionSnapshotGrantSource); this port serves the same archives
// (`compactions/<id>.json`, written by SessionStore::ReplaceLedger) through one bounded keyword
// tool, so the model never receives a path. The tool is declared only for a Session that has an
// archive.

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "agent-core/tools.h"
#include "local-runtime-v2/session_store.h"

namespace mcode::app {

inline constexpr char kHistorySearchToolName[] = "history_search";
inline constexpr std::size_t kHistorySearchMaxQueryChars = 512;
// One excerpt, its header included.
inline constexpr std::size_t kHistorySearchMaxSnippetBytes = 2048;
// The whole result text.
inline constexpr std::size_t kHistorySearchMaxOutputBytes = 16 * 1024;
inline constexpr std::size_t kHistorySearchMaxResults = 20;

// The reason a query is refused (empty, or longer than kHistorySearchMaxQueryChars code points).
std::optional<std::string> HistoryQueryError(const std::string& query);

struct HistorySearchOutput {
  std::string text;
  bool is_error = false;
};

// Searches the archives (pure, no I/O). A message matches when every whitespace-separated term
// occurs in it, ASCII case-insensitively. Each match is one excerpt headed by its compaction id;
// the newest archive comes first. `compaction_id` limits the search to that archive.
HistorySearchOutput SearchArchives(const std::vector<ArchivedCompaction>& archives,
                                   const std::string& query,
                                   const std::optional<std::string>& compaction_id);

// The tool over one Session's archives. It reads only that Session's archive directory.
std::unique_ptr<agent_core::Tool> MakeHistorySearchTool(const SessionStore& store,
                                                        protocol::SessionMetadata session);

}  // namespace mcode::app
