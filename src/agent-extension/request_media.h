#pragma once

// `requestMediaExtension`: keeps request media within provider limits and asks
// for one recovery after a media rejection. Mirrors
// packages/agent-extension/src/request-media.ts.
//
// This port has no image blocks (tool results are text only), so the
// re-encoding step is a no-op. A media rejection asks the turn for one repeat
// with compaction forced, matching the reference's `request_media` recovery.

#include <functional>
#include <memory>

#include "agent-extension/api.h"

namespace mcode::agent_extension {

struct RequestMediaExtensionOptions {
  // Set while a media rejection is being recovered, so the context manager
  // compacts before the repeated request. Null disables the recovery arm.
  std::shared_ptr<bool> recovery = nullptr;
  std::string id = "request-media";
  std::string description =
      "Re-encode tool result images and compact once after a request rejected for its size.";
};

// Heuristic of `isRequestMediaRejection`: a provider error that names the
// request size, image count or context length.
bool IsRequestMediaRejection(const agent_runtime::AssistantMessage& message);

AgentExtension RequestMediaExtension(RequestMediaExtensionOptions options = {});

}  // namespace mcode::agent_extension
