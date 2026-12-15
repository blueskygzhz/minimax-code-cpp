#pragma once

// Anthropic-compatible Messages API (POST {base_url}/v1/messages, SSE).

#include <memory>

#include "agent-runtime/http.h"
#include "agent-runtime/provider.h"
#include "agent-runtime/types.h"

namespace mcode::agent_runtime {

HttpRequest BuildAnthropicMessagesRequest(const ModelConfig& model, const Context& context);

nlohmann::json BuildAnthropicMessagesBody(const ModelConfig& model, const Context& context);

std::unique_ptr<StreamEventSink> MakeAnthropicMessagesSink(const ModelConfig& model,
                                                          const StreamCallbacks& callbacks);

}  // namespace mcode::agent_runtime
