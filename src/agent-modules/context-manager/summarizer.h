#pragma once

// The model call of the checkpoint (reference default compaction path): the
// checkpoint protocol as the system prompt, the history as messages, the host
// control message last, no tools. See checkpoint_protocol.h.

#include <cstdint>
#include <string>
#include <vector>

#include "agent-modules/context-manager/checkpoint_protocol.h"
#include "agent-modules/context-manager/compaction.h"
#include "agent-runtime/provider.h"
#include "agent-runtime/types.h"

namespace mcode::agent_modules::context_manager {

// One checkpoint request. An error response is retried once, as the reference
// does; a second error throws. `provider` is borrowed and must outlive the call.
CheckpointGeneration GenerateCheckpoint(agent_runtime::Provider& provider,
                                        const agent_runtime::ModelConfig& model,
                                        const std::vector<agent_runtime::Message>& history,
                                        std::int64_t max_output_tokens);

// Wraps GenerateCheckpoint as the SummaryGenerator Checkpoint takes.
SummaryGenerator MakeModelSummaryGenerator(agent_runtime::Provider& provider,
                                           const agent_runtime::ModelConfig& model);

}  // namespace mcode::agent_modules::context_manager
