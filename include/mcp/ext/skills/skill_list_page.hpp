#pragma once

#include <optional>
#include <string>
#include <vector>

#include <mcp/ext/skills/remote_skill.hpp>
#include <mcp/server/cache_control.hpp>

namespace mcp::ext::skills
{

/// A `skills/list` result: one page, or every page walked in one.
struct SkillListPage
{
  std::vector<RemoteSkill> skills;
  /// Set for a single page that has a successor.
  std::optional<std::string> nextCursor;
  /// `ttlMs` / `cacheScope` of the (first) page; absent on legacy sessions.
  std::optional<server::CacheControl> cacheControl;
};

}  // namespace mcp::ext::skills
