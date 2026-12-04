#pragma once

#include <cstdint>

namespace mcp::auth::jwt
{

/// Which JWT access-token rules the verifier applies on top of the always-on checks.
enum class AccessTokenProfile : std::uint8_t
{
  /// Any JWS-signed JWT access token: "iss", "aud", "exp" and "sub" are required; "typ" is
  /// not checked. This mode does not satisfy RFC 9068 section 4.
  kJwt,
  /// RFC 9068: additionally "typ" must be "at+jwt" or "application/at+jwt" (media-type
  /// comparison, case-insensitive) and "client_id", "iat" and "jti" must be present.
  kRfc9068,
};

}  // namespace mcp::auth::jwt
