#include "agent-extension/skills.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <memory>
#include <set>

#include "agent-core/tools.h"
#include "agent-extension/text_utf8.h"
#include "agent-modules/context-manager/token_estimator.h"
#include "shared/strings.h"

namespace mcode::agent_extension {

namespace {

constexpr std::int64_t kCatalogMaxBudgetTokens = 5000;
// Longest description a non-protected Skill shows, in code points.
constexpr std::size_t kDescriptionCapPoints = 1024;
constexpr std::int64_t kDayMs = 24LL * 60 * 60 * 1000;
constexpr double kUsageHalfLifeMs = 30.0 * static_cast<double>(kDayMs);
constexpr std::int64_t kNewSkillProtectionMs = 7 * kDayMs;

// SKILL_NAME_ONLY_NOTICE of skill-catalog.ts, verbatim.
const char* const kNameOnlyNotice =
    "Some skills are listed by name only to fit the context budget. If a name may fit the task, "
    "load it with the `skill` tool to read its full instructions.";

const char* const kProtectedNames[] = {"mcode-tools-master", "minimax-code-product"};
// The official Office plugin Skills share the builtin keep tier with builtin Skills.
const char* const kBuiltinTierPluginNames[] = {"excel:xlsx", "pdf:pdf", "ppt:pptx", "word:docx"};

template <std::size_t N>
bool Listed(const std::string& name, const char* const (&names)[N]) {
  for (const char* candidate : names) {
    if (name == candidate) return true;
  }
  return false;
}

bool IsProtected(const std::string& name) { return Listed(name, kProtectedNames); }

bool IsBuiltinTier(const agent_modules::skills::Entry& entry) {
  return entry.root_kind == agent_modules::skills::SourceKind::kBuiltin ||
         Listed(entry.name, kBuiltinTierPluginNames);
}

// Usage key: trimmed, lowercase. (The reference also NFKC-normalizes the name.)
std::string UsageKey(const std::string& name) {
  return shared::ToLower(shared::Trim(name));
}

// Collation weight of an ASCII byte in the ICU root order that `localeCompare`
// uses; control characters are ignorable (0). Letters compare case-insensitively
// here and the case is decided only on a tie.
int PrimaryWeight(unsigned char c) {
  static const std::string kOrder =
      "\t\n\v\f\r _-,;:!?.'\"()[]{}@*/\\&#%`^+<=>|~$0123456789";
  if (c >= 'a' && c <= 'z') return 1000 + (c - 'a');
  if (c >= 'A' && c <= 'Z') return 1000 + (c - 'A');
  const std::size_t position = kOrder.find(static_cast<char>(c));
  if (position != std::string::npos && c != 0) return 1 + static_cast<int>(position);
  if (c < 0x80) return 0;
  return 2000 + c;
}

// `left.name.localeCompare(right.name)` for skill names: primary order over the
// ASCII weights, then lowercase before uppercase, then bytes.
int LocaleCompare(const std::string& left, const std::string& right) {
  std::size_t i = 0;
  std::size_t j = 0;
  for (;;) {
    while (i < left.size() && PrimaryWeight(static_cast<unsigned char>(left[i])) == 0) ++i;
    while (j < right.size() && PrimaryWeight(static_cast<unsigned char>(right[j])) == 0) ++j;
    if (i == left.size() || j == right.size()) break;
    const int a = PrimaryWeight(static_cast<unsigned char>(left[i]));
    const int b = PrimaryWeight(static_cast<unsigned char>(right[j]));
    if (a != b) return a < b ? -1 : 1;
    ++i;
    ++j;
  }
  if (i != left.size() || j != right.size()) return i == left.size() ? -1 : 1;
  i = 0;
  j = 0;
  while (i < left.size() && j < right.size()) {
    const auto a = static_cast<unsigned char>(left[i]);
    const auto b = static_cast<unsigned char>(right[j]);
    const bool a_upper = a >= 'A' && a <= 'Z';
    const bool b_upper = b >= 'A' && b <= 'Z';
    if (a_upper != b_upper && std::tolower(a) == std::tolower(b)) return a_upper ? 1 : -1;
    ++i;
    ++j;
  }
  return left < right ? -1 : (left == right ? 0 : 1);
}

// Description budget B in tokens: min(floor(2% of the window), 5000).
std::int64_t BudgetTokens(const std::optional<std::int64_t>& context_window_tokens) {
  if (!context_window_tokens || *context_window_tokens <= 0) return kCatalogMaxBudgetTokens;
  return std::min((*context_window_tokens * 2) / 100, kCatalogMaxBudgetTokens);
}

// A description as the catalog shows it: whitespace collapsed, whole for protected
// Skills, capped at 1,024 code points for the others.
std::string CatalogDescription(const agent_modules::skills::Entry& entry) {
  const std::string normalized = utf8::CollapseWhitespace(entry.description);
  if (IsProtected(entry.name)) return normalized;
  return utf8::CapCodePoints(normalized, kDescriptionCapPoints);
}

struct Prepared {
  std::string name;
  std::string description;
  bool is_protected = false;
  bool builtin_tier = false;
};

// Usage score: useCount * 0.5^(days since last use / 30). Without a reference time
// it is the bare count.
double UsageScore(std::int64_t use_count, std::int64_t last_used_at_ms,
                  const std::optional<std::int64_t>& now_ms) {
  if (use_count == 0) return 0;
  if (!now_ms) return static_cast<double>(use_count);
  const double elapsed = static_cast<double>(std::max<std::int64_t>(0, *now_ms - last_used_at_ms));
  return static_cast<double>(use_count) * std::pow(0.5, elapsed / kUsageHalfLifeMs);
}

bool IsNewSkill(const std::optional<std::int64_t>& first_seen_at_ms,
                const std::optional<std::int64_t>& now_ms) {
  return now_ms && first_seen_at_ms && *now_ms - *first_seen_at_ms <= kNewSkillProtectionMs;
}

// The reference's keep order: higher decayed usage, then never-used Skills first
// seen within 7 days, then the builtin tier, then name.
std::vector<std::size_t> KeepOrder(const std::vector<Prepared>& skills,
                                   const std::vector<std::size_t>& indexes,
                                   const SkillRenderOptions& options) {
  struct Ranked {
    std::size_t index;
    double score;
    bool fresh;
  };
  std::vector<Ranked> ranked;
  for (const std::size_t index : indexes) {
    const auto found = options.usage.find(UsageKey(skills[index].name));
    const bool has_usage = found != options.usage.end();
    const std::int64_t use_count =
        has_usage ? std::max<std::int64_t>(0, found->second.use_count) : 0;
    const std::optional<std::int64_t> first_seen =
        has_usage ? found->second.first_seen_at_ms : std::nullopt;
    ranked.push_back(Ranked{
        index,
        UsageScore(use_count, has_usage ? found->second.last_used_at_ms : 0, options.now_ms),
        use_count == 0 && IsNewSkill(first_seen, options.now_ms)});
  }
  std::stable_sort(ranked.begin(), ranked.end(), [&skills](const Ranked& left, const Ranked& right) {
    if (left.score != right.score) return left.score > right.score;
    if (left.fresh != right.fresh) return left.fresh;
    const bool left_builtin = skills[left.index].builtin_tier;
    const bool right_builtin = skills[right.index].builtin_tier;
    if (left_builtin != right_builtin) return left_builtin;
    return LocaleCompare(skills[left.index].name, skills[right.index].name) < 0;
  });
  std::vector<std::size_t> order;
  for (const Ranked& item : ranked) order.push_back(item.index);
  return order;
}

// The catalog body: one line per Skill, the notice first when given. Only the
// descriptions in `described` are shown.
std::string CatalogBody(const std::vector<Prepared>& skills, const std::set<std::size_t>& described,
                        const char* notice) {
  std::string body;
  if (notice != nullptr) body = std::string(notice) + "\n";
  for (std::size_t index = 0; index < skills.size(); ++index) {
    const Prepared& skill = skills[index];
    if (index > 0) body += "\n";
    body += "- " + skill.name;
    if (described.count(index) > 0 && !skill.description.empty()) {
      body += ": " + skill.description;
    }
  }
  return body;
}

// The text the budget measures: the catalog block with its tags, as the reference renders it.
std::int64_t BlockTokens(const std::string& body) {
  return agent_modules::context_manager::EstimateTextTokens("<available_skills>\n" + body + "\n</available_skills>");
}

// Tokens the placed descriptions add: the difference against the same catalog
// with every Skill name-only, which cancels the name lines and the notice.
std::int64_t DescriptionTokens(const std::vector<Prepared>& skills,
                               const std::set<std::size_t>& described) {
  return BlockTokens(CatalogBody(skills, described, kNameOnlyNotice)) -
         BlockTokens(CatalogBody(skills, {}, kNameOnlyNotice));
}

std::string Wrap(const std::string& catalog, const std::optional<std::string>& header) {
  if (catalog.empty()) return "";
  if (!header || header->empty()) return catalog;
  const std::string& open = *header;
  std::string tag = open;
  if (!tag.empty() && tag.front() == '<') tag.erase(tag.begin());
  if (!tag.empty() && tag.back() == '>') tag.pop_back();
  const std::size_t space = tag.find_first_of(" \t");
  if (space != std::string::npos) tag = tag.substr(0, space);
  return open + "\n" + catalog + "\n</" + tag + ">";
}

}  // namespace

std::string RenderAvailableSkillsCatalog(const agent_modules::skills::Snapshot& snapshot,
                                         const SkillRenderOptions& options) {
  std::vector<Prepared> skills;
  for (const agent_modules::skills::Winner& winner : snapshot.winners) {
    Prepared skill;
    skill.name = winner.entry.name;
    skill.description = CatalogDescription(winner.entry);
    skill.is_protected = IsProtected(winner.entry.name);
    skill.builtin_tier = IsBuiltinTier(winner.entry);
    skills.push_back(std::move(skill));
  }
  if (skills.empty()) return "";
  std::stable_sort(skills.begin(), skills.end(), [](const Prepared& left, const Prepared& right) {
    if (left.is_protected != right.is_protected) return left.is_protected;
    return LocaleCompare(left.name, right.name) < 0;
  });

  const std::int64_t budget = BudgetTokens(options.context_window_tokens);
  std::set<std::size_t> every;
  std::vector<std::size_t> droppable;
  for (std::size_t index = 0; index < skills.size(); ++index) {
    every.insert(index);
    if (!skills[index].is_protected && !skills[index].description.empty()) {
      droppable.push_back(index);
    }
  }
  // B constrains the descriptions only: names and the notice are not budgeted.
  if (DescriptionTokens(skills, every) <= budget || droppable.empty()) {
    return CatalogBody(skills, every, nullptr);
  }

  // Protected descriptions are always placed; the notice comes with any drop.
  std::set<std::size_t> described;
  for (std::size_t index = 0; index < skills.size(); ++index) {
    if (skills[index].is_protected) described.insert(index);
  }
  std::int64_t remaining = budget - DescriptionTokens(skills, described);
  std::vector<std::size_t> added;
  for (const std::size_t index : KeepOrder(skills, droppable, options)) {
    const std::int64_t cost =
        agent_modules::context_manager::EstimateTextTokens(": " + skills[index].description);
    if (cost > remaining) continue;
    remaining -= cost;
    described.insert(index);
    added.push_back(index);
  }
  // Per-line estimates can undercount the whole: drop the last-added descriptions
  // until the descriptions fit again.
  while (DescriptionTokens(skills, described) > budget && !added.empty()) {
    described.erase(added.back());
    added.pop_back();
  }
  return CatalogBody(skills, described, kNameOnlyNotice);
}

namespace {

class SkillTool : public agent_core::Tool {
 public:
  SkillTool(agent_modules::skills::Registry* registry,
            std::shared_ptr<std::set<std::string>> loaded)
      : registry_(registry), loaded_(std::move(loaded)) {
    definition_.name = "skill";
    definition_.description =
        "Loads the complete SKILL.md instructions for an available local skill.\n\n"
        "- Load a skill when the user explicitly names it (including `/name`), or its name and "
        "description in `available_skills` clearly match the request. When a skill listed by name "
        "only may fit the request, load it to read its instructions. Do not load unrelated "
        "skills.\n"
        "- Set `name` to an exact name from `available_skills` without a leading slash. Do not "
        "guess names or invoke built-in CLI commands such as `/help` or `/clear`.\n"
        "- Before related task actions, make this the first and only tool call in the assistant "
        "step. Wait for the complete result, then follow its instructions.\n"
        "- If the skill is not found or cannot be read, it has not been loaded. Do not claim to "
        "have used it.";
    definition_.schema = nlohmann::json{
        {"type", "object"},
        {"properties",
         {{"name", {{"type", "string"}, {"description", "Exact skill name from the catalog."}}}}},
        {"required", nlohmann::json::array({"name"})},
        {"additionalProperties", false}};
  }

  const agent_core::ToolDefinition& Definition() const override { return definition_; }

  agent_core::ToolResult Execute(const nlohmann::json& arguments) override {
    agent_core::ToolResult result;
    result.tool_name = "skill";
    std::string name;
    if (arguments.is_object() && arguments.contains("name") && arguments["name"].is_string()) {
      name = arguments["name"].get<std::string>();
      const std::size_t first = name.find_first_not_of(" \t\r\n");
      const std::size_t last = name.find_last_not_of(" \t\r\n");
      name = first == std::string::npos ? std::string() : name.substr(first, last - first + 1);
    }
    if (name.empty()) {
      result.is_error = true;
      result.text = "Local skill not found: unknown-skill";
      return result;
    }
    const agent_modules::skills::Entry* entry =
        registry_ != nullptr ? registry_->Find(name) : nullptr;
    if (entry == nullptr) {
      result.is_error = true;
      result.text = "Local skill not found: " + name;
      return result;
    }
    if (loaded_) loaded_->insert(name);
    result.text = FormatSkillContent(entry->name, entry->content, entry->location.string());
    return result;
  }

 private:
  agent_modules::skills::Registry* registry_;
  std::shared_ptr<std::set<std::string>> loaded_;
  agent_core::ToolDefinition definition_;
};

}  // namespace

std::string FormatSkillContent(const std::string& name, const std::string& content,
                               const std::string& location) {
  std::string header = "# Skill: " + name;
  if (!location.empty()) header += "\nLocation: " + location;
  return header + "\n\n" + content;
}

AgentExtension SkillsExtension(SkillsExtensionOptions options) {
  auto* registry = options.registry;
  const SkillRenderOptions render = options.render;
  const std::optional<std::string> header = options.header;
  auto matcher = std::move(options.matcher);
  const std::string provider_name = options.match_provider_name;
  const bool register_tool = options.register_tool;
  auto loaded = options.loaded_skills ? options.loaded_skills
                                      : std::make_shared<std::set<std::string>>();

  return AgentExtension{
      options.id,
      options.description,
      [registry, render, header, matcher, provider_name, register_tool, loaded](
          ExtensionApi& api) {
        if (register_tool && registry != nullptr) {
          api.RegisterTool([registry, loaded](const TurnCtx&) -> std::unique_ptr<agent_core::Tool> {
            return std::make_unique<SkillTool>(registry, loaded);
          });
        }
        api.ContributeSystemPrompt([registry, render, header](const TurnCtx&)
                                       -> std::optional<std::string> {
          if (registry == nullptr) return std::nullopt;
          const agent_modules::skills::Snapshot& snapshot = registry->Current();
          if (snapshot.winners.empty()) return std::nullopt;
          const std::string catalog = RenderAvailableSkillsCatalog(snapshot, render);
          const std::string wrapped = Wrap(catalog, header);
          if (wrapped.empty()) return std::nullopt;
          return wrapped;
        });

        if (matcher) {
          api.RegisterReminderProvider(provider_name, [registry, matcher](const TurnCtx& turn)
                                                           -> std::optional<std::string> {
            if (registry == nullptr) return std::nullopt;
            return matcher(turn, &registry->Current());
          });
        }
      }};
}

}  // namespace mcode::agent_extension
