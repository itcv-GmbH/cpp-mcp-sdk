#pragma once

#include <cstdint>

namespace mcp::server
{

enum class ToolTaskSupport : std::uint8_t
{
  kForbidden,
  kOptional,
  kRequired,
};

}  // namespace mcp::server
