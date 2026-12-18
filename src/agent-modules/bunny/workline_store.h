#pragma once

// Bunny work lines ("spaces"), stored as files. Mirrors BunnyWorklineService of
// packages/local-runtime-v2/src/service/bunny/orchestration/workline.service.ts, which keeps the
// spaces in SQLite; here:
//   <root>/index.json          {"version":1,"spaces":[{"id","name"}, ...]}, creation order, atomic
//   <root>/<id>/context.md     <goal>, <revision> and <summary> of one space, atomic
// The goal is kept in context.md only; the revision counts the writes of the summary, and a
// write carries the revision it is based on, so a stale write is refused (REVISION_CONFLICT).
// Every operation holds one process-wide mutex.

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "shared/error.h"

namespace mcode::agent_modules::bunny {

struct WorklineSummary {
  std::string id;
  std::string name;
};

struct WorklineContext {
  std::string goal;
  std::string summary;
  std::int64_t revision = 0;
};

class WorklineStore {
 public:
  // `root` is the spaces directory (for example <dataDir>/bunny/spaces); it is created on the
  // first Create. Construction does no I/O.
  explicit WorklineStore(std::filesystem::path root);

  // Creates <root>/<id>/context.md with revision 0 and an empty summary, then appends the space
  // to index.json. If the index cannot be written the new directory is removed again.
  bool Create(const std::string& name, const std::string& goal, std::string& out_id,
              shared::Error& error);

  bool ReadContext(const std::string& id, WorklineContext& out, shared::Error& error) const;

  // Replaces the summary only when `expected_revision` is the current revision; the revision then
  // grows by one and is returned in `out_revision`. On REVISION_CONFLICT nothing is written.
  bool WriteContext(const std::string& id, std::int64_t expected_revision,
                    const std::string& summary, std::int64_t& out_revision,
                    shared::Error& error);

  // Every space in creation order.
  bool List(std::vector<WorklineSummary>& out, shared::Error& error) const;

  const std::filesystem::path& root() const { return root_; }

 private:
  std::filesystem::path root_;
};

}  // namespace mcode::agent_modules::bunny
