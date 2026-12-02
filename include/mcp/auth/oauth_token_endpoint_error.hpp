#pragma once

#include <mcp/auth/oauth_client_error.hpp>
#include <mcp/auth/oauth_token_error_response.hpp>
#include <mcp/export.hpp>

namespace mcp::auth
{

/// Thrown by token providers when the token endpoint answered with an RFC 6749 error. The
/// message carries only the error code and HTTP status.
class MCP_SDK_EXPORT OAuthTokenEndpointError : public OAuthClientError
{
public:
  explicit OAuthTokenEndpointError(OAuthTokenErrorResponse response);

  [[nodiscard]] auto response() const noexcept -> const OAuthTokenErrorResponse &;

private:
  OAuthTokenErrorResponse response_;
};

}  // namespace mcp::auth
