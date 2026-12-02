#pragma once

#include <chrono>
#include <optional>
#include <string>

#include <mcp/auth/oauth_scope_set.hpp>

namespace mcp::auth
{

/// RFC 6749 section 5.1 successful token response (plus RFC 8693 issued_token_type).
struct OAuthTokenSuccess
{
  std::string accessToken;
  /// As sent; compare case-insensitively (RFC 6749 section 5.1).
  std::string tokenType;
  std::optional<std::chrono::seconds> expiresIn;
  /// Granted scope when the response carried one.
  std::optional<OAuthScopeSet> scope;
  std::optional<std::string> issuedTokenType;
  std::optional<std::string> refreshToken;
  /// Issuer of the authorization server that minted the token (the metadata issuer the
  /// request was sent under). Used to keep tokens bound to their issuer.
  std::string issuer;
};

}  // namespace mcp::auth
