#include "agent-extension/session_report.h"

#include <exception>

namespace mcode::agent_extension {
namespace session_report = mcode::agent_modules::session_report;

AgentExtension SessionReportExtension(SessionReportExtensionOptions options) {
  auto* reports = options.reports;
  auto report_failure = std::move(options.report_failure);

  return AgentExtension{
      options.id,
      options.description,
      [reports, report_failure](ExtensionApi& api) {
        api.OnLlmCallPrepared([reports, report_failure](const LlmCallPrepared& input) {
          // Neither evidence IO nor its diagnostics may interrupt a provider call.
          const auto report = [&report_failure, &input](const std::string& message) {
            if (!report_failure) return;
            try {
              report_failure(input.turn.session_id,
                             std::string("session_llm_call_evidence_failed:") + message);
            } catch (...) {
            }
          };
          try {
            if (reports == nullptr) return;
            session_report::LlmCallEnvelope envelope;
            envelope.system_prompt = input.system_prompt;
            envelope.model = input.model_id;
            envelope.provider = input.provider_id;
            envelope.api = input.api;
            envelope.thinking_level = input.thinking_level;
            envelope.max_tokens = input.max_tokens;
            envelope.host_max_output_tokens = input.host_max_output_tokens;
            for (const agent_runtime::ToolSpec& spec : input.tools) {
              envelope.tools.push_back(
                  session_report::ToolEnvelope{spec.name, spec.description, spec.parameters});
            }
            std::string error;
            if (!reports->WriteCurrent(envelope, error)) {
              report(error.empty() ? "write_current_failed" : error);
            }
          } catch (const std::exception& error) {
            report(error.what());
          } catch (...) {
            report("unknown_error");
          }
        });
      }};
}

}  // namespace mcode::agent_extension
