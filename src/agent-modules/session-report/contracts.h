#pragma once

// Session LLM-call report contract. Mirrors
// packages/agent-modules/session-report/src/contracts.ts: the secret-free,
// non-message portion of an agent call is projected at the Session root.

#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace mcode::agent_modules::session_report {

struct ToolEnvelope {
  std::string name;
  std::string description;
  nlohmann::json parameters;
};

struct LlmCallEnvelope {
  std::string system_prompt;
  std::vector<ToolEnvelope> tools;
  std::string model;
  std::string provider;
  std::string api;
  std::string thinking_level;
  std::int64_t max_tokens = 0;             // 0 omits the field
  std::int64_t host_max_output_tokens = 0; // 0 omits the field
  nlohmann::json output_schema;            // null omits the field
};

// Canonical JSON: object keys sorted, two-space indent, trailing newline.
std::string SerializeCanonicalJson(const nlohmann::json& value);

nlohmann::json ToJson(const LlmCallEnvelope& envelope);

// sha256 hex of the canonical serialization.
std::string Fingerprint(const std::string& canonical_json);

}  // namespace mcode::agent_modules::session_report
