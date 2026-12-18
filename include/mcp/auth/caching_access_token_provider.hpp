#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <mcp/auth/access_token_provider.hpp>
#include <mcp/auth/access_token_rejection.hpp>
#include <mcp/auth/caching_access_token_provider_options.hpp>
#include <mcp/auth/oauth_client_error.hpp>
#include <mcp/auth/oauth_token_endpoint_error.hpp>
#include <mcp/auth/oauth_token_result.hpp>
#include <mcp/export.hpp>

namespace mcp::auth
{

/// AccessTokenProvider that caches one bearer token from one authorization server. It
/// re-acquires before expiry (refreshMargin, injectable clock) and after a 401 for the cached
/// token, refuses tokens minted by any issuer other than the bound one, refuses non-Bearer
/// token types, and throws OAuthTokenEndpointError for RFC 6749 error responses.
///
/// Concurrent callers share one acquisition: the first caller runs acquireToken on its own
/// thread, and the others wait for its answer on theirs. A waiting caller has no deadline of its
/// own: the acquisition is bounded by acquireToken alone, and the caller is answered when
/// acquireToken returns or throws, when rebind() supersedes the acquisition, and when stop() or
/// destruction ends the provider. A provider built with an acquisition wait timeout also ends a
/// caller's wait when that timeout passes first. acquireToken and the clock never run under a
/// lock of the provider. Destroying the provider stops it.
class MCP_SDK_EXPORT CachingAccessTokenProvider final : public AccessTokenProvider
{
public:
  /// Callers wait for another caller's acquisition until it is answered. Throws
  /// OAuthClientError(kInvalidInput) when issuer or acquireToken is missing or refreshMargin is
  /// negative.
  explicit CachingAccessTokenProvider(CachingAccessTokenProviderOptions options);
  /// Callers wait at most `acquisitionWaitTimeout` for another caller's acquisition. Throws
  /// OAuthClientError(kInvalidInput) as above, and when `acquisitionWaitTimeout` is not positive.
  CachingAccessTokenProvider(CachingAccessTokenProviderOptions options, std::chrono::milliseconds acquisitionWaitTimeout);
  /// stop().
  ~CachingAccessTokenProvider() override;

  CachingAccessTokenProvider(const CachingAccessTokenProvider &) = delete;
  auto operator=(const CachingAccessTokenProvider &) -> CachingAccessTokenProvider & = delete;
  CachingAccessTokenProvider(CachingAccessTokenProvider &&) = delete;
  auto operator=(CachingAccessTokenProvider &&) -> CachingAccessTokenProvider & = delete;

  /// The cached token, or the token of an acquisition. A caller that finds another caller's
  /// acquisition in flight waits for its answer; it ends with OAuthClientError(kNetworkFailure)
  /// when stop() ends the provider, or when the provider's acquisition wait timeout passes before
  /// the answer was handed to it.
  ///
  /// A call made from inside this provider's own acquireToken, on the thread that runs it, does
  /// not wait for the acquisition it is part of: it runs one nested acquisition through the same
  /// acquireToken and returns that token to its own caller only. The nested token is not cached,
  /// does not answer the callers waiting for the outer acquisition, and carries an authorization
  /// context of its own. A call made from inside that nested acquisition fails with
  /// OAuthClientError(kInvalidInput) instead of starting another, so an acquireToken that always
  /// needs a token ends after one nested acquisition.
  [[nodiscard]] auto accessToken() -> std::optional<std::string> override;
  /// As accessToken(), with the authorization context the token belongs to.
  [[nodiscard]] auto accessTokenWithContext() -> std::optional<TokenWithContext> override;
  auto handleUnauthorized(const AccessTokenRejection &rejection) -> void override;
  /// "<provider>:<token generation>:<issuer>". The generation advances whenever the cached
  /// token is dropped (401, rebind) or due for renewal, so each token has its own key.
  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override;

  /// Switches to another authorization server: the cached token is discarded so it can never
  /// be sent again, waiting callers retry against the new binding, and later tokens must come
  /// from `issuer`. Does nothing once the provider is stopped.
  auto rebind(std::string issuer, std::function<OAuthTokenResult()> acquireToken) -> void;

  /// Ends the provider: callers waiting for an acquisition end with
  /// OAuthClientError(kNetworkFailure), every later accessToken() call and an acquisition still
  /// running end the same way, and acquireToken is released. Never waits for a running
  /// acquireToken. Idempotent.
  auto stop() -> void;

  [[nodiscard]] auto issuer() const -> std::string;

private:
  struct Core;

  std::shared_ptr<Core> core_;
};

}  // namespace mcp::auth
