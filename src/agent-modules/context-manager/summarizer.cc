#include "agent-modules/context-manager/summarizer.h"


namespace mcode::agent_modules::context_manager {
CheckpointGeneration GenerateCheckpoint(agent_runtime::Provider& provider,
                                        const agent_runtime::ModelConfig& model,
                                        const std::vector<agent_runtime::Message>& history,
                                        std::int64_t max_output_tokens) {
  agent_runtime::ModelConfig request_model = model;
  request_model.max_tokens = max_output_tokens;
  const agent_runtime::Context request = BuildCheckpointRequest(history);

  // An error is retried once; the second error is returned to the caller, which
  // decides whether it is a size rejection (the next candidate) or a failure.
  agent_runtime::AssistantMessage response;
  for (int attempt = 0; attempt < 2; ++attempt) {
    response = provider.Stream(request_model, request, agent_runtime::StreamCallbacks{});
    if (response.stop_reason != agent_runtime::StopReason::kError) break;
  }

  CheckpointGeneration generation;
  generation.stop_reason = response.stop_reason;
  generation.output_tokens = response.usage.output;
  generation.error_message = response.error_message;
  for (const agent_runtime::ContentBlock& block : response.content) {
    if (const auto* piece = std::get_if<agent_runtime::TextBlock>(&block)) {
      generation.text += piece->text;  // joined without separators, as the reference does
    } else if (std::holds_alternative<agent_runtime::ToolCallBlock>(block)) {
      generation.has_tool_call = true;
    }
  }
  return generation;
}

SummaryGenerator MakeModelSummaryGenerator(agent_runtime::Provider& provider,
                                           const agent_runtime::ModelConfig& model) {
  return [&provider, model](const std::vector<agent_runtime::Message>& history,
                            std::int64_t max_output_tokens) {
    return GenerateCheckpoint(provider, model, history, max_output_tokens);
  };
}

}  // namespace mcode::agent_modules::context_manager
