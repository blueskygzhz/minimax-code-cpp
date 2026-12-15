#pragma once

// `skillsExtension`: renders the available-skills catalog into the system
// prompt and optionally emits a skill-match reminder. Mirrors
// packages/agent-extension/src/skills.ts for the catalog text, and the
// `renderLocalSkillsCatalogResult` ordering and budget of
// packages/agent-modules/context-manager/src/skill-catalog.ts.

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>

#include "agent-extension/api.h"
#include "agent-modules/skills/registry.h"

namespace mcode::agent_extension {

// Local usage of one Skill, keyed by its normalized name (trimmed, lowercase).
// Times are Unix milliseconds. Nothing in this core records usage yet, so the
// local host renders with an empty map, as the reference local host does.
struct SkillUsage {
  std::int64_t use_count = 0;
  std::int64_t last_used_at_ms = 0;
  // When the Skill first appeared in a catalog; unset when the host does not track it.
  std::optional<std::int64_t> first_seen_at_ms;
};

struct SkillRenderOptions {
  // Context window in tokens. The description budget is min(2% of it, 5000);
  // unset (or not positive) means 5000.
  std::optional<std::int64_t> context_window_tokens;
  // Usage that orders which descriptions survive the budget.
  std::map<std::string, SkillUsage> usage;
  // Reference time for usage decay and new-skill protection. Unset: no decay and no
  // new-skill protection.
  std::optional<std::int64_t> now_ms;
};

struct SkillsExtensionOptions {
  agent_modules::skills::Registry* registry = nullptr;
  // Registers the `skill` loader; the set records the skills a Session loaded.
  bool register_tool = true;
  std::shared_ptr<std::set<std::string>> loaded_skills = nullptr;
  SkillRenderOptions render;
  // The wrapping tag, e.g. "<available_skills>". `nullopt` (the reference's `null`)
  // or an empty string leaves the catalog unwrapped.
  std::optional<std::string> header = std::string("<available_skills>");
  std::function<std::optional<std::string>(const TurnCtx&,
                                           const agent_modules::skills::Snapshot*)>
      matcher;
  std::string match_provider_name = "skills-match";
  std::string id = "skills";
  std::string description =
      "Render the available-skills catalog into the system prompt and optionally emit a "
      "skill-match reminder per turn.";
};

// Renders the catalog body (one `- name: description` line per winning Skill, with
// an optional name-only notice) for the winning entries. Protected Skills keep
// their whole description. Other descriptions are capped at 1,024 code points
// and kept in order (decayed usage, new-skill protection, builtin tier, name)
// while they fit the description budget; the rest are listed by name.
std::string RenderAvailableSkillsCatalog(const agent_modules::skills::Snapshot& snapshot,
                                         const SkillRenderOptions& options);

// The `skill` tool's body: `# Skill: <name>` plus the location and the file.
std::string FormatSkillContent(const std::string& name, const std::string& content,
                               const std::string& location);

AgentExtension SkillsExtension(SkillsExtensionOptions options);

}  // namespace mcode::agent_extension
