#pragma once

#include <chrono>
#include <functional>
#include <string>

#include <mcp/auth/oauth_clock.hpp>
#include <mcp/auth/oauth_token_result.hpp>

namespace mcp::auth
{

inline constexpr std::chrono::seconds kDefaultTokenRefreshMargin {30};

struct CachingAccessTokenProviderOptions
{
  /// Issuer of the authorization server whose tokens this provider may hold and send. A
  /// token whose OAuthTokenSuccess::issuer differs is refused, never cached or sent.
  std::string issuer;
  /// Performs one token request, typically
  /// `[request, executor] { return requestToken(request, executor); }`.
  std::function<OAuthTokenResult()> acquireToken;
  /// A token is re-acquired once less than this remains before its expiry (capped at half of
  /// expires_in so short-lived tokens are still reused).
  std::chrono::seconds refreshMargin = kDefaultTokenRefreshMargin;
  OAuthClock clock;
};

}  // namespace mcp::auth
