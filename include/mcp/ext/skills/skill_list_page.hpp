#pragma once

#include <optional>
#include <string>
#include <vector>

#include <mcp/ext/skills/remote_skill.hpp>
#include <mcp/ext/skills/skill_entry_problem.hpp>
#include <mcp/server/cache_control.hpp>

namespace mcp::ext::skills
{

/// A `skills/list` result: one page, or every page walked in one.
struct SkillListPage
{
  /// The valid entries, in listing order.
  std::vector<RemoteSkill> skills;
  /// The entries left out of `skills` and why; hosts MUST NOT load them
  /// (spec "Resources"), and SHOULD tell the user rather than drop them
  /// silently.
  std::vector<SkillEntryProblem> problems;
  /// Set for a single page that has a successor.
  std::optional<std::string> nextCursor;
  /// `ttlMs` / `cacheScope` of the (first) page; absent on legacy sessions.
  std::optional<server::CacheControl> cacheControl;
};

}  // namespace mcp::ext::skills
