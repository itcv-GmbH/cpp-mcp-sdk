#pragma once

#include <variant>

#include <mcp/auth/oauth_token_error_response.hpp>
#include <mcp/auth/oauth_token_success.hpp>

namespace mcp::auth
{

/// Outcome of one token endpoint exchange: a token, or the authorization server's typed
/// RFC 6749 error. Transport failures and malformed responses are thrown instead.
using OAuthTokenResult = std::variant<OAuthTokenSuccess, OAuthTokenErrorResponse>;

}  // namespace mcp::auth
