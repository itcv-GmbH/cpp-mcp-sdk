#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include <mcp/ext/skills/constants.hpp>
#include <mcp/server/cache_control.hpp>

namespace mcp::ext::skills
{

/// Options of a SkillsServer.
struct SkillsServerOptions
{
  /// Advertise `directoryRead: true` and serve `resources/directory/read`.
  bool directoryRead = false;

  /// `ttlMs` / `cacheScope` of 2026-07-28 `skills/list`, `skills/get` and
  /// `resources/directory/read` results. Legacy results carry neither.
  server::CacheControl cacheControl;

  /// Entries per `skills/list` page and children per directory page (> 0).
  std::size_t pageSize = kDefaultSkillsPageSize;

  /// SKILL.md URIs left out of `skills/list` (a partial listing). They stay
  /// served by `skills/get`, `resources/read` and directory reads.
  std::vector<std::string> unlistedSkills;
};

}  // namespace mcp::ext::skills
