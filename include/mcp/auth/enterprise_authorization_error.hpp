#pragma once

#include <cstdint>
#include <optional>

#include <mcp/auth/oauth_client_error.hpp>
#include <mcp/auth/oauth_token_error_response.hpp>
#include <mcp/export.hpp>

namespace mcp::auth
{

enum class EnterpriseAuthorizationErrorCode : std::uint8_t
{
  /// The identity assertion callback supplied no subject token; nothing was sent.
  kIdentityAssertionUnavailable,
  /// The IdP answered the token exchange without issued_token_type
  /// "urn:ietf:params:oauth:token-type:id-jag" and token_type "N_A"; the grant is not used.
  kInvalidTokenExchangeResponse,
  /// The IdP refused the token exchange with an RFC 6749 error not listed below.
  kTokenExchangeRejected,
  /// `invalid_target` (RFC 8707; ID-JAG draft-06 for the IdP): the audience or resource is
  /// one the server does not issue tokens for.
  kInvalidTarget,
  /// `access_denied` (ID-JAG draft-06): policy denies this user, client or resource.
  kAccessDenied,
  /// `invalid_grant` from the resource authorization server for the ID-JAG, also after one
  /// fresh grant was obtained.
  kInvalidGrant,
  /// The resource authorization server refused the jwt-bearer request with another RFC 6749 error.
  kAccessTokenRequestRejected,
};

/// Failure of the enterprise-managed authorization flow. The message names the failing step
/// and, for server errors, the RFC 6749 error code and HTTP status; it never contains the
/// subject token, the ID-JAG, a client secret or a client assertion.
class MCP_SDK_EXPORT EnterpriseAuthorizationError : public OAuthClientError
{
public:
  EnterpriseAuthorizationError(EnterpriseAuthorizationErrorCode reason, std::optional<OAuthTokenErrorResponse> response);

  [[nodiscard]] auto reason() const noexcept -> EnterpriseAuthorizationErrorCode;
  /// The server's RFC 6749 error response, when the failure is one.
  [[nodiscard]] auto response() const noexcept -> const std::optional<OAuthTokenErrorResponse> &;

private:
  EnterpriseAuthorizationErrorCode reason_;
  std::optional<OAuthTokenErrorResponse> response_;
};

}  // namespace mcp::auth
