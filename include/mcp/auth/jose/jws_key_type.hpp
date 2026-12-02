#pragma once

#include <cstdint>

namespace mcp::auth::jose
{

enum class JwsKeyType : std::uint8_t
{
  kRsa,
  kEcP256,
};

}  // namespace mcp::auth::jose
