#include "agent-modules/session-report/llm_call_report_store.h"

#include <fstream>
#include <sstream>
#include <system_error>

namespace mcode::agent_modules::session_report {
namespace fs = std::filesystem;

namespace {

constexpr const char* kCurrentFileName = "llm-call.json";

bool ReadFile(const fs::path& path, std::string& out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::ostringstream buffer;
  buffer << in.rdbuf();
  out = buffer.str();
  return true;
}

bool WriteAtomic(const fs::path& path, const std::string& content, std::string& error) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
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
    : session_dir_(std::move(session_dir)),
      snapshots_dir_(std::move(snapshots_dir)),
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
  std::string content;
  if (!ReadFile(current_file_, content)) return true;  // nothing to freeze
  std::error_code ec;
  if (!fs::is_directory(snapshots_dir_, ec)) return true;

  // Snapshots are `g<12 digits>--<name>.jsonl`; the compaction id selects one.
  fs::path snapshot;
  for (const fs::directory_entry& entry : fs::directory_iterator(snapshots_dir_, ec)) {
    if (ec) break;
    const std::string name = entry.path().filename().string();
    if (name.find(compaction_id) != std::string::npos && entry.path().extension() == ".jsonl") {
      snapshot = entry.path();
      break;
    }
  }
  if (snapshot.empty()) return true;
  const fs::path frozen =
      snapshots_dir_ / ("env-" + snapshot.stem().string() + ".json");
  std::string existing;
  if (ReadFile(frozen, existing) && existing != content) {
    error = "the frozen envelope conflicts with an existing compaction report.";
    return false;
  }
  return WriteAtomic(frozen, content, error);
}

}  // namespace mcode::agent_modules::session_report
