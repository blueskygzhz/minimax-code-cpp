#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace mcode::agent_tools {

// Upstream PTC_STORE_MAX_KEY_LENGTH: the longest key store and load accept, counted in UTF-16 code
// units (the JavaScript string length the guest checks).
inline constexpr std::size_t kPtcStoreMaxKeyLength = 256;
// The largest encoded value one store call may write.
inline constexpr std::size_t kPtcStoreMaxValueBytes = 1024 * 1024;
// The most keys one Session's store holds.
inline constexpr std::size_t kPtcStoreMaxKeys = 200;
// The most bytes the live values of one Session's store hold together.
inline constexpr std::size_t kPtcStoreMaxTotalBytes = 16 * 1024 * 1024;
// A description is cut to this many code points when it is written (upstream STORED_DESC_CHARS).
inline constexpr std::size_t kPtcStoreMaxDescChars = 1024;

// One stored key as a program start sees it: the key, its encoded size and its description.
struct PtcStoreIndexEntry {
  std::string key;
  std::size_t bytes = 0;  // UTF-8 size of the stored JSON text
  std::optional<std::string> desc;
};

// One `store(key, value, desc)` call, already encoded as JSON text.
struct PtcStoreWrite {
  std::string key;
  std::string value_json;
  // Absent: the key keeps the description it has (upstream encodeRecord).
  std::optional<std::string> desc;
};

// The calls a program made that the host counted (upstream storeCounts). Kept in memory only.
struct PtcStoreCounts {
  std::uint64_t loads = 0;
  std::uint64_t rejected = 0;
};

// The refusal text for a write that breaks the key or value-size rule, or nullopt when it may be
// stored. The worker applies the same rule to what the guest sends.
std::optional<std::string> ValidatePtcStoreWrite(const PtcStoreWrite& write);

// The values one Session stored by `store`, kept in the Session's own directory. Every key is one
// file named by the SHA-256 of the key, so no key text ever becomes a path. A commit writes the new
// value files and then replaces index.json atomically; the index is the only source of truth.
class PtcSessionStore {
 public:
  explicit PtcSessionStore(std::filesystem::path dir);

  // Keys the Session holds with their sizes and descriptions. Empty when nothing is stored or the
  // index cannot be read.
  std::vector<PtcStoreIndexEntry> Index() const;

  // The stored value's JSON text, or nullopt when the key is unknown or its file is unreadable.
  std::optional<std::string> Read(const std::string& key) const;

  // Persists the writes all or nothing. Every write is checked against the Session's limits first
  // (keys, total bytes, value size); a refusal returns its text and leaves the store as it was.
  // Returns nullopt on success.
  std::optional<std::string> Commit(const std::vector<PtcStoreWrite>& writes);

  PtcStoreCounts Counts() const;
  void AddCounts(std::uint64_t loads, std::uint64_t rejected);

 private:
  std::filesystem::path dir_;
  mutable std::mutex mutex_;
  PtcStoreCounts counts_;
};

using PtcStoreHandle = std::shared_ptr<PtcSessionStore>;

}  // namespace mcode::agent_tools
