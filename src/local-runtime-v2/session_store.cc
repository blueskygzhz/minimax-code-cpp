#include "local-runtime-v2/session_store.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <system_error>

#include <openssl/sha.h>

#include "shared/jsonl.h"
#include "shared/strings.h"
#include "shared/uuid.h"

namespace mcode::app {
namespace fs = std::filesystem;
namespace {

using json = nlohmann::json;

bool JsonInt64(const json& value, std::int64_t& out);

json UsageToJson(const agent_runtime::Usage& usage) {
  return {{"input", usage.input},
          {"output", usage.output},
          {"cacheRead", usage.cache_read},
          {"cacheWrite", usage.cache_write},
          {"reasoning", usage.reasoning},
          {"totalTokens", usage.total_tokens}};
}

agent_runtime::Usage UsageFromJson(const json& value) {
  agent_runtime::Usage usage;
  if (!value.is_object()) return usage;
  usage.input = value.value("input", std::int64_t{0});
  usage.output = value.value("output", std::int64_t{0});
  usage.cache_read = value.value("cacheRead", std::int64_t{0});
  usage.cache_write = value.value("cacheWrite", std::int64_t{0});
  usage.reasoning = value.value("reasoning", std::int64_t{0});
  usage.total_tokens = value.value("totalTokens", std::int64_t{0});
  return usage;
}

json ContentToJson(const agent_runtime::ContentBlock& block) {
  if (const auto* text = std::get_if<agent_runtime::TextBlock>(&block)) {
    return {{"type", "text"}, {"text", text->text}};
  }
  if (const auto* thinking = std::get_if<agent_runtime::ThinkingBlock>(&block)) {
    if (thinking->redacted && !thinking->thinking_signature) {
      throw std::invalid_argument("redacted thinking block is missing opaque data");
    }
    json out = {{"type", "thinking"}, {"thinking", thinking->thinking}};
    if (thinking->thinking_signature) out["thinkingSignature"] = *thinking->thinking_signature;
    if (thinking->redacted) out["redacted"] = true;
    return out;
  }
  const auto& call = std::get<agent_runtime::ToolCallBlock>(block);
  return {{"type", "toolCall"}, {"id", call.id}, {"name", call.name}, {"arguments", call.arguments}};
}

std::optional<agent_runtime::ContentBlock> ContentFromJson(const json& value) {
  if (!value.is_object() || !value.contains("type") || !value["type"].is_string()) {
    return std::nullopt;
  }
  const std::string type = value["type"].get<std::string>();
  if (type == "text") {
    if (!value.contains("text") || !value["text"].is_string()) return std::nullopt;
    return agent_runtime::TextBlock{value["text"].get<std::string>()};
  }
  if (type == "thinking") {
    if (!value.contains("thinking") || !value["thinking"].is_string() ||
        (value.contains("thinkingSignature") && !value["thinkingSignature"].is_string()) ||
        (value.contains("redacted") && !value["redacted"].is_boolean())) {
      return std::nullopt;
    }
    agent_runtime::ThinkingBlock thinking;
    thinking.thinking = value["thinking"].get<std::string>();
    if (value.contains("thinkingSignature")) {
      thinking.thinking_signature = value["thinkingSignature"].get<std::string>();
    }
    thinking.redacted = value.value("redacted", false);
    if (thinking.redacted && !thinking.thinking_signature) return std::nullopt;
    return thinking;
  }
  if (type == "toolCall") {
    if (!value.contains("id") || !value["id"].is_string() || !value.contains("name") ||
        !value["name"].is_string() || !value.contains("arguments") ||
        !value["arguments"].is_object()) {
      return std::nullopt;
    }
    agent_runtime::ToolCallBlock call;
    call.id = value["id"].get<std::string>();
    call.name = value["name"].get<std::string>();
    call.arguments = value["arguments"];
    return call;
  }
  return std::nullopt;
}

json MessageToJson(const agent_runtime::Message& message) {
  if (const auto* user = std::get_if<agent_runtime::UserMessage>(&message)) {
    return {{"role", "user"}, {"text", user->text}, {"timestamp", user->timestamp_ms}};
  }
  if (const auto* assistant = std::get_if<agent_runtime::AssistantMessage>(&message)) {
    json content = json::array();
    for (const auto& block : assistant->content) content.push_back(ContentToJson(block));
    json out = {{"role", "assistant"},
                {"content", content},
                {"api", assistant->api},
                {"model", assistant->model},
                {"usage", UsageToJson(assistant->usage)},
                {"stopReason", agent_runtime::ToString(assistant->stop_reason)},
                {"timestamp", assistant->timestamp_ms}};
    if (assistant->error_message) out["errorMessage"] = *assistant->error_message;
    return out;
  }
  const auto& result = std::get<agent_runtime::ToolResultMessage>(message);
  return {{"role", "toolResult"},
          {"toolCallId", result.tool_call_id},
          {"toolName", result.tool_name},
          {"text", result.text},
          {"isError", result.is_error},
          {"timestamp", result.timestamp_ms}};
}

std::optional<agent_runtime::Message> MessageFromJson(const json& value) {
  if (!value.is_object() || !value.contains("role") || !value["role"].is_string()) {
    return std::nullopt;
  }
  const std::string role = value["role"].get<std::string>();
  if (role == "user") {
    std::int64_t timestamp = 0;
    if (!value.contains("text") || !value["text"].is_string() ||
        !value.contains("timestamp") || !JsonInt64(value["timestamp"], timestamp)) {
      return std::nullopt;
    }
    return agent_runtime::UserMessage{value["text"].get<std::string>(), timestamp};
  }
  if (role == "assistant") {
    std::int64_t timestamp = 0;
    if (!value.contains("content") || !value["content"].is_array() || !value.contains("api") ||
        !value["api"].is_string() || !value.contains("model") || !value["model"].is_string() ||
        !value.contains("usage") || !value["usage"].is_object() ||
        !value.contains("stopReason") || !value["stopReason"].is_string() ||
        !value.contains("timestamp") || !JsonInt64(value["timestamp"], timestamp) ||
        (value.contains("errorMessage") && !value["errorMessage"].is_string())) {
      return std::nullopt;
    }
    agent_runtime::AssistantMessage assistant;
    for (const json& item : value["content"]) {
      std::optional<agent_runtime::ContentBlock> block = ContentFromJson(item);
      if (!block) return std::nullopt;
      assistant.content.push_back(std::move(*block));
    }
    assistant.api = value["api"].get<std::string>();
    assistant.model = value["model"].get<std::string>();
    assistant.usage = UsageFromJson(value["usage"]);
    assistant.stop_reason =
        agent_runtime::StopReasonFromString(value["stopReason"].get<std::string>());
    if (value.contains("errorMessage")) {
      assistant.error_message = value["errorMessage"].get<std::string>();
    }
    assistant.timestamp_ms = timestamp;
    return assistant;
  }
  if (role == "toolResult") {
    std::int64_t timestamp = 0;
    if (!value.contains("toolCallId") || !value["toolCallId"].is_string() ||
        !value.contains("toolName") || !value["toolName"].is_string() ||
        !value.contains("text") || !value["text"].is_string() || !value.contains("isError") ||
        !value["isError"].is_boolean() || !value.contains("timestamp") ||
        !JsonInt64(value["timestamp"], timestamp)) {
      return std::nullopt;
    }
    return agent_runtime::ToolResultMessage{value["toolCallId"].get<std::string>(),
                                            value["toolName"].get<std::string>(),
                                            value["text"].get<std::string>(),
                                            value["isError"].get<bool>(), timestamp};
  }
  return std::nullopt;
}

// One ledger line: the record plus the stable id messages are addressed by
// (`listMessagePage` cursor). The id sits beside the record, so the canonical
// serialization of the history — and its semantic revision — is unchanged.
json LedgerLine(const agent_runtime::Message& message, const std::string& id) {
  json line = MessageToJson(message);
  line["id"] = id.empty() ? shared::NewUuid() : id;
  return line;
}

std::string Canonical(const fs::path& path) {
  std::error_code ec;
  fs::path canonical = fs::weakly_canonical(path, ec);
  return ec ? path.lexically_normal().string() : canonical.string();
}

}  // namespace

SessionStore::SessionStore(config::RuntimePaths paths) : paths_(std::move(paths)) {}

SessionPaths SessionStore::PathsFor(const protocol::SessionMetadata& metadata) const {
  SessionPaths paths;
  paths.dir = config::SessionDir(paths_, metadata.created_at_ms, metadata.session_id);
  paths.manifest = paths.dir / "manifest.json";
  paths.snapshot = paths.dir / "snapshot.json";
  paths.ledger = paths.dir / "ledger.jsonl";
  paths.display = paths.dir / "display.jsonl";
  paths.usage = paths.dir / "usage.jsonl";
  paths.reports = paths.dir / "reports";
  return paths;
}

bool SessionStore::Create(protocol::SessionMetadata& metadata, std::string& error) {
  if (metadata.session_id.empty()) metadata.session_id = shared::NewUuid();
  if (metadata.created_at_ms == 0) metadata.created_at_ms = agent_runtime::NowMillis();
  if (metadata.updated_at_ms == 0) metadata.updated_at_ms = metadata.created_at_ms;

  const SessionPaths paths = PathsFor(metadata);
  std::error_code ec;
  fs::create_directories(paths.dir, ec);
  fs::create_directories(paths.reports, ec);
  if (ec) {
    error = "cannot create session directory: " + paths.dir.string();
    return false;
  }
  if (!SaveMetadata(metadata, error)) return false;

  json manifest = {{"schemaVersion", 1},
                   {"sessionId", metadata.session_id},
                   {"createdAtMs", metadata.created_at_ms},
                   {"updatedAtMs", metadata.updated_at_ms},
                   {"source", "local-runtime"},
                   {"layout", "v2-final-dated-session"},
                   {"paths", {{"sessionDir", paths.dir.string()},
                              {"ledger", paths.ledger.string()},
                              {"display", paths.display.string()},
                              {"snapshot", paths.snapshot.string()},
                              {"reports", paths.reports.string()}}}};
  return shared::WriteFileAtomic(paths.manifest, manifest.dump(2) + "\n", error);
}

bool SessionStore::SaveMetadata(const protocol::SessionMetadata& metadata, std::string& error) {
  const SessionPaths paths = PathsFor(metadata);
  return shared::WriteFileAtomic(paths.snapshot,
                                 protocol::SessionMetadataToJson(metadata).dump(2) + "\n", error);
}

namespace {

bool ReadSnapshot(const fs::path& snapshot, protocol::SessionMetadata& out,
                  std::string& error) {
  std::ifstream in(snapshot, std::ios::binary);
  if (!in) {
    error = "cannot read " + snapshot.string();
    return false;
  }
  json value = json::parse(in, nullptr, false);
  if (value.is_discarded()) {
    error = "invalid snapshot " + snapshot.string();
    return false;
  }
  return protocol::SessionMetadataFromJson(value, out, error);
}

}  // namespace

bool SessionStore::Load(const std::string& session_id, protocol::SessionMetadata& out,
                        std::string& error) {
  std::error_code ec;
  if (!fs::is_directory(paths_.sessions, ec)) {
    error = "session not found: " + session_id;
    return false;
  }
  for (fs::recursive_directory_iterator it(paths_.sessions, ec), end; !ec && it != end;
       it.increment(ec)) {
    if (!it->is_directory(ec)) continue;
    if (it->path().filename().string() != session_id) continue;
    if (!ReadSnapshot(it->path() / "snapshot.json", out, error)) return false;
    return true;
  }
  error = "session not found: " + session_id;
  return false;
}

std::optional<protocol::SessionMetadata> SessionStore::FindLatest(const fs::path& workspace,
                                                                  std::string& error) {
  std::error_code ec;
  if (!fs::is_directory(paths_.sessions, ec)) return std::nullopt;
  const std::string wanted = Canonical(workspace);
  std::optional<protocol::SessionMetadata> latest;
  for (fs::recursive_directory_iterator it(paths_.sessions, ec), end; !ec && it != end;
       it.increment(ec)) {
    if (!it->is_directory(ec)) continue;
    const fs::path snapshot = it->path() / "snapshot.json";
    if (!fs::exists(snapshot, ec)) continue;
    protocol::SessionMetadata metadata;
    std::string read_error;
    if (!ReadSnapshot(snapshot, metadata, read_error)) continue;
    if (Canonical(metadata.workspace_dir) != wanted) continue;
    if (!latest || metadata.updated_at_ms > latest->updated_at_ms) latest = metadata;
  }
  (void)error;
  return latest;
}

std::vector<protocol::SessionMetadata> SessionStore::List(std::size_t limit,
                                                          std::string& error) const {
  std::vector<protocol::SessionMetadata> sessions;
  std::error_code ec;
  if (!fs::is_directory(paths_.sessions, ec)) return sessions;
  for (fs::recursive_directory_iterator it(paths_.sessions, ec), end; !ec && it != end;
       it.increment(ec)) {
    if (!it->is_directory(ec)) continue;
    const fs::path snapshot = it->path() / "snapshot.json";
    if (!fs::exists(snapshot, ec)) continue;
    protocol::SessionMetadata metadata;
    std::string read_error;
    if (!ReadSnapshot(snapshot, metadata, read_error)) continue;
    sessions.push_back(std::move(metadata));
  }
  std::sort(sessions.begin(), sessions.end(),
            [](const protocol::SessionMetadata& left, const protocol::SessionMetadata& right) {
              return left.updated_at_ms > right.updated_at_ms;
            });
  if (limit > 0 && sessions.size() > limit) sessions.resize(limit);
  (void)error;
  return sessions;
}

bool SessionStore::AppendLedger(const protocol::SessionMetadata& metadata,
                                const std::vector<agent_runtime::Message>& messages,
                                std::string& error) {
  const SessionPaths paths = PathsFor(metadata);
  for (const agent_runtime::Message& message : messages) {
    if (!shared::AppendJsonLine(paths.ledger, LedgerLine(message, ""), error)) return false;
  }
  return true;
}

namespace {

// archive-plan.ts safeCompactionId: `[A-Za-z0-9._-]`, alphanumeric first, at most 120.
std::string SafeCompactionId(const std::string& value) {
  std::string sanitized;
  for (char c : value) {
    const bool safe = std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' ||
                      c == '-';
    sanitized.push_back(safe ? c : '-');
  }
  if (sanitized.empty()) sanitized = shared::NewUuid();
  if (!std::isalnum(static_cast<unsigned char>(sanitized.front()))) sanitized = "c" + sanitized;
  return sanitized.substr(0, 120);
}

// SHA-256 hex of `text`.
std::string Sha256Hex(const std::string& text) {
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(text.data()), text.size(), digest);
  static const char* const kHex = "0123456789abcdef";
  std::string hex;
  for (unsigned char byte : digest) {
    hex.push_back(kHex[byte >> 4]);
    hex.push_back(kHex[byte & 0x0F]);
  }
  return hex;
}

// history-rules: the turn-local reminders are runtime input, never history.
bool IsTurnReminder(const agent_runtime::Message& message) {
  const auto* user = std::get_if<agent_runtime::UserMessage>(&message);
  return user != nullptr && user->text.rfind("<system-reminder>", 0) == 0;
}

std::vector<agent_runtime::Message> WithoutReminders(
    const std::vector<agent_runtime::Message>& messages) {
  std::vector<agent_runtime::Message> kept;
  for (const agent_runtime::Message& message : messages) {
    if (!IsTurnReminder(message)) kept.push_back(message);
  }
  return kept;
}

// Stable semantic revision: SHA-256 over the JSON array of the records. nlohmann
// objects are key-sorted, so the dump is the recursively key-sorted serialization
// (canonical-record.ts semanticHistoryRevision).
std::string SemanticRevision(const std::vector<agent_runtime::Message>& records) {
  json array = json::array();
  for (const agent_runtime::Message& message : records) array.push_back(MessageToJson(message));
  return "sha256:" + Sha256Hex(array.dump());
}

json MarkerToJson(const HistoryGenerationMarker& marker) {
  return json{{"schemaVersion", 1},
              {"generation", marker.generation},
              {"producedBy", marker.produced_by},
              {"parentSnapshot",
               {{"generation", marker.parent_generation},
                {"compactionId", marker.parent_compaction_id},
                {"revision", marker.parent_revision}}}};
}

bool IsRevision(const std::string& value) {
  constexpr char kPrefix[] = "sha256:";
  if (value.size() != sizeof(kPrefix) - 1 + 64 ||
      value.compare(0, sizeof(kPrefix) - 1, kPrefix) != 0) {
    return false;
  }
  return std::all_of(value.begin() + sizeof(kPrefix) - 1, value.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}

bool IsSafeCompactionId(const std::string& value) {
  if (value.empty() || value.size() > 120 ||
      !std::isalnum(static_cast<unsigned char>(value.front()))) {
    return false;
  }
  return std::all_of(value.begin(), value.end(), [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-';
  });
}

bool JsonInt64(const json& value, std::int64_t& out) {
  if (!value.is_number_integer()) return false;
  try {
    out = value.get<std::int64_t>();
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool MarkerFromJson(const json& value, HistoryGenerationMarker& marker, std::string& error) {
  if (!value.is_object() || !value.contains("schemaVersion") ||
      !value["schemaVersion"].is_number_integer() || value["schemaVersion"] != 1 ||
      !value.contains("generation") || !value.contains("producedBy") ||
      !value.contains("parentSnapshot") || !value["parentSnapshot"].is_object()) {
    error = "invalid generation marker";
    return false;
  }
  const json& parent = value["parentSnapshot"];
  std::int64_t generation = 0;
  std::int64_t parent_generation = 0;
  if (!JsonInt64(value["generation"], generation) || generation < 1 ||
      !parent.contains("generation") || !JsonInt64(parent["generation"], parent_generation) ||
      parent_generation < 0 || parent_generation != generation - 1 ||
      !value["producedBy"].is_string() || value["producedBy"].get<std::string>().empty() ||
      !parent.contains("compactionId") || !parent["compactionId"].is_string() ||
      !IsSafeCompactionId(parent["compactionId"].get<std::string>()) ||
      !parent.contains("revision") || !parent["revision"].is_string() ||
      !IsRevision(parent["revision"].get<std::string>())) {
    error = "invalid generation marker";
    return false;
  }
  marker.generation = generation;
  marker.produced_by = value["producedBy"].get<std::string>();
  marker.parent_generation = parent_generation;
  marker.parent_compaction_id = parent["compactionId"].get<std::string>();
  marker.parent_revision = parent["revision"].get<std::string>();
  return true;
}

// The marker file of the active history; generation 0 has none. An existing
// but malformed marker is corruption, not an absent marker.
bool ReadMarker(const fs::path& archive_dir, std::optional<HistoryGenerationMarker>& marker,
                std::string& error) {
  marker.reset();
  const fs::path file = archive_dir / "generation.json";
  std::error_code ec;
  const bool exists = fs::exists(file, ec);
  if (ec) {
    error = "cannot inspect generation marker " + file.string() + ": " + ec.message();
    return false;
  }
  if (!exists) return true;
  std::vector<json> values;
  if (!shared::ReadJsonLinesStrict(file, values, error)) return false;
  if (values.size() != 1) {
    error = "invalid generation marker in " + file.string() + ": expected one JSON record";
    return false;
  }
  HistoryGenerationMarker parsed;
  if (!MarkerFromJson(values.front(), parsed, error)) {
    error += " in " + file.string();
    return false;
  }
  marker = std::move(parsed);
  return true;
}

std::int64_t ReadGeneration(const fs::path& archive_dir) {
  std::optional<HistoryGenerationMarker> marker;
  std::string error;
  if (!ReadMarker(archive_dir, marker, error)) throw std::runtime_error(error);
  return marker ? marker->generation : 0;
}

bool ReadLedgerEntries(const fs::path& ledger_path, std::vector<LedgerEntry>& out,
                       std::string& error) {
  std::vector<json> values;
  if (!shared::ReadJsonLinesStrict(ledger_path, values, error)) return false;

  std::vector<LedgerEntry> entries;
  for (std::size_t index = 0; index < values.size(); ++index) {
    try {
      std::optional<agent_runtime::Message> message = MessageFromJson(values[index]);
      if (!message) {
        error = "invalid canonical ledger record in " + ledger_path.string() + " on line " +
                std::to_string(index + 1);
        return false;
      }
      LedgerEntry entry;
      // A line written before ids existed is addressed by its position, which is
      // stable for a given ledger file.
      const std::string id = values[index].value("id", std::string());
      entry.id = id.empty() ? "m" + std::to_string(entries.size()) : id;
      entry.message = std::move(*message);
      entries.push_back(std::move(entry));
    } catch (const std::exception&) {
      error = "invalid canonical ledger record in " + ledger_path.string() + " on line " +
              std::to_string(index + 1);
      return false;
    }
  }
  out = std::move(entries);
  return true;
}

bool ReadArchive(const fs::path& archive_path, json& archive,
                 std::vector<agent_runtime::Message>& records, std::string& error) {
  std::vector<json> values;
  if (!shared::ReadJsonLinesStrict(archive_path, values, error)) return false;
  if (values.size() != 1 || !values.front().is_object()) {
    error = "invalid compaction archive in " + archive_path.string() +
            ": expected one JSON object";
    return false;
  }
  archive = std::move(values.front());
  std::int64_t generation = 0;
  std::int64_t successor_generation = 0;
  if (!archive.contains("schemaVersion") || !archive["schemaVersion"].is_number_integer() ||
      archive["schemaVersion"] != 1 || !archive.contains("generation") ||
      !JsonInt64(archive["generation"], generation) || generation < 0 ||
      !archive.contains("compactionId") || !archive["compactionId"].is_string() ||
      !IsSafeCompactionId(archive["compactionId"].get<std::string>()) ||
      !archive.contains("revision") || !archive["revision"].is_string() ||
      !IsRevision(archive["revision"].get<std::string>()) ||
      !archive.contains("successorGeneration") ||
      !JsonInt64(archive["successorGeneration"], successor_generation) ||
      successor_generation <= generation || successor_generation - generation != 1 ||
      !archive.contains("successorRevision") ||
      !archive["successorRevision"].is_string() ||
      !IsRevision(archive["successorRevision"].get<std::string>()) ||
      !archive.contains("records") || !archive["records"].is_array() ||
      !archive.contains("replacement") || !archive["replacement"].is_object()) {
    error = "invalid compaction archive record in " + archive_path.string();
    return false;
  }
  if (archive.contains("historyArtifact")) {
    HistoryGenerationMarker marker;
    if (!MarkerFromJson(archive["historyArtifact"], marker, error) ||
        marker.generation != generation) {
      error = "invalid generation marker in archive " + archive_path.string();
      return false;
    }
  }

  std::vector<agent_runtime::Message> parsed_records;
  parsed_records.reserve(archive["records"].size());
  for (std::size_t index = 0; index < archive["records"].size(); ++index) {
    try {
      std::optional<agent_runtime::Message> message = MessageFromJson(archive["records"][index]);
      if (!message) {
        error = "invalid canonical archive record in " + archive_path.string() +
                " at records[" + std::to_string(index) + "]";
        return false;
      }
      parsed_records.push_back(std::move(*message));
    } catch (const std::exception&) {
      error = "invalid canonical archive record in " + archive_path.string() +
              " at records[" + std::to_string(index) + "]";
      return false;
    }
  }
  records = std::move(parsed_records);
  return true;
}

// The archive files of a compaction directory, in name order: `<compaction id>.json`. The
// generation marker and the frozen request reports (`env-<id>.json`) are not archives.
std::vector<fs::path> ArchiveFiles(const fs::path& archive_dir) {
  std::vector<fs::path> files;
  std::error_code ec;
  if (!fs::is_directory(archive_dir, ec)) return files;
  for (const fs::directory_entry& entry : fs::directory_iterator(archive_dir, ec)) {
    const std::string name = entry.path().filename().string();
    if (entry.path().extension() != ".json" || name == "generation.json" ||
        name.rfind("env-", 0) == 0 || !entry.is_regular_file(ec)) {
      continue;
    }
    files.push_back(entry.path());
  }
  std::sort(files.begin(), files.end());
  return files;
}

}  // namespace

bool SessionStore::ReplaceLedger(const protocol::SessionMetadata& metadata,
                                 const std::vector<agent_runtime::Message>& messages,
                                 const std::vector<CompactionReplacement>& replacements,
                                 std::string& error) {
  const SessionPaths paths = PathsFor(metadata);
  const fs::path archive_dir = paths.dir / "compactions";
  std::error_code ec;
  fs::create_directories(archive_dir, ec);
  if (ec) {
    error = "cannot create the compaction archive: " + ec.message();
    return false;
  }
  if (replacements.empty()) {
    error = "a ledger replacement needs at least one compaction record";
    return false;
  }

  // The pre-images, archived before the active switch (planCompaction): archive i
  // holds the history of generation `base + i`, its successor is the next pre-image,
  // and the last successor is the ledger the replacement leaves behind.
  std::optional<HistoryGenerationMarker> marker;
  if (!ReadMarker(archive_dir, marker, error)) return false;
  const std::int64_t base = marker ? marker->generation : 0;
  const std::uint64_t remaining_generations =
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() - base);
  if (replacements.size() > remaining_generations) {
    error = "history generation exceeds the supported range";
    return false;
  }
  std::vector<std::string> ids;
  std::vector<std::string> revisions;
  for (const CompactionReplacement& replacement : replacements) {
    ids.push_back(SafeCompactionId(replacement.replacement_id));
    revisions.push_back(SemanticRevision(WithoutReminders(replacement.pre_image)));
  }
  std::vector<agent_runtime::Message> active = WithoutReminders(messages);
  const std::string active_revision = SemanticRevision(active);
  for (std::size_t i = 0; i < replacements.size(); ++i) {
    const CompactionReplacement& replacement = replacements[i];
    const std::vector<agent_runtime::Message> records = WithoutReminders(replacement.pre_image);
    const std::string successor_revision =
        i + 1 < replacements.size() ? revisions[i + 1] : active_revision;
    json records_json = json::array();
    for (const agent_runtime::Message& message : records) {
      records_json.push_back(MessageToJson(message));
    }
    json archive{{"schemaVersion", 1},
                 {"generation", base + static_cast<std::int64_t>(i)},
                 {"compactionId", ids[i]},
                 {"revision", revisions[i]},
                 {"successorGeneration", base + static_cast<std::int64_t>(i) + 1},
                 {"successorRevision", successor_revision},
                 {"records", records_json},
                 {"replacement",
                  {{"replacementId", replacement.replacement_id},
                   {"strategyVersion", replacement.strategy_version},
                   {"summary", replacement.summary},
                   {"compactedMessages", replacement.compacted_messages},
                   {"keptMessages", replacement.kept_messages},
                   {"firstKeptIndex", replacement.first_kept_index},
                   {"tokensBefore", replacement.tokens_before},
                   {"tokensAfter", replacement.tokens_after}}}};
    if (marker) archive["historyArtifact"] = MarkerToJson(*marker);
    if (!shared::WriteFileAtomic(archive_dir / (ids[i] + ".json"), archive.dump() + "\n",
                                 error)) {
      return false;
    }
    // The marker of the next generation chains to this archive.
    HistoryGenerationMarker next;
    next.generation = base + static_cast<std::int64_t>(i) + 1;
    next.produced_by = "llm_checkpoint";
    next.parent_generation = base + static_cast<std::int64_t>(i);
    next.parent_compaction_id = ids[i];
    next.parent_revision = revisions[i];
    marker = next;
  }
  if (!shared::WriteFileAtomic(archive_dir / "generation.json",
                               MarkerToJson(*marker).dump() + "\n", error)) {
    return false;
  }
  std::string content;
  // A replacement rewrites the history, so its records get their own ids.
  for (const agent_runtime::Message& message : active) {
    content += LedgerLine(message, "").dump() + "\n";
  }
  return shared::WriteFileAtomic(paths.ledger, content, error);
}

std::int64_t SessionStore::ActiveGeneration(const protocol::SessionMetadata& metadata) const {
  return ReadGeneration(PathsFor(metadata).dir / "compactions");
}

std::optional<HistoryGenerationMarker> SessionStore::ActiveMarker(
    const protocol::SessionMetadata& metadata) const {
  std::optional<HistoryGenerationMarker> marker;
  std::string error;
  if (!ReadMarker(PathsFor(metadata).dir / "compactions", marker, error)) {
    throw std::runtime_error(error);
  }
  return marker;
}

bool SessionStore::HasArchive(const protocol::SessionMetadata& metadata) const {
  return !ArchiveFiles(PathsFor(metadata).dir / "compactions").empty();
}

bool SessionStore::LoadArchives(const protocol::SessionMetadata& metadata,
                                std::vector<ArchivedCompaction>& out, std::string& error) const {
  out.clear();
  for (const fs::path& file : ArchiveFiles(PathsFor(metadata).dir / "compactions")) {
    json archive;
    ArchivedCompaction item;
    if (!ReadArchive(file, archive, item.records, error)) return false;
    item.compaction_id = archive["compactionId"].get<std::string>();
    item.generation = archive["generation"].get<std::int64_t>();
    out.push_back(std::move(item));
  }
  std::sort(out.begin(), out.end(), [](const ArchivedCompaction& a, const ArchivedCompaction& b) {
    return a.generation < b.generation;
  });
  return true;
}

bool SessionStore::VerifyLineage(const protocol::SessionMetadata& metadata,
                                 std::string& error) const {
  const SessionPaths paths = PathsFor(metadata);
  std::vector<LedgerEntry> ledger_entries;
  if (!ReadLedgerEntries(paths.ledger, ledger_entries, error)) return false;

  std::vector<agent_runtime::Message> ledger;
  ledger.reserve(ledger_entries.size());
  for (LedgerEntry& entry : ledger_entries) ledger.push_back(std::move(entry.message));

  const fs::path archive_dir = paths.dir / "compactions";
  std::optional<HistoryGenerationMarker> marker;
  if (!ReadMarker(archive_dir, marker, error)) return false;
  if (!marker) return true;
  std::string successor_revision = SemanticRevision(WithoutReminders(ledger));
  std::int64_t expected_generation = marker->generation;
  while (marker) {
    const HistoryGenerationMarker current = *marker;
    if (current.generation != expected_generation) {
      error = "generation marker does not match its chain position";
      return false;
    }
    const fs::path file = archive_dir / (current.parent_compaction_id + ".json");
    json archive;
    std::vector<agent_runtime::Message> records;
    if (!ReadArchive(file, archive, records, error)) return false;
    if (archive["generation"].get<std::int64_t>() != current.parent_generation ||
        archive["compactionId"].get<std::string>() != current.parent_compaction_id) {
      error = "archive " + current.parent_compaction_id + " does not match its parent pointer";
      return false;
    }
    const std::string revision = SemanticRevision(records);
    if (revision != current.parent_revision || archive["revision"].get<std::string>() != revision) {
      error = "archive " + current.parent_compaction_id + " revision does not verify";
      return false;
    }
    if (archive["successorRevision"].get<std::string>() != successor_revision) {
      error = "archive " + current.parent_compaction_id + " is not linked to its successor";
      return false;
    }
    successor_revision = revision;
    expected_generation = current.parent_generation;
    if (current.parent_generation == 0) break;
    // The archive's own marker names the generation before it.
    if (!archive.contains("historyArtifact")) {
      error = "archive " + current.parent_compaction_id + " has no generation marker";
      return false;
    }
    HistoryGenerationMarker parent_marker;
    if (!MarkerFromJson(archive["historyArtifact"], parent_marker, error)) {
      error += " in archive " + current.parent_compaction_id;
      return false;
    }
    marker = std::move(parent_marker);
  }
  return true;
}

std::vector<agent_runtime::Message> SessionStore::LoadLedger(
    const protocol::SessionMetadata& metadata, std::string& error) {
  std::vector<agent_runtime::Message> messages;
  for (LedgerEntry& entry : LoadLedgerEntries(metadata, error)) {
    messages.push_back(std::move(entry.message));
  }
  return messages;
}

std::vector<LedgerEntry> SessionStore::LoadLedgerEntries(
    const protocol::SessionMetadata& metadata, std::string& error) {
  const SessionPaths paths = PathsFor(metadata);
  std::vector<LedgerEntry> entries;
  if (!ReadLedgerEntries(paths.ledger, entries, error)) return {};
  return entries;
}

bool SessionStore::AppendDisplay(const protocol::SessionMetadata& metadata,
                                 const std::string& role, const std::string& text,
                                 std::string& error) {
  const SessionPaths paths = PathsFor(metadata);
  return shared::AppendJsonLine(
      paths.display,
      json{{"type", "message"},
           {"role", role},
           {"text", text},
           {"timestampMs", agent_runtime::NowMillis()}},
      error);
}

bool SessionStore::AppendUsage(const protocol::SessionMetadata& metadata,
                               const TurnUsageRecord& record, std::string& error) {
  const SessionPaths paths = PathsFor(metadata);
  json value = UsageToJson(record.usage);
  value["turnId"] = record.turn_id;
  value["sessionId"] = metadata.session_id;
  value["role"] = record.role;
  value["model"] = record.model;
  value["timestampMs"] = agent_runtime::NowMillis();
  return shared::AppendJsonLine(paths.usage, value, error);
}

bool SessionStore::LoadUsage(const protocol::SessionMetadata& metadata,
                             std::vector<TurnUsageRecord>& out, std::string& error) const {
  out.clear();
  std::vector<json> lines;
  if (!shared::ReadJsonLinesStrict(PathsFor(metadata).usage, lines, error)) return false;
  for (const json& line : lines) {
    if (!line.is_object()) continue;
    TurnUsageRecord record;
    record.turn_id = line.value("turnId", std::string());
    record.role = line.value("role", std::string());
    record.model = line.value("model", std::string());
    record.usage = UsageFromJson(line);
    out.push_back(std::move(record));
  }
  return true;
}

}  // namespace mcode::app
