#pragma once

#include <cstdint>

namespace mcp::auth
{

enum class OAuthClientErrorCode : std::uint8_t
{
  kInvalidInput,
  kMetadataValidation,
  kSecurityPolicyViolation,
  kCryptoFailure,
  kNetworkFailure,
  /// The token endpoint answered with a body that is not a valid RFC 6749 response.
  kInvalidTokenResponse,
  /// The token endpoint answered with an RFC 6749 section 5.2 error (see OAuthTokenEndpointError).
  kTokenEndpointError,
};

}  // namespace mcp::auth
