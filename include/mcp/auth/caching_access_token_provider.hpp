#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include <mcp/auth/access_token_provider.hpp>
#include <mcp/auth/access_token_rejection.hpp>
#include <mcp/auth/caching_access_token_provider_options.hpp>
#include <mcp/auth/detail/captured_exception.hpp>
#include <mcp/auth/oauth_token_result.hpp>
#include <mcp/export.hpp>

namespace mcp::auth
{

/// AccessTokenProvider that caches one bearer token from one authorization server. It
/// re-acquires before expiry (refreshMargin, injectable clock) and after a 401 for the cached
/// token, refuses tokens minted by any issuer other than the bound one, refuses non-Bearer
/// token types, and throws OAuthTokenEndpointError for RFC 6749 error responses.
class MCP_SDK_EXPORT CachingAccessTokenProvider final : public AccessTokenProvider
{
public:
  /// Throws OAuthClientError(kInvalidInput) when issuer or acquireToken is missing.
  explicit CachingAccessTokenProvider(CachingAccessTokenProviderOptions options);

  [[nodiscard]] auto accessToken() -> std::optional<std::string> override;
  [[nodiscard]] auto accessTokenWithContext() -> std::optional<TokenWithContext> override;
  auto handleUnauthorized(const AccessTokenRejection &rejection) -> void override;
  /// "<provider>:<token generation>:<issuer>". The generation advances whenever the cached
  /// token is dropped (401, rebind) or due for renewal, so each token has its own key.
  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override;

  /// Switches to another authorization server: the cached token is discarded so it can never
  /// be sent again, parked waiters are woken to retry against the new binding, and later tokens
  /// must come from `issuer`.
  auto rebind(std::string issuer, std::function<OAuthTokenResult()> acquireToken) -> void;

  [[nodiscard]] auto issuer() const -> std::string;

private:
  /// Lock order: acquire mutex_ before PendingAcquisition::mutex; notify cv and destroy user
  /// callables or last shared_ptr references outside both locks.
  struct PendingAcquisition
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool superseded = false;
    std::shared_ptr<const std::string> token;
    std::shared_ptr<const std::string> authorizationContext;
    detail::CapturedException failure;
  };

  /// Forgets the cached token; the caller holds mutex_.
  auto dropToken() noexcept -> void;

  mutable std::mutex mutex_;
  CachingAccessTokenProviderOptions options_;
  std::uint64_t instance_ = 0;
  std::uint64_t epoch_ = 0;
  std::uint64_t bindingVersion_ = 0;
  std::optional<std::string> token_;
  std::optional<std::chrono::system_clock::time_point> refreshAt_;
  std::shared_ptr<PendingAcquisition> inFlight_;
};

}  // namespace mcp::auth
