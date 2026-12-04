#pragma once

#include <memory>
#include <optional>
#include <string>

#include <mcp/auth/access_token_provider.hpp>
#include <mcp/auth/access_token_rejection.hpp>
#include <mcp/auth/oauth_resource_authorization_options.hpp>
#include <mcp/export.hpp>

namespace mcp::auth
{

/// AccessTokenProvider for the OAuth Client Credentials extension
/// (io.modelcontextprotocol/oauth-client-credentials): machine-to-machine access with
/// pre-registered credentials, no dynamic client registration and no browser.
///
/// Plug it into StreamableHttpClientOptions / HttpClientOptions::accessTokenProvider, or use
/// connectOAuthClientCredentials. The first MCP request goes out without a token; its 401
/// starts discovery (resource_metadata or the well-known fallbacks, protected resource
/// metadata, authorization server metadata with the exact issuer check), then one
/// `grant_type=client_credentials` request carries `resource`, the optional `scope` and the
/// client authentication: a private_key_jwt assertion (RFC 7523 section 2.2, no client_id in
/// the body) or the client secret (client_secret_basic or client_secret_post), chosen from
/// token_endpoint_auth_methods_supported. Tokens are cached and re-acquired before expiry
/// and once after a 401. connectOAuthClientCredentials keeps the transport on the provider's
/// endpoint, so tokens reach only the resource they were requested for.
class MCP_SDK_EXPORT OAuthClientCredentialsProvider final : public AccessTokenProvider
{
public:
  /// Validates `options` before any network traffic. Throws OAuthClientError when the
  /// endpoint is not an http(s) URL (the extension serves HTTP transports only), when plain
  /// http is not permitted by the discovery policy, when the client id is missing, when
  /// `client.method` is ClientAuthenticationMethod::kNone, when neither a client secret nor
  /// an assertion signer is configured, or when a client secret has no `client.issuer` and
  /// bindCredentialsOnFirstDiscovery is not set.
  explicit OAuthClientCredentialsProvider(OAuthResourceAuthorizationOptions options);
  OAuthClientCredentialsProvider(const OAuthClientCredentialsProvider &) = delete;
  auto operator=(const OAuthClientCredentialsProvider &) -> OAuthClientCredentialsProvider & = delete;
  OAuthClientCredentialsProvider(OAuthClientCredentialsProvider &&) = delete;
  auto operator=(OAuthClientCredentialsProvider &&) -> OAuthClientCredentialsProvider & = delete;
  ~OAuthClientCredentialsProvider() override;

  [[nodiscard]] auto accessToken() -> std::optional<std::string> override;
  [[nodiscard]] auto accessTokenWithContext() -> std::optional<TokenWithContext> override;
  /// Runs discovery for the challenge; throws AuthorizationDiscoveryError when it fails or
  /// names an authorization server other than the one the credentials belong to.
  auto handleUnauthorized(const AccessTokenRejection &rejection) -> void override;
  /// Context of the cached token (issuer and token generation); std::nullopt before the first
  /// challenge.
  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override;

  [[nodiscard]] auto mcpEndpointUrl() const -> std::string;
  /// Issuer the credentials are bound to; empty before the first discovery of an unpinned client.
  [[nodiscard]] auto authorizationServerIssuer() const -> std::string;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mcp::auth
