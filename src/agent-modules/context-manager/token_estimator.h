#pragma once

// Context token estimation. Mirrors packages/agent-modules/context-manager/
// src/token-estimator.ts: text is counted with the o200k_base byte-pair encoder
// (o200k_bpe.h, gpt-tokenizer's counter), a letter run over 4096 code points
// takes the UTF-8 byte bound, each message adds 4 structural tokens, and
// provider-reported usage is trusted as the prefix sum.

#include <cstdint>
#include <string>
#include <vector>

#include "agent-runtime/types.h"

namespace mcode::agent_modules::context_manager {

struct Estimate {
  std::int64_t tokens = 0;
  std::int64_t usage_tokens = 0;
  std::int64_t trailing_tokens = 0;
  int last_usage_index = -1;
};

std::int64_t EstimateTextTokens(const std::string& text);
// One message: structural overhead plus its text/blocks/args.
std::int64_t EstimateMessageTokens(const agent_runtime::Message& message);
std::int64_t EstimateMessages(const std::vector<agent_runtime::Message>& messages);

// Ground-truth-aware estimate: the last successful assistant usage is the
// prefix, only the trailing messages are estimated.
Estimate EstimateContext(const agent_runtime::Context& context);

}  // namespace mcode::agent_modules::context_manager
