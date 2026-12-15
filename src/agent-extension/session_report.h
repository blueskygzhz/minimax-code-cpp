#pragma once

// `sessionReportExtension`: captures the non-message environment of each
// prepared LLM call. Mirrors packages/agent-extension/src/session-report.ts.

#include <functional>
#include <string>

#include "agent-extension/api.h"
#include "agent-modules/session-report/llm_call_report_store.h"

namespace mcode::agent_extension {

struct SessionReportExtensionOptions {
  agent_modules::session_report::LlmCallReportStore* reports = nullptr;
  std::function<void(const std::string& session_id, const std::string& message)> report_failure;
  std::string id = "session-report";
  std::string description =
      "Capture the non-message environment of prepared agent LLM calls.";
};

AgentExtension SessionReportExtension(SessionReportExtensionOptions options);

}  // namespace mcode::agent_extension
