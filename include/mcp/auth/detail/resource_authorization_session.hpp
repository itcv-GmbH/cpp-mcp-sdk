#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/auth/access_token_provider.hpp>
#include <mcp/auth/access_token_rejection.hpp>
#include <mcp/auth/authorization_server_metadata.hpp>
#include <mcp/auth/caching_access_token_provider.hpp>
#include <mcp/auth/detail/captured_exception.hpp>
#include <mcp/auth/detail/token_endpoint_policy.hpp>
#include <mcp/auth/oauth_client_authentication.hpp>
#include <mcp/auth/oauth_resource_authorization_options.hpp>
#include <mcp/auth/oauth_scope_set.hpp>
#include <mcp/auth/oauth_token_result.hpp>

namespace mcp::auth::detail
{

/// Shared core of the non-interactive token providers (client credentials, enterprise-managed
/// authorization). No token exists until the resource server challenges: the first request
/// goes out without credentials, and its HTTP 401 starts discovery (the challenge's
/// resource_metadata or the RFC 9728 well-known fallbacks, then RFC 8414 / OpenID metadata
/// with the exact issuer check). The grant then runs against the discovered authorization
/// server, and its tokens are cached by a CachingAccessTokenProvider bound to that issuer.
/// Every later 401 repeats discovery, so a server that changed its authorization server is
/// noticed and refused instead of receiving the credentials.
class ResourceAuthorizationSession
{
public:
  /// Whether first discovery may fall back to later entries in protected resource metadata
  /// `authorization_servers` when the first usable entry fails metadata discovery.
  enum class AuthorizationServerFallbackPolicy : std::uint8_t
  {
    /// Never fall back: credentials belong to a single authorization server (OCC, or any
    /// client with pre-registered credentials).
    kDisabled,
    /// Allow fallback on first discovery only when the client carries a portable Client ID
    /// Metadata Document URL without a client secret, without a pinned issuer, and without
    /// bindCredentialsOnFirstDiscovery.
    kPortableClientOnly,
  };

  /// Everything one token request for the protected resource needs.
  struct GrantTarget
  {
    /// Metadata of the resource authorization server, issuer verified by discovery.
    AuthorizationServerMetadata authorizationServer;
    /// Canonical resource identifier confirmed by the protected resource metadata.
    std::string resource;
    std::optional<OAuthScopeSet> scopes;
    /// The configured credentials, with `issuer` bound to authorizationServer.issuer.
    OAuthClientAuthentication client;
    /// Whether the session's tokenHttpExecutor is the SDK's built-in connect-time-filtered
    /// executor or a custom executor requiring strict pre-flight DNS checks.
    TokenEndpointHostCheckMode tokenEndpointHostCheckMode = TokenEndpointHostCheckMode::kStrictPreflight;
  };

  /// Performs one token acquisition. `options` has its defaults resolved.
  using Grant = std::function<OAuthTokenResult(const GrantTarget &target, const OAuthResourceAuthorizationOptions &options)>;

  /// Validates `options` without network traffic (HTTP(S) endpoint, client id, an issuer for a
  /// client secret unless bindCredentialsOnFirstDiscovery is set), turns the loopback-HTTP
  /// opt-ins off unless the endpoint is a loopback host, and resolves the default token
  /// executor. `flowName` starts every error message. Throws OAuthClientError.
  ResourceAuthorizationSession(OAuthResourceAuthorizationOptions options,
                               std::string flowName,
                               Grant grant,
                               AuthorizationServerFallbackPolicy fallbackPolicy = AuthorizationServerFallbackPolicy::kDisabled);

  /// std::nullopt until the first challenge was handled; then the cached token, acquiring a
  /// new one when needed (may throw).
  [[nodiscard]] auto accessToken() -> std::optional<std::string>;
  /// Atomic (token, authorizationContext) pair; empty pair before the first challenge.
  [[nodiscard]] auto accessTokenWithContext() -> std::optional<AccessTokenProvider::TokenWithContext>;
  /// Runs discovery for the challenge and binds, rebinds or invalidates the token cache.
  /// Throws AuthorizationDiscoveryError when discovery fails, including when the resource
  /// names another authorization server than the one the credentials belong to.
  auto handleUnauthorized(const AccessTokenRejection &rejection) -> void;
  /// The token cache's authorization context; std::nullopt before the first challenge.
  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string>;

  /// Options with defaults resolved (tokenHttpExecutor is never empty).
  [[nodiscard]] auto options() const noexcept -> const OAuthResourceAuthorizationOptions &;
  /// Issuer the credentials are bound to: the pinned issuer, else the discovered one, else empty.
  [[nodiscard]] auto boundIssuer() const -> std::string;

private:
  struct PendingDiscovery
  {
    std::vector<std::string> wwwAuthenticate;
    std::string requiredIssuer;
    std::optional<std::string> rejectedToken;
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    CapturedException failure;
  };

  auto waitForDiscovery(const std::shared_ptr<PendingDiscovery> &pending, bool coalesced, const AccessTokenRejection &rejection) -> bool;
  auto runDiscovery(const AccessTokenRejection &rejection, const std::string &requiredIssuer) -> void;

  OAuthResourceAuthorizationOptions options_;
  std::string flowName_;
  Grant grant_;
  AuthorizationServerFallbackPolicy fallbackPolicy_ = AuthorizationServerFallbackPolicy::kDisabled;
  TokenEndpointHostCheckMode tokenEndpointHostCheckMode_ = TokenEndpointHostCheckMode::kStrictPreflight;
  mutable std::mutex mutex_;
  std::optional<GrantTarget> target_;
  std::shared_ptr<CachingAccessTokenProvider> tokens_;
  std::shared_ptr<PendingDiscovery> inFlightDiscovery_;
};

}  // namespace mcp::auth::detail
