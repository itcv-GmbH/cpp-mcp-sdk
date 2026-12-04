#pragma once

#include <optional>

#include <mcp/ext/skills/remote_skill.hpp>
#include <mcp/server/cache_control.hpp>

namespace mcp::ext::skills
{

/// A `skills/get` result.
struct SkillGetResult
{
  RemoteSkill skill;
  /// `ttlMs` / `cacheScope`; absent on legacy sessions.
  std::optional<server::CacheControl> cacheControl;
};

}  // namespace mcp::ext::skills
