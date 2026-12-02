#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

#include <mcp/ext/skills/constants.hpp>
#include <mcp/ext/skills/skill_warning.hpp>

namespace mcp::ext::skills
{

/// Options of a SkillCatalog.
struct SkillCatalogOptions
{
  /// Receives every SkillWarning. Unset: warnings go to standard error.
  std::function<void(const SkillWarning &)> onWarning;

  /// A skill with more files or more bytes than these is still registered and
  /// served, but reported through onWarning: hosts need not accept it.
  std::size_t warnFileCount = kMaxSkillFiles;
  std::uint64_t warnTotalBytes = kMaxSkillBytes;
};

}  // namespace mcp::ext::skills
