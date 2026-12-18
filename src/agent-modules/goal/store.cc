#include "agent-modules/goal/store.h"

#include <fstream>
#include <mutex>
#include <system_error>

#include <nlohmann/json.hpp>

#include "agent-runtime/types.h"
#include "shared/uuid.h"

namespace mcode::agent_modules::goal {
namespace fs = std::filesystem;

namespace {

// Every Store of the process reads and rewrites the same goals.json (the ACP server and the Turn
// service each hold one), so each public operation holds this lock for its read-modify-write.
std::mutex& FileMutex() {
  static std::mutex mutex;
  return mutex;
}

nlohmann::json ToJson(const Goal& goal) {
  return nlohmann::json{{"goalId", goal.goal_id},
                        {"sessionId", goal.session_id},
                        {"objective", goal.objective},
                        {"status", StatusName(goal.status)},
                        {"statusReason", goal.status_reason},
                        {"tokenBudget", goal.token_budget},
                        {"tokensUsed", goal.tokens_used},
                        {"verification", goal.verification},
                        {"createdAt", goal.created_at},
                        {"updatedAt", goal.updated_at},
                        {"decisionEpoch", goal.decision_epoch}};
}

Goal FromJson(const std::string& session_id, const nlohmann::json& value) {
  Goal goal;
  goal.goal_id = value.value("goalId", std::string());
  goal.session_id = value.value("sessionId", session_id);
  goal.objective = value.value("objective", std::string());
  ParseStatus(value.value("status", std::string("active")), goal.status);
  goal.status_reason = value.value("statusReason", std::string());
  goal.token_budget = value.value("tokenBudget", std::int64_t{0});
  goal.tokens_used = value.value("tokensUsed", std::int64_t{0});
  goal.verification = value.value("verification", std::string("none"));
  goal.created_at = value.value("createdAt", std::int64_t{0});
  goal.updated_at = value.value("updatedAt", std::int64_t{0});
  goal.decision_epoch = value.value("decisionEpoch", std::int64_t{0});
  return goal;
}

}  // namespace

std::string NewGoalId() { return "goal_" + shared::NewUuid(); }

Store::Store(fs::path file) : file_(std::move(file)) {}

bool Store::Load(std::map<std::string, Goal>& out, std::string& error) const {
  out.clear();
  std::error_code ec;
  if (!fs::exists(file_, ec)) return true;
  std::ifstream in(file_, std::ios::binary);
  if (!in) {
    error = "cannot read " + file_.string();
    return false;
  }
  nlohmann::json document = nlohmann::json::parse(in, nullptr, false);
  if (document.is_discarded() || !document.is_object()) {
    error = file_.string() + ": expected a JSON object of session goals";
    return false;
  }
  for (auto it = document.begin(); it != document.end(); ++it) {
    if (it.value().is_object()) out[it.key()] = FromJson(it.key(), it.value());
  }
  return true;
}

bool Store::Save(const std::map<std::string, Goal>& goals, std::string& error) const {
  std::error_code ec;
  fs::create_directories(file_.parent_path(), ec);
  nlohmann::json document = nlohmann::json::object();
  for (const auto& [session_id, goal] : goals) document[session_id] = ToJson(goal);
  const fs::path temp = file_.parent_path() / (file_.filename().string() + ".tmp");
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
      error = "cannot write " + temp.string();
      return false;
    }
    out << document.dump(2) << "\n";
  }
  fs::rename(temp, file_, ec);
  if (ec) {
    error = "cannot replace " + file_.string() + ": " + ec.message();
    return false;
  }
  return true;
}

bool Store::Get(const std::string& session_id, Goal& out, std::string& error) const {
  std::lock_guard<std::mutex> lock(FileMutex());
  std::map<std::string, Goal> goals;
  if (!Load(goals, error)) return false;
  auto it = goals.find(session_id);
  if (it == goals.end()) return false;
  out = it->second;
  return true;
}

bool Store::Put(const Goal& goal, std::string& error) {
  std::lock_guard<std::mutex> lock(FileMutex());
  std::map<std::string, Goal> goals;
  if (!Load(goals, error)) return false;
  goals[goal.session_id] = goal;
  return Save(goals, error);
}

bool Store::Create(const std::string& session_id, const std::string& objective,
                   std::int64_t token_budget, Goal& out, std::string& error_code,
                   std::string& error) {
  std::lock_guard<std::mutex> lock(FileMutex());
  std::map<std::string, Goal> goals;
  if (!Load(goals, error)) return false;
  auto it = goals.find(session_id);
  if (it != goals.end() && !IsTerminal(it->second.status)) {
    error_code = "GOAL_UNFINISHED";
    error = std::string("the session already has a goal in status ") +
            StatusName(it->second.status);
    return false;
  }
  const std::int64_t now = agent_runtime::NowMillis();
  Goal goal;
  goal.goal_id = NewGoalId();
  goal.session_id = session_id;
  goal.objective = objective;
  goal.token_budget = token_budget > 0 ? token_budget : 0;
  goal.created_at = now;
  goal.updated_at = now;
  goal.decision_epoch = now;
  goals[session_id] = goal;
  if (!Save(goals, error)) return false;
  out = goal;
  return true;
}

bool Store::Apply(const std::string& session_id, Action action, std::int64_t token_delta,
                  Goal& out, std::string& error_code, std::string& error) {
  std::lock_guard<std::mutex> lock(FileMutex());
  std::map<std::string, Goal> goals;
  if (!Load(goals, error)) return false;
  auto it = goals.find(session_id);
  if (it == goals.end()) {
    error_code = "GOAL_NOT_FOUND";
    error = "the session has no goal";
    return false;
  }
  if (!goal::Apply(it->second, action, token_delta, error_code, error)) return false;
  if (!Save(goals, error)) return false;
  out = it->second;
  return true;
}

bool Store::Clear(const std::string& session_id, std::string& error) {
  std::lock_guard<std::mutex> lock(FileMutex());
  std::map<std::string, Goal> goals;
  if (!Load(goals, error)) return false;
  goals.erase(session_id);
  return Save(goals, error);
}

}  // namespace mcode::agent_modules::goal
