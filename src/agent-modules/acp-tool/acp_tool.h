#pragma once

// `acp`: prompts one configured ACP agent over stdio and returns its final answer. Modeled on
// agent-modules/subagent's task tool: the host supplies an AcpRuntime, the call runs in the
// foreground, and the Turn's cancel flag stops it.

#include <atomic>
#include <memory>
#include <string>

#include "agent-core/tools.h"
#include "agent-modules/acp-tool/runtime.h"

namespace mcode::agent_modules::acp_tool {

const char* AcpToolDescription();

std::unique_ptr<agent_core::Tool> MakeAcpTool(AcpRuntime* runtime, const std::string& workspace,
                                              const std::atomic<bool>* cancel);

}  // namespace mcode::agent_modules::acp_tool
