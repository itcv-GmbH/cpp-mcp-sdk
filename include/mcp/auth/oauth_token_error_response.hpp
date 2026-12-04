#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace mcp::auth
{

/// RFC 6749 section 5.2 error response. Optional members whose characters fall outside the
/// RFC 6749 sets are dropped rather than passed on.
struct OAuthTokenErrorResponse
{
  std::uint16_t statusCode = 0;
  /// For example "invalid_client", "invalid_grant", "invalid_scope".
  std::string error;
  std::optional<std::string> errorDescription;
  std::optional<std::string> errorUri;
};

}  // namespace mcp::auth
