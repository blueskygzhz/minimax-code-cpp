#include "agent-modules/session-report/llm_call_report_store.h"

#include <cctype>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <sstream>
#include <system_error>

#include <nlohmann/json.hpp>

namespace mcode::agent_modules::session_report {
namespace fs = std::filesystem;

namespace {

constexpr const char* kCurrentFileName = "llm-call.json";

bool ReadFile(const fs::path& path, std::string& out, bool& exists, std::string& error) {
  std::error_code ec;
  exists = fs::exists(path, ec);
  if (ec) {
    error = "cannot inspect " + path.string() + ": " + ec.message();
    return false;
  }
  if (!exists) return true;

  std::ifstream in(path, std::ios::binary);
  if (!in) {
    error = "cannot read " + path.string();
    return false;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  if (in.bad()) {
    error = "cannot read " + path.string();
    return false;
  }
  out = buffer.str();
  return true;
}

std::string SafeCompactionId(const std::string& value) {
  std::size_t begin = 0;
  while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin]))) ++begin;
  std::size_t end = value.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;

  std::string sanitized;
  sanitized.reserve(end - begin);
  for (std::size_t index = begin; index < end; ++index) {
    const unsigned char c = static_cast<unsigned char>(value[index]);
    sanitized.push_back(std::isalnum(c) || c == '.' || c == '_' || c == '-' ?
                            static_cast<char>(c) :
                            '-');
  }
  if (sanitized.empty()) return {};
  if (!std::isalnum(static_cast<unsigned char>(sanitized.front()))) sanitized.insert(0, "c");
  if (sanitized.size() > 120) sanitized.resize(120);
  return sanitized;
}

bool IsSnapshotFileForCompaction(const std::string& name, const std::string& compaction_id) {
  // Canonical snapshots are g<12 digits>--<safe compaction id>.jsonl.
  constexpr std::size_t kIdOffset = 15;
  constexpr std::string::size_type kSuffixLength = 6;  // .jsonl
  if (name.size() <= kIdOffset + kSuffixLength || name[0] != 'g' ||
      name.compare(13, 2, "--") != 0 || name.compare(name.size() - kSuffixLength, kSuffixLength,
                                                      ".jsonl") != 0) {
    return false;
  }
  for (std::size_t index = 1; index < 13; ++index) {
    if (name[index] < '0' || name[index] > '9') return false;
  }
  const std::string id = name.substr(kIdOffset, name.size() - kIdOffset - kSuffixLength);
  if (id.empty() || !std::isalnum(static_cast<unsigned char>(id.front()))) return false;
  for (char c : id) {
    const unsigned char value = static_cast<unsigned char>(c);
    if (!std::isalnum(value) && c != '.' && c != '_' && c != '-') return false;
  }
  return id == compaction_id;
}

bool FindSnapshot(const fs::path& snapshots_dir, const std::string& compaction_id,
                  fs::path& snapshot, bool& found, std::string& error) {
  std::error_code ec;
  const bool directory_exists = fs::exists(snapshots_dir, ec);
  if (ec) {
    error = "cannot inspect " + snapshots_dir.string() + ": " + ec.message();
    return false;
  }
  if (!directory_exists) return true;
  if (!fs::is_directory(snapshots_dir, ec)) {
    error = "cannot inspect snapshots directory " + snapshots_dir.string();
    if (ec) error += ": " + ec.message();
    return false;
  }

  fs::directory_iterator it(snapshots_dir, ec);
  if (ec) {
    error = "cannot read snapshots directory " + snapshots_dir.string() + ": " + ec.message();
    return false;
  }
  for (const fs::directory_entry& entry : it) {
    const fs::file_status status = entry.symlink_status(ec);
    if (ec) {
      error = "cannot inspect snapshot " + entry.path().string() + ": " + ec.message();
      return false;
    }
    if (!fs::is_regular_file(status) ||
        !IsSnapshotFileForCompaction(entry.path().filename().string(), compaction_id)) {
      continue;
    }
    if (found) {
      error = "the compaction id matches more than one session snapshot.";
      return false;
    }
    snapshot = entry.path();
    found = true;
  }
  return true;
}

using json = nlohmann::json;

bool HasExactlyKeys(const json& value, std::initializer_list<const char*> keys) {
  if (!value.is_object() || value.size() != keys.size()) return false;
  for (const char* key : keys) {
    if (!value.contains(key)) return false;
  }
  return true;
}

bool IsInt64(const json& value) {
  if (!value.is_number_integer()) return false;
  try {
    (void)value.get<std::int64_t>();
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool IsRevision(const json& value) {
  if (!value.is_string()) return false;
  const std::string revision = value.get<std::string>();
  constexpr char kPrefix[] = "sha256:";
  if (revision.size() != sizeof(kPrefix) - 1 + 64 ||
      revision.compare(0, sizeof(kPrefix) - 1, kPrefix) != 0) {
    return false;
  }
  for (std::size_t index = sizeof(kPrefix) - 1; index < revision.size(); ++index) {
    const char c = revision[index];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

bool IsSafeArchiveId(const std::string& value) {
  if (value.empty() || value.size() > 120 ||
      !std::isalnum(static_cast<unsigned char>(value.front()))) {
    return false;
  }
  for (char c : value) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (!std::isalnum(byte) && c != '.' && c != '_' && c != '-') return false;
  }
  return true;
}

std::string ArchiveSafeCompactionId(const std::string& value) {
  // Match SessionStore::ReplaceLedger's archive-plan safeCompactionId exactly.
  if (value.empty()) return {};
  std::string safe;
  safe.reserve(value.size());
  for (char c : value) {
    const unsigned char byte = static_cast<unsigned char>(c);
    safe.push_back(std::isalnum(byte) || c == '.' || c == '_' || c == '-' ? c : '-');
  }
  if (!std::isalnum(static_cast<unsigned char>(safe.front()))) safe.insert(0, "c");
  if (safe.size() > 120) safe.resize(120);
  return safe;
}

bool IsArchiveMessage(const json& message) {
  if (!message.is_object() || !message.contains("role") || !message["role"].is_string()) {
    return false;
  }
  const std::string role = message["role"].get<std::string>();
  if (role == "user") {
    return HasExactlyKeys(message, {"role", "text", "timestamp"}) && message["text"].is_string() &&
           IsInt64(message["timestamp"]);
  }
  if (role == "toolResult") {
    return HasExactlyKeys(message, {"role", "toolCallId", "toolName", "text", "isError",
                                    "timestamp"}) &&
           message["toolCallId"].is_string() && message["toolName"].is_string() &&
           message["text"].is_string() && message["isError"].is_boolean() &&
           IsInt64(message["timestamp"]);
  }
  if (role != "assistant") return false;

  const bool has_error = message.contains("errorMessage");
  if (message.size() != (has_error ? 8u : 7u) || !message.contains("content") ||
      !message["content"].is_array() || !message.contains("api") || !message["api"].is_string() ||
      !message.contains("model") || !message["model"].is_string() ||
      !message.contains("usage") ||
      !HasExactlyKeys(message["usage"], {"input", "output", "cacheRead", "cacheWrite", "reasoning",
                                         "totalTokens"}) ||
      !IsInt64(message["usage"]["input"]) || !IsInt64(message["usage"]["output"]) ||
      !IsInt64(message["usage"]["cacheRead"]) || !IsInt64(message["usage"]["cacheWrite"]) ||
      !IsInt64(message["usage"]["reasoning"]) || !IsInt64(message["usage"]["totalTokens"]) ||
      !message.contains("stopReason") || !message["stopReason"].is_string() ||
      !message.contains("timestamp") || !IsInt64(message["timestamp"]) ||
      (has_error && !message["errorMessage"].is_string())) {
    return false;
  }
  const std::string stop_reason = message["stopReason"].get<std::string>();
  if (stop_reason != "stop" && stop_reason != "length" && stop_reason != "toolUse" &&
      stop_reason != "error" && stop_reason != "aborted") {
    return false;
  }
  for (const json& block : message["content"]) {
    if (!block.is_object() || !block.contains("type") || !block["type"].is_string()) return false;
    const std::string type = block["type"].get<std::string>();
    if (type == "text") {
      if (!HasExactlyKeys(block, {"type", "text"}) || !block["text"].is_string()) return false;
    } else if (type == "thinking") {
      if (!block.contains("thinking") || !block["thinking"].is_string() || block.size() < 2 ||
          block.size() > 4 ||
          (block.contains("thinkingSignature") && !block["thinkingSignature"].is_string()) ||
          (block.contains("redacted") && !block["redacted"].is_boolean())) {
        return false;
      }
      for (auto it = block.begin(); it != block.end(); ++it) {
        if (it.key() != "type" && it.key() != "thinking" && it.key() != "thinkingSignature" &&
            it.key() != "redacted") {
          return false;
        }
      }
      if (block.value("redacted", false) && !block.contains("thinkingSignature")) return false;
    } else if (type == "toolCall") {
      if (!HasExactlyKeys(block, {"type", "id", "name", "arguments"}) ||
          !block["id"].is_string() || !block["name"].is_string() ||
          !block["arguments"].is_object()) {
        return false;
      }
    } else {
      return false;
    }
  }
  return true;
}

bool IsHistoryArtifact(const json& marker, std::int64_t archive_generation) {
  if (!HasExactlyKeys(marker, {"schemaVersion", "generation", "producedBy", "parentSnapshot"}) ||
      !marker["schemaVersion"].is_number_integer() || marker["schemaVersion"] != 1 ||
      !IsInt64(marker["generation"]) || marker["generation"].get<std::int64_t>() != archive_generation ||
      !marker["producedBy"].is_string() || marker["producedBy"].get<std::string>().empty() ||
      !HasExactlyKeys(marker["parentSnapshot"], {"generation", "compactionId", "revision"})) {
    return false;
  }
  const json& parent = marker["parentSnapshot"];
  if (!IsInt64(parent["generation"]) ||
      parent["generation"].get<std::int64_t>() != archive_generation - 1 ||
      !parent["compactionId"].is_string() ||
      !IsSafeArchiveId(parent["compactionId"].get<std::string>()) ||
      !IsRevision(parent["revision"])) {
    return false;
  }
  return true;
}

bool ValidateCompactionArchive(const json& archive, const std::string& safe_id) {
  const bool has_history_artifact = archive.is_object() && archive.contains("historyArtifact");
  if (!HasExactlyKeys(archive, has_history_artifact
                                   ? std::initializer_list<const char*>{"schemaVersion", "generation",
                                                                        "compactionId", "revision",
                                                                        "successorGeneration",
                                                                        "successorRevision", "records",
                                                                        "replacement", "historyArtifact"}
                                   : std::initializer_list<const char*>{"schemaVersion", "generation",
                                                                        "compactionId", "revision",
                                                                        "successorGeneration",
                                                                        "successorRevision", "records",
                                                                        "replacement"}) ||
      !archive["schemaVersion"].is_number_integer() || archive["schemaVersion"] != 1 ||
      !IsInt64(archive["generation"]) || !IsInt64(archive["successorGeneration"]) ||
      !archive["compactionId"].is_string() ||
      archive["compactionId"].get<std::string>() != safe_id || !IsSafeArchiveId(safe_id) ||
      !IsRevision(archive["revision"]) || !IsRevision(archive["successorRevision"]) ||
      !archive["records"].is_array() || !archive["replacement"].is_object()) {
    return false;
  }
  const std::int64_t generation = archive["generation"].get<std::int64_t>();
  const std::int64_t successor_generation = archive["successorGeneration"].get<std::int64_t>();
  if (generation < 0 || generation == std::numeric_limits<std::int64_t>::max() ||
      successor_generation != generation + 1) {
    return false;
  }
  const json& replacement = archive["replacement"];
  if (!HasExactlyKeys(replacement, {"replacementId", "strategyVersion", "summary",
                                    "compactedMessages", "keptMessages", "firstKeptIndex",
                                    "tokensBefore", "tokensAfter"}) ||
      !replacement["replacementId"].is_string() ||
      ArchiveSafeCompactionId(replacement["replacementId"].get<std::string>()) != safe_id ||
      !replacement["strategyVersion"].is_string() || !replacement["summary"].is_string() ||
      !IsInt64(replacement["compactedMessages"]) || !IsInt64(replacement["keptMessages"]) ||
      !IsInt64(replacement["firstKeptIndex"]) || !IsInt64(replacement["tokensBefore"]) ||
      !IsInt64(replacement["tokensAfter"])) {
    return false;
  }
  for (const json& record : archive["records"]) {
    if (!IsArchiveMessage(record)) return false;
  }
  return !has_history_artifact || IsHistoryArtifact(archive["historyArtifact"], generation);
}

bool FindArchive(const fs::path& compactions_dir, const std::string& compaction_id,
                 fs::path& archive_path, bool& found, std::string& error) {
  const std::string safe_id = ArchiveSafeCompactionId(compaction_id);
  if (safe_id.empty()) return true;
  const fs::path candidate = compactions_dir / (safe_id + ".json");
  std::error_code ec;
  const fs::file_status status = fs::symlink_status(candidate, ec);
  if (ec == std::errc::no_such_file_or_directory || status.type() == fs::file_type::not_found) {
    return true;
  }
  if (ec) {
    error = "cannot inspect compaction archive " + candidate.string() + ": " + ec.message();
    return false;
  }
  if (!fs::is_regular_file(status)) {
    error = "compaction archive is not a regular file: " + candidate.string();
    return false;
  }
  std::string content;
  bool exists = false;
  if (!ReadFile(candidate, content, exists, error)) return false;
  if (!exists) return true;
  json archive = json::parse(content, nullptr, false);
  if (archive.is_discarded() || !ValidateCompactionArchive(archive, safe_id)) {
    error = "invalid compaction archive " + candidate.string();
    return false;
  }
  archive_path = candidate;
  found = true;
  return true;
}

bool WriteAtomic(const fs::path& path, const std::string& content, std::string& error) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  if (ec) {
    error = "cannot create " + path.parent_path().string() + ": " + ec.message();
    return false;
  }
  const fs::path temp = path.parent_path() / (path.filename().string() + ".tmp");
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
      error = "cannot write " + temp.string();
      return false;
    }
    out << content;
    if (!out) {
      error = "short write to " + temp.string();
      return false;
    }
  }
  fs::rename(temp, path, ec);
  if (ec) {
    error = "cannot replace " + path.string() + ": " + ec.message();
    return false;
  }
  return true;
}

}  // namespace

LlmCallReportStore::LlmCallReportStore(fs::path session_dir, fs::path snapshots_dir,
                                       std::int64_t max_envelope_bytes)
    : LlmCallReportStore(session_dir, std::move(snapshots_dir), session_dir / "compactions",
                         max_envelope_bytes) {}

LlmCallReportStore::LlmCallReportStore(fs::path session_dir, fs::path snapshots_dir,
                                       fs::path compactions_dir,
                                       std::int64_t max_envelope_bytes)
    : session_dir_(std::move(session_dir)),
      snapshots_dir_(std::move(snapshots_dir)),
      compactions_dir_(std::move(compactions_dir)),
      current_file_(session_dir_ / kCurrentFileName),
      max_envelope_bytes_(max_envelope_bytes) {}

bool LlmCallReportStore::WriteCurrent(const LlmCallEnvelope& envelope, std::string& error) {
  const std::string content = SerializeCanonicalJson(ToJson(envelope));
  if (max_envelope_bytes_ > 0 &&
      static_cast<std::int64_t>(content.size()) > max_envelope_bytes_) {
    error = "the LLM call envelope exceeds the report size limit.";
    return false;
  }
  const std::string key = current_file_.string();
  const std::string fingerprint = Fingerprint(content);
  auto it = fingerprints_.find(key);
  if (it != fingerprints_.end() && it->second == fingerprint) return true;
  if (!WriteAtomic(current_file_, content, error)) return false;
  fingerprints_[key] = fingerprint;
  return true;
}

bool LlmCallReportStore::FreezeCompletedCompaction(const std::string& compaction_id,
                                                   std::string& error) {
  const std::string safe_id = SafeCompactionId(compaction_id);
  if (safe_id.empty()) {
    error = "the compaction id is required.";
    return false;
  }

  std::string content;
  bool current_exists = false;
  if (!ReadFile(current_file_, content, current_exists, error)) return false;
  if (!current_exists) return true;  // nothing to freeze

  fs::path snapshot;
  bool snapshot_found = false;
  if (!FindSnapshot(snapshots_dir_, safe_id, snapshot, snapshot_found, error)) return false;

  fs::path archive;
  bool archive_found = false;
  if (!FindArchive(compactions_dir_, compaction_id, archive, archive_found, error)) return false;
  if (snapshot_found && archive_found) {
    error = "the compaction id matches both a session snapshot and a compaction archive.";
    return false;
  }
  if (!snapshot_found && !archive_found) return true;

  const fs::path frozen = snapshot_found
                              ? snapshots_dir_ / ("env-" + snapshot.stem().string() + ".json")
                              : compactions_dir_ / ("env-" + archive.stem().string() + ".json");
  std::string existing;
  bool frozen_exists = false;
  if (!ReadFile(frozen, existing, frozen_exists, error)) return false;
  if (frozen_exists && existing != content) {
    error = "the frozen envelope conflicts with an existing compaction report.";
    return false;
  }
  if (!frozen_exists && !WriteAtomic(frozen, content, error)) return false;

  // Keep current evidence until its frozen copy is durable. A successful freeze
  // consumes it so a later identical envelope can be written for the next Turn.
  std::error_code ec;
  fs::remove(current_file_, ec);
  if (ec) {
    error = "cannot remove " + current_file_.string() + ": " + ec.message();
    return false;
  }
  fingerprints_.erase(current_file_.string());
  return true;
}

}  // namespace mcode::agent_modules::session_report
