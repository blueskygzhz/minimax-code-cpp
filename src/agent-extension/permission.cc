#include "agent-extension/permission.h"

namespace mcode::agent_extension {
namespace permission = mcode::agent_modules::permission;

namespace {

std::string DefaultReason(const permission::Decision& decision) {
  return decision.reason.empty() ? std::string("Permission denied") : decision.reason;
}

}  // namespace

AgentExtension PermissionExtension(PermissionExtensionOptions options) {
  auto decide = std::move(options.decide);
  auto format_reason = options.format_reason;
  auto on_ask = options.on_ask;
  auto on_ask_error = options.on_ask_error;
  const std::string description = options.description;

  return AgentExtension{
      options.id,
      description,
      [decide, format_reason, on_ask, on_ask_error](ExtensionApi& api) {
        api.BeforeToolCallHandler([decide, format_reason, on_ask,
                                   on_ask_error](ToolCallCtx& ctx) -> ToolDecision {
          PermissionToolCallSummary summary{ctx.tool_name,
                                            ctx.args != nullptr ? *ctx.args : nlohmann::json()};
          permission::Decision decision = decide(summary);
          if (decision.behavior == permission::Behavior::kAsk && on_ask) {
            std::optional<permission::Decision> resolved;
            try {
              resolved = on_ask(decision, summary);
            } catch (const std::exception& error) {
              if (on_ask_error) on_ask_error(error.what(), summary);
            }
            if (resolved) decision = *resolved;
          }
          if (decision.behavior == permission::Behavior::kAllow) return ToolDecision::Allow();
          const std::string reason = format_reason ? format_reason(decision, summary)
                                                   : DefaultReason(decision);
          return ToolDecision::PermissionBlock(reason);
        });
      }};
}

}  // namespace mcode::agent_extension
