#pragma once

#include <stdexcept>
#include <string>

#include <mcp/export.hpp>

namespace mcp::ext::skills
{

/// A SKILL.md whose YAML frontmatter is missing, malformed, or outside the
/// accepted subset (anchors, aliases, tags, duplicate or non-string keys).
class MCP_SDK_EXPORT FrontmatterError final : public std::runtime_error
{
public:
  explicit FrontmatterError(const std::string &message)
    : std::runtime_error(message)
  {
  }
};

}  // namespace mcp::ext::skills
