#include "tui/headless/output.h"

#include "shared/strings.h"

namespace mcode::tui {

bool ParseOutputFormat(const std::string& text, OutputFormat& out) {
  if (text == "text") {
    out = OutputFormat::kText;
    return true;
  }
  if (text == "json") {
    out = OutputFormat::kJson;
    return true;
  }
  if (text == "stream-json") {
    out = OutputFormat::kStreamJson;
    return true;
  }
  return false;
}

const char* OutputFormatName(OutputFormat format) {
  switch (format) {
    case OutputFormat::kText:
      return "text";
    case OutputFormat::kJson:
      return "json";
    case OutputFormat::kStreamJson:
      return "stream-json";
  }
  return "text";
}

ExecResult MakeExecResult(const app::RunOutcome& outcome) {
  ExecResult result;
  result.ids = outcome.ids;
  // An early failure still knows the Session it was writing to.
  if (result.ids.session_id.empty() && !outcome.session.session_id.empty()) {
    result.ids.session_id = outcome.session.session_id;
  }
  result.status = outcome.status;
  result.error = outcome.error;
  result.requested_model = outcome.model_reference;
  result.model = outcome.model_reference;
  result.usage = outcome.usage;
  result.duration_ms = outcome.duration_ms;
  result.resumed = outcome.resumed;
  if (outcome.status == protocol::ExecStatus::kSucceeded) {
    result.output = outcome.answer;
  }
  return result;
}

nlohmann::json ExecResultToJson(const ExecResult& result) {
  nlohmann::json usage = {{"inputTokens", result.usage.input},
                          {"outputTokens", result.usage.output},
                          {"cacheReadTokens", result.usage.cache_read},
                          {"cacheWriteTokens", result.usage.cache_write},
                          {"totalTokens", result.usage.total_tokens}};
  if (result.usage.reasoning > 0) usage["reasoningTokens"] = result.usage.reasoning;

  nlohmann::json model = {{"providerId", shared::Split(result.model, '/').front()}};
  const std::vector<std::string> parts = shared::Split(result.model, '/');
  if (parts.size() == 2) {
    model["providerId"] = parts[0];
    std::string model_id = parts[1];
    const std::size_t hash = model_id.rfind('#');
    if (hash != std::string::npos) {
      model["variant"] = model_id.substr(hash + 1);
      model_id = model_id.substr(0, hash);
    }
    model["modelId"] = model_id;
  } else {
    model["modelId"] = result.model;
  }

  nlohmann::json value = {{"schemaVersion", result.schema_version},
                          {"type", "exec.result"},
                          {"runId", result.ids.run_id},
                          {"sessionId", result.ids.session_id},
                          {"turnId", result.ids.turn_id},
                          {"status", protocol::ExecStatusName(result.status)},
                          {"requestedModel", model},
                          {"model", model},
                          {"usage", usage},
                          {"usageSource", result.usage_source},
                          {"durationMs", result.duration_ms}};
  if (result.status == protocol::ExecStatus::kSucceeded) {
    value["output"] = result.output;
  } else if (!result.error.empty()) {
    value["error"] = {{"category", shared::ErrorCategoryName(result.error.category)},
                      {"code", result.error.code},
                      {"message", result.error.message},
                      {"retryable", result.error.retryable}};
  }
  return value;
}

namespace {

bool ValidateType(const nlohmann::json& value, const std::string& type) {
  if (type == "string") return value.is_string();
  if (type == "number") return value.is_number();
  if (type == "integer") return value.is_number_integer();
  if (type == "boolean") return value.is_boolean();
  if (type == "object") return value.is_object();
  if (type == "array") return value.is_array();
  if (type == "null") return value.is_null();
  return false;
}

}  // namespace

bool ValidateAgainstSchema(const nlohmann::json& value, const nlohmann::json& schema,
                           const std::string& path, std::string& error) {
  if (!schema.is_object()) return true;
  if (schema.contains("type")) {
    const nlohmann::json& type = schema["type"];
    bool matched = false;
    if (type.is_string()) {
      matched = ValidateType(value, type.get<std::string>());
    } else if (type.is_array()) {
      for (const auto& entry : type) {
        if (entry.is_string() && ValidateType(value, entry.get<std::string>())) {
          matched = true;
          break;
        }
      }
    }
    if (!matched) {
      error = path + ": expected type " + type.dump();
      return false;
    }
  }
  if (schema.contains("enum") && schema["enum"].is_array()) {
    bool found = false;
    for (const auto& entry : schema["enum"]) {
      if (entry == value) {
        found = true;
        break;
      }
    }
    if (!found) {
      error = path + ": value is not one of the allowed enum values";
      return false;
    }
  }
  if (value.is_object()) {
    if (schema.contains("required") && schema["required"].is_array()) {
      for (const auto& key : schema["required"]) {
        if (!key.is_string() || !value.contains(key.get<std::string>())) {
          error = path + ": missing required property \"" + key.dump() + "\"";
          return false;
        }
      }
    }
    if (schema.contains("properties") && schema["properties"].is_object()) {
      const nlohmann::json& properties = schema["properties"];
      for (auto it = properties.begin(); it != properties.end(); ++it) {
        if (!value.contains(it.key())) continue;
        if (!ValidateAgainstSchema(value[it.key()], it.value(), path + "." + it.key(), error)) {
          return false;
        }
      }
      if (schema.value("additionalProperties", true) == false) {
        for (auto it = value.begin(); it != value.end(); ++it) {
          if (!properties.contains(it.key())) {
            error = path + ": unexpected property \"" + it.key() + "\"";
            return false;
          }
        }
      }
    }
  }
  if (value.is_array() && schema.contains("items")) {
    for (std::size_t i = 0; i < value.size(); ++i) {
      if (!ValidateAgainstSchema(value[i], schema["items"],
                                 path + "[" + std::to_string(i) + "]", error)) {
        return false;
      }
    }
  }
  return true;
}

std::string RenderTextAnswer(const ExecResult& result) {
  if (result.status != protocol::ExecStatus::kSucceeded) return "";
  if (result.output.is_string()) return result.output.get<std::string>();
  if (result.output.is_null()) return "";
  return result.output.dump();
}

}  // namespace mcode::tui
