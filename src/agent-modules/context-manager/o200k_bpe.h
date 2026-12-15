#pragma once

// o200k_base byte-pair encoder, counting only. Ports gpt-tokenizer@3.4.0
// `countTokens(text, { allowedSpecial: 'all' })` as the reference counter of
// packages/agent-modules/context-manager/src/token-estimator.ts uses it, quirks
// included: the library's special-token scan, its UTF-8 and BOM handling of
// token lookups, and its failure when a merged part has no token.

#include <cstdint>
#include <optional>
#include <string>

namespace mcode::agent_modules::context_manager::o200k {

// Token count of `utf8`, or nullopt when the library would throw (a merged
// part with no vocabulary entry). The estimator then uses the UTF-8 byte bound.
std::optional<std::int64_t> CountTokens(const std::string& utf8);

}  // namespace mcode::agent_modules::context_manager::o200k
