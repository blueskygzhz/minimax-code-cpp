#pragma once

// OpenAI-compatible Chat Completions (POST {base_url}/chat/completions, SSE).

#include <memory>

#include "agent-runtime/http.h"
#include "agent-runtime/provider.h"
#include "agent-runtime/types.h"

namespace mcode::agent_runtime {

HttpRequest BuildOpenAICompletionsRequest(const ModelConfig& model, const Context& context);

nlohmann::json BuildOpenAICompletionsBody(const ModelConfig& model, const Context& context);

std::unique_ptr<StreamEventSink> MakeOpenAICompletionsSink(const ModelConfig& model,
                                                          const StreamCallbacks& callbacks);

}  // namespace mcode::agent_runtime
