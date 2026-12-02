#pragma once

#include <optional>
#include <vector>

#include <mcp/ext/skills/skill_directory_entry.hpp>
#include <mcp/server/cache_control.hpp>

namespace mcp::ext::skills
{

/// A `resources/directory/read` result with every page walked. A live view
/// of the server: it never extends a held skill manifest.
struct SkillDirectoryListing
{
  std::vector<SkillDirectoryEntry> resources;
  /// `ttlMs` / `cacheScope` of the first page; absent on legacy sessions.
  std::optional<server::CacheControl> cacheControl;
};

}  // namespace mcp::ext::skills
