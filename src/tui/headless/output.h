#pragma once

// Output encoders for `mcode exec`: the ExecResult of the json format, the
// stream-json event projection and the text rendering.

#include <string>

#include <nlohmann/json.hpp>

#include "local-runtime-v2/turn_service.h"
#include "protocol/local.h"

namespace mcode::tui {

enum class OutputFormat { kText, kJson, kStreamJson };

bool ParseOutputFormat(const std::string& text, OutputFormat& out);
const char* OutputFormatName(OutputFormat format);

struct ExecResult {
  int schema_version = 1;
  std::string type = "exec.result";
  protocol::RunIds ids;
  protocol::ExecStatus status = protocol::ExecStatus::kFailed;
  nlohmann::json output;  // null when the run failed
  shared::Error error;
  std::string requested_model;
  std::string model;
  agent_runtime::Usage usage;
  std::string usage_source = "completed_responses";
  std::int64_t duration_ms = 0;
  bool resumed = false;
};

ExecResult MakeExecResult(const app::RunOutcome& outcome);

nlohmann::json ExecResultToJson(const ExecResult& result);

// Validates the final answer against a JSON Schema subset (type, required,
// properties, items, enum, additionalProperties). `ok` is false when the
// answer is empty, not JSON, or does not match.
struct SchemaValidation {
  bool ok = true;
  nlohmann::json value;
  std::string message;
};

bool ValidateAgainstSchema(const nlohmann::json& value, const nlohmann::json& schema,
                           const std::string& path, std::string& error);

std::string RenderTextAnswer(const ExecResult& result);

}  // namespace mcode::tui
