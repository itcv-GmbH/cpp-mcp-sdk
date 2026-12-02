#pragma once

#include <cstdint>

namespace mcp::auth::jwt
{

/// Outcome of a key lookup in a JwksCache.
enum class KeyResolutionStatus : std::uint8_t
{
  /// At least one candidate key was found.
  kFound,
  /// A key set is available but holds no key for the algorithm and "kid".
  kUnknownKey,
  /// No key set has ever been retrieved successfully.
  kUnavailable,
  /// The cached key set is older than the configured maximum age and could not be refreshed.
  kExpired,
};

}  // namespace mcp::auth::jwt
