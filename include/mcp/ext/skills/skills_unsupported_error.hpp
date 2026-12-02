#pragma once

#include <stdexcept>
#include <string>

#include <mcp/export.hpp>

namespace mcp::ext::skills
{

/// The server did not advertise the Skills extension (or `directoryRead`
/// for a directory read), so no request was sent (SKL-09).
class MCP_SDK_EXPORT SkillsUnsupportedError final : public std::runtime_error
{
public:
  explicit SkillsUnsupportedError(const std::string &message)
    : std::runtime_error(message)
  {
  }
};

}  // namespace mcp::ext::skills
