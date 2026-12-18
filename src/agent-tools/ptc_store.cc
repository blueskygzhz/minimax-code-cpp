#include "agent-tools/ptc_store.h"

#include <openssl/sha.h>

#include <algorithm>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iterator>
#include <map>
#include <string_view>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "shared/jsonl.h"

namespace mcode::agent_tools {
namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

constexpr char kIndexFile[] = "index.json";
constexpr std::uint64_t kIndexSchemaVersion = 1;
constexpr std::size_t kSha256HexLength = 64;

// Bytes of the UTF-8 sequence that starts with `lead`.
std::size_t CodePointWidth(unsigned char lead) {
  if (lead >= 0xF0) return 4;
  if (lead >= 0xE0) return 3;
  if (lead >= 0xC0) return 2;
  return 1;
}

// UTF-16 code units of a UTF-8 string: the length the guest's key.length reports.
std::size_t Utf16Length(const std::string& text) {
  std::size_t units = 0;
  for (std::size_t i = 0; i < text.size();) {
    const std::size_t width = CodePointWidth(static_cast<unsigned char>(text[i]));
    units += width == 4 ? 2 : 1;
    i += width;
  }
  return units;
}

// The first `limit` code points of a UTF-8 string, never splitting one.
std::string FirstCodePoints(const std::string& text, std::size_t limit) {
  std::size_t chars = 0;
  std::size_t end = 0;
  while (end < text.size() && chars < limit) {
    end += CodePointWidth(static_cast<unsigned char>(text[end]));
    ++chars;
  }
  return text.substr(0, std::min(end, text.size()));
}

std::string Sha256Hex(const std::string& text) {
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(text.data()), text.size(), digest);
  static constexpr char kHex[] = "0123456789abcdef";
  std::string hex;
  hex.reserve(SHA256_DIGEST_LENGTH * 2);
  for (unsigned char byte : digest) {
    hex += kHex[byte >> 4];
    hex += kHex[byte & 0x0F];
  }
  return hex;
}

// The file that holds one key's value: the digest of the key and the index generation that wrote
// it. It is built only from hex digits and digits, so no key text can name a path.
std::string ValueFileName(const std::string& key, std::uint64_t generation) {
  return Sha256Hex(key) + "." + std::to_string(generation) + ".json";
}

// True for a name the store writes: 64 lowercase hex digits, '.', a generation, ".json". An index
// that names anything else is refused, so a tampered index cannot point a read outside the store.
bool IsValueFileName(const std::string& name) {
  constexpr std::string_view kSuffix = ".json";
  if (name.size() <= kSha256HexLength + 1 + kSuffix.size()) return false;
  if (name.compare(name.size() - kSuffix.size(), kSuffix.size(), kSuffix.data()) != 0) return false;
  if (name[kSha256HexLength] != '.') return false;
  for (std::size_t i = 0; i < kSha256HexLength; ++i) {
    const char c = name[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  for (std::size_t i = kSha256HexLength + 1; i < name.size() - kSuffix.size(); ++i) {
    if (name[i] < '0' || name[i] > '9') return false;
  }
  return true;
}

struct StoredEntry {
  std::string file;
  std::size_t bytes = 0;
  std::optional<std::string> desc;
};

struct IndexState {
  std::uint64_t generation = 0;
  std::map<std::string, StoredEntry> entries;
};

std::size_t TotalBytes(const IndexState& state) {
  std::size_t total = 0;
  for (const auto& [key, entry] : state.entries) total += entry.bytes;
  return total;
}

// Reads index.json. A missing file is an empty store; a file that is not a valid index is an error,
// so a commit never replaces values it cannot account for.
bool LoadIndex(const fs::path& dir, IndexState& state, std::string& error) {
  const fs::path file = dir / kIndexFile;
  std::error_code ec;
  if (!fs::exists(file, ec)) return true;
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    error = "PTC store index is unreadable.";
    return false;
  }
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const json doc = json::parse(text, nullptr, false);
  const bool shaped = doc.is_object() && doc.contains("schemaVersion") &&
                      doc["schemaVersion"].is_number_unsigned() &&
                      doc["schemaVersion"].get<std::uint64_t>() == kIndexSchemaVersion &&
                      doc.contains("generation") && doc["generation"].is_number_unsigned() &&
                      doc.contains("entries") && doc["entries"].is_array();
  if (!shaped) {
    error = "PTC store index is unreadable.";
    return false;
  }
  IndexState parsed;
  parsed.generation = doc["generation"].get<std::uint64_t>();
  for (const json& item : doc["entries"]) {
    const bool valid = item.is_object() && item.contains("key") && item["key"].is_string() &&
                       item.contains("file") && item["file"].is_string() &&
                       IsValueFileName(item["file"].get<std::string>()) &&
                       item.contains("bytes") && item["bytes"].is_number_unsigned();
    if (!valid) {
      error = "PTC store index is unreadable.";
      return false;
    }
    StoredEntry entry;
    entry.file = item["file"].get<std::string>();
    entry.bytes = item["bytes"].get<std::size_t>();
    if (item.contains("desc") && item["desc"].is_string()) {
      entry.desc = item["desc"].get<std::string>();
    }
    if (!parsed.entries.emplace(item["key"].get<std::string>(), std::move(entry)).second) {
      error = "PTC store index is unreadable.";
      return false;
    }
  }
  state = std::move(parsed);
  return true;
}

std::string SerializeIndex(const IndexState& state) {
  json entries = json::array();
  for (const auto& [key, entry] : state.entries) {
    json item{{"key", key}, {"file", entry.file}, {"bytes", entry.bytes}};
    if (entry.desc) item["desc"] = *entry.desc;
    entries.push_back(std::move(item));
  }
  return json{{"schemaVersion", kIndexSchemaVersion},
              {"generation", state.generation},
              {"entries", std::move(entries)}}
      .dump();
}

}  // namespace

std::optional<std::string> ValidatePtcStoreWrite(const PtcStoreWrite& write) {
  if (write.key.empty()) return "PTC store key must be a non-empty string.";
  if (Utf16Length(write.key) > kPtcStoreMaxKeyLength) {
    return "PTC store key is longer than " + std::to_string(kPtcStoreMaxKeyLength) +
           " characters.";
  }
  if (write.value_json.size() > kPtcStoreMaxValueBytes) {
    return "PTC stored value is " + std::to_string(write.value_json.size()) +
           " bytes, over the " + std::to_string(kPtcStoreMaxValueBytes) +
           "-byte limit; store a smaller value.";
  }
  return std::nullopt;
}

PtcSessionStore::PtcSessionStore(fs::path dir) : dir_(std::move(dir)) {}

std::vector<PtcStoreIndexEntry> PtcSessionStore::Index() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<PtcStoreIndexEntry> entries;
  try {
    IndexState state;
    std::string error;
    if (!LoadIndex(dir_, state, error)) return entries;
    for (const auto& [key, entry] : state.entries) {
      entries.push_back(PtcStoreIndexEntry{key, entry.bytes, entry.desc});
    }
  } catch (const std::exception&) {
    entries.clear();
  }
  return entries;
}

std::optional<std::string> PtcSessionStore::Read(const std::string& key) const {
  std::lock_guard<std::mutex> lock(mutex_);
  try {
    IndexState state;
    std::string error;
    if (!LoadIndex(dir_, state, error)) return std::nullopt;
    const auto found = state.entries.find(key);
    if (found == state.entries.end()) return std::nullopt;
    std::ifstream in(dir_ / found->second.file, std::ios::binary);
    if (!in) return std::nullopt;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.size() != found->second.bytes) return std::nullopt;
    return text;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::optional<std::string> PtcSessionStore::Commit(const std::vector<PtcStoreWrite>& writes) {
  if (writes.empty()) return std::nullopt;
  std::lock_guard<std::mutex> lock(mutex_);
  try {
    IndexState state;
    std::string error;
    if (!LoadIndex(dir_, state, error)) return error;

    // Every write is applied to a copy first, so a refusal leaves the stored values untouched.
    IndexState next = state;
    std::map<std::string, std::string> values;  // the last value written to each key
    std::size_t total = TotalBytes(state);
    for (const PtcStoreWrite& write : writes) {
      if (const auto refusal = ValidatePtcStoreWrite(write)) return refusal;
      const std::size_t bytes = write.value_json.size();
      const auto found = next.entries.find(write.key);
      const bool is_new = found == next.entries.end();
      if (is_new && next.entries.size() >= kPtcStoreMaxKeys) {
        return "PTC store holds at most " + std::to_string(kPtcStoreMaxKeys) +
               " keys; overwrite a key that is already stored instead.";
      }
      const std::size_t previous = is_new ? 0 : found->second.bytes;
      if (total - previous + bytes > kPtcStoreMaxTotalBytes) {
        return "PTC store would hold more than " + std::to_string(kPtcStoreMaxTotalBytes) +
               " bytes; store a smaller value or overwrite a key that is already stored.";
      }
      total = total - previous + bytes;
      StoredEntry& entry = next.entries[write.key];
      entry.bytes = bytes;
      if (write.desc) entry.desc = FirstCodePoints(*write.desc, kPtcStoreMaxDescChars);
      values[write.key] = write.value_json;
    }

    const std::uint64_t generation = state.generation + 1;
    next.generation = generation;
    std::error_code ec;
    fs::create_directories(dir_, ec);
    if (ec) return "PTC store directory could not be created.";

    // Value files first, under names no earlier generation used; the index replaces them last.
    std::vector<fs::path> created;
    const auto discard_created = [&created] {
      for (const fs::path& path : created) {
        std::error_code remove_error;
        fs::remove(path, remove_error);
      }
    };
    for (const auto& [key, value] : values) {
      StoredEntry& entry = next.entries[key];
      entry.file = ValueFileName(key, generation);
      const fs::path path = dir_ / entry.file;
      std::string write_error;
      if (!shared::WriteFileAtomic(path, value, write_error)) {
        discard_created();
        return "PTC store could not write a value: " + write_error;
      }
      created.push_back(path);
    }
    std::string index_error;
    if (!shared::WriteFileAtomic(dir_ / kIndexFile, SerializeIndex(next), index_error)) {
      discard_created();
      return "PTC store could not publish its index: " + index_error;
    }

    // The index names only the new files now; the replaced ones are no longer referenced.
    for (const auto& [key, value] : values) {
      (void)value;
      const auto old = state.entries.find(key);
      if (old == state.entries.end() || old->second.file == next.entries[key].file) continue;
      std::error_code remove_error;
      fs::remove(dir_ / old->second.file, remove_error);
    }
    return std::nullopt;
  } catch (const std::exception& error) {
    return std::string("PTC store could not be written: ") + error.what();
  }
}

PtcStoreCounts PtcSessionStore::Counts() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return counts_;
}

void PtcSessionStore::AddCounts(std::uint64_t loads, std::uint64_t rejected) {
  std::lock_guard<std::mutex> lock(mutex_);
  counts_.loads += loads;
  counts_.rejected += rejected;
}

}  // namespace mcode::agent_tools
