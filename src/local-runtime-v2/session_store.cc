#include "local-runtime-v2/session_store.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <system_error>

#include <openssl/sha.h>

#include "shared/jsonl.h"
#include "shared/strings.h"
#include "shared/uuid.h"

namespace mcode::app {
namespace fs = std::filesystem;
namespace {

using json = nlohmann::json;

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
    return {{"type", "thinking"}, {"thinking", thinking->thinking}};
  }
  const auto& call = std::get<agent_runtime::ToolCallBlock>(block);
  return {{"type", "toolCall"}, {"id", call.id}, {"name", call.name}, {"arguments", call.arguments}};
}

std::optional<agent_runtime::ContentBlock> ContentFromJson(const json& value) {
  const std::string type = value.value("type", std::string());
  if (type == "text") return agent_runtime::TextBlock{value.value("text", std::string())};
  if (type == "thinking") {
    return agent_runtime::ThinkingBlock{value.value("thinking", std::string())};
  }
  if (type == "toolCall") {
    agent_runtime::ToolCallBlock call;
    call.id = value.value("id", std::string());
    call.name = value.value("name", std::string());
    if (value.contains("arguments") && value["arguments"].is_object()) {
      call.arguments = value["arguments"];
    }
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
  if (!value.is_object()) return std::nullopt;
  const std::string role = value.value("role", std::string());
  if (role == "user") {
    agent_runtime::UserMessage user;
    user.text = value.value("text", std::string());
    user.timestamp_ms = value.value("timestamp", std::int64_t{0});
    return user;
  }
  if (role == "assistant") {
    agent_runtime::AssistantMessage assistant;
    if (value.contains("content") && value["content"].is_array()) {
      for (const json& item : value["content"]) {
        if (auto block = ContentFromJson(item)) assistant.content.push_back(*block);
      }
    }
    assistant.api = value.value("api", std::string());
    assistant.model = value.value("model", std::string());
    assistant.usage = UsageFromJson(value.value("usage", json::object()));
    assistant.stop_reason =
        agent_runtime::StopReasonFromString(value.value("stopReason", std::string("stop")));
    if (value.contains("errorMessage") && value["errorMessage"].is_string()) {
      assistant.error_message = value["errorMessage"].get<std::string>();
    }
    assistant.timestamp_ms = value.value("timestamp", std::int64_t{0});
    return assistant;
  }
  if (role == "toolResult") {
    agent_runtime::ToolResultMessage result;
    result.tool_call_id = value.value("toolCallId", std::string());
    result.tool_name = value.value("toolName", std::string());
    result.text = value.value("text", std::string());
    result.is_error = value.value("isError", false);
    result.timestamp_ms = value.value("timestamp", std::int64_t{0});
    return result;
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

std::optional<HistoryGenerationMarker> MarkerFromJson(const json& value) {
  if (!value.is_object() || !value.contains("parentSnapshot")) return std::nullopt;
  const json& parent = value["parentSnapshot"];
  HistoryGenerationMarker marker;
  marker.generation = value.value("generation", std::int64_t{0});
  marker.produced_by = value.value("producedBy", std::string("llm_checkpoint"));
  marker.parent_generation = parent.value("generation", std::int64_t{0});
  marker.parent_compaction_id = parent.value("compactionId", std::string());
  marker.parent_revision = parent.value("revision", std::string());
  return marker;
}

// The marker file of the active history; generation 0 has none.
std::optional<HistoryGenerationMarker> ReadMarker(const fs::path& archive_dir) {
  std::error_code ec;
  const fs::path file = archive_dir / "generation.json";
  if (!fs::exists(file, ec)) return std::nullopt;
  std::string error;
  const std::vector<json> values = shared::ReadJsonLines(file, error);
  if (values.empty()) return std::nullopt;
  return MarkerFromJson(values.front());
}

std::int64_t ReadGeneration(const fs::path& archive_dir) {
  const std::optional<HistoryGenerationMarker> marker = ReadMarker(archive_dir);
  return marker ? marker->generation : 0;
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
  std::optional<HistoryGenerationMarker> marker = ReadMarker(archive_dir);
  const std::int64_t base = marker ? marker->generation : 0;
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
  return ReadMarker(PathsFor(metadata).dir / "compactions");
}

bool SessionStore::VerifyLineage(const protocol::SessionMetadata& metadata,
                                 std::string& error) const {
  const SessionPaths paths = PathsFor(metadata);
  const fs::path archive_dir = paths.dir / "compactions";
  std::optional<HistoryGenerationMarker> marker = ReadMarker(archive_dir);
  if (!marker) return true;
  std::vector<agent_runtime::Message> ledger;
  for (const json& value : shared::ReadJsonLines(paths.ledger, error)) {
    if (auto message = MessageFromJson(value)) ledger.push_back(std::move(*message));
  }
  std::string successor_revision = SemanticRevision(WithoutReminders(ledger));
  std::int64_t expected_generation = marker->generation;
  while (marker) {
    const HistoryGenerationMarker current = *marker;
    if (current.generation != expected_generation) {
      error = "generation marker does not match its chain position";
      return false;
    }
    const fs::path file = archive_dir / (current.parent_compaction_id + ".json");
    std::string read_error;
    std::vector<json> values = shared::ReadJsonLines(file, read_error);
    if (values.empty() || !read_error.empty()) {
      error = "archive " + current.parent_compaction_id + " is missing or unreadable";
      return false;
    }
    const json& archive = values.front();
    if (archive.value("generation", std::int64_t{-1}) != current.parent_generation ||
        archive.value("compactionId", std::string()) != current.parent_compaction_id) {
      error = "archive " + current.parent_compaction_id + " does not match its parent pointer";
      return false;
    }
    std::vector<agent_runtime::Message> records;
    for (const json& record : archive.value("records", json::array())) {
      if (auto message = MessageFromJson(record)) records.push_back(std::move(*message));
    }
    const std::string revision = SemanticRevision(records);
    if (revision != current.parent_revision || archive.value("revision", std::string()) != revision) {
      error = "archive " + current.parent_compaction_id + " revision does not verify";
      return false;
    }
    if (archive.value("successorRevision", std::string()) != successor_revision) {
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
    marker = MarkerFromJson(archive["historyArtifact"]);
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
  for (const json& value : shared::ReadJsonLines(paths.ledger, error)) {
    std::optional<agent_runtime::Message> message = MessageFromJson(value);
    if (!message) continue;
    LedgerEntry entry;
    // A line written before ids existed is addressed by its position, which is
    // stable for a given ledger file.
    const std::string id = value.value("id", std::string());
    entry.id = id.empty() ? "m" + std::to_string(entries.size()) : id;
    entry.message = std::move(*message);
    entries.push_back(std::move(entry));
  }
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

}  // namespace mcode::app
