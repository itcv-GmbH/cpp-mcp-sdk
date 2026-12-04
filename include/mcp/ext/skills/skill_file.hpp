#pragma once

#include <string>

namespace mcp::ext::skills
{

/// A file of an in-memory skill tree. `path` is relative to the tree root and
/// `/`-separated (`acme/billing/refunds/SKILL.md`); `content` holds the raw
/// bytes that are served and hashed.
struct SkillFile
{
  std::string path;
  std::string content;
};

}  // namespace mcp::ext::skills
