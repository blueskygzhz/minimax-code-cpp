#pragma once

// Public types of the `mcode exec --output-format stream-json` contract
// (schemaVersion 1). Mirrors packages/code-sdk/src/types.ts.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace mcode::sdk {

enum class PermissionPolicy { kSmart, kFull, kOff };
enum class ContextMode { kStandard, kLightweight };
enum class PromptMode { kTui, kCoding, kWork };

// `nullopt` inherits the host environment; a present map replaces it, including when empty.
using EnvironmentMap = std::map<std::string, std::string>;
using Environment = std::optional<EnvironmentMap>;

const char* PolicyName(PermissionPolicy policy);
const char* ContextModeName(ContextMode mode);
const char* PromptModeName(PromptMode mode);

struct Usage {
  std::int64_t input_tokens = 0;
  std::int64_t output_tokens = 0;
  std::int64_t total_tokens = 0;
  std::int64_t reasoning_tokens = 0;
  std::int64_t cache_read_tokens = 0;
  std::int64_t cache_write_tokens = 0;
};

struct ModelIdentity {
  std::string provider_id;
  std::string model_id;
  std::string variant;
};

// One merged Thread item (`item.*` events with the same id).
struct ThreadItem {
  enum class Kind { kAgentMessage, kReasoning, kToolCall };
  Kind kind = Kind::kAgentMessage;
  std::string id;
  std::string text;          // agent_message / reasoning
  nlohmann::json tool_call;  // tool_call raw snapshot
  bool incomplete = false;
};

// `exec.completed.result`.
struct ExecResult {
  int schema_version = 1;
  std::string run_id;
  std::string session_id;
  std::string turn_id;
  std::string status;  // succeeded | failed | timeout | cancelled | limit_exceeded
  nlohmann::json output;
  std::string error_category;
  std::string error_code;
  std::string error_message;
  bool error_retryable = false;
  bool has_error = false;
  std::optional<ModelIdentity> requested_model;  // the model asked for by --model / Session
  std::optional<ModelIdentity> model;            // the model that served the Turn
  std::optional<Usage> usage;
  // completed_responses | analytics_fallback | unavailable
  std::optional<std::string> usage_source;
  std::optional<bool> usage_incomplete;
  std::int64_t duration_ms = 0;
};

struct Turn {
  std::string status;
  std::string final_response;
  std::vector<ThreadItem> items;
  std::optional<Usage> usage;
  std::optional<ModelIdentity> model;
  std::string session_id;
  std::string turn_id;
  std::int64_t duration_ms = 0;
  ExecResult result;
};

struct ThreadOptions {
  std::string cwd;
  std::string model;      // provider/model
  std::string effort;
  std::optional<PermissionPolicy> permission;
  std::optional<ContextMode> mode;
  std::optional<PromptMode> prompt_mode;
  std::string system_prompt;
  std::string append_system_prompt;
};

struct RunOptions {
  std::vector<std::string> files;
  std::int64_t timeout_ms = 0;  // 0 leaves the CLI default
  int max_steps = 0;            // 0 leaves the CLI default
};

}  // namespace mcode::sdk
