#pragma once

// Parses a hook's stdout answer. Mirrors packages/agent-modules/plugin-hooks/
// src/parser.ts: decision "block", systemMessage, additionalContext and the
// Claude-compatible hookSpecificOutput fields.

#include <string>

#include "agent-modules/plugin-hooks/contracts.h"

namespace mcode::agent_modules::plugin_hooks {

void ParseOutput(const std::string& stdout_text, Outcome& outcome);

}  // namespace mcode::agent_modules::plugin_hooks
