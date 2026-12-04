#pragma once

#include <memory>
#include <optional>
#include <string>

#include <mcp/auth/access_token_provider.hpp>
#include <mcp/auth/access_token_rejection.hpp>
#include <mcp/auth/enterprise_managed_authorization_options.hpp>
#include <mcp/export.hpp>

namespace mcp::auth
{

/// AccessTokenProvider for the Enterprise-Managed Authorization extension
/// (io.modelcontextprotocol/enterprise-managed-authorization, ID-JAG draft-04 profile).
///
/// The first MCP request goes out without a token; its 401 starts discovery of the resource
/// authorization server (as for client credentials). A token acquisition then
///  1. asks the application for the identity assertion (callback; the SDK performs no SSO),
///  2. exchanges it at the IdP (RFC 8693): requested_token_type id-jag, audience = the resource
///     authorization server's issuer, the subject token and its type, `resource` always and
///     `scope` when known, authenticated as identityProviderClient; the answer must carry
///     issued_token_type id-jag and token_type N_A,
///  3. presents the ID-JAG with `grant_type=urn:ietf:params:oauth:grant-type:jwt-bearer` and
///     `resource`, authenticated with the resource-side credentials. No authorization
///     endpoint is ever used.
/// authorization_grant_profiles_supported is advisory and never required. When the access
/// token expires, the ID-JAG is presented again while it is valid (or of unknown lifetime);
/// a refused or expired ID-JAG is replaced by a fresh exchange, once. Refresh tokens are
/// never used.
class MCP_SDK_EXPORT EnterpriseManagedAuthorizationProvider final : public AccessTokenProvider
{
public:
  /// Validates `options` before any network traffic. Throws OAuthClientError when the MCP
  /// endpoint is not an http(s) URL, a client id, the IdP issuer or token endpoint, or the
  /// identity assertion callback is missing, the IdP client is bound to another issuer, or a
  /// resource-side client secret has no `client.issuer` and bindCredentialsOnFirstDiscovery
  /// is not set.
  explicit EnterpriseManagedAuthorizationProvider(EnterpriseManagedAuthorizationOptions options);
  EnterpriseManagedAuthorizationProvider(const EnterpriseManagedAuthorizationProvider &) = delete;
  auto operator=(const EnterpriseManagedAuthorizationProvider &) -> EnterpriseManagedAuthorizationProvider & = delete;
  EnterpriseManagedAuthorizationProvider(EnterpriseManagedAuthorizationProvider &&) = delete;
  auto operator=(EnterpriseManagedAuthorizationProvider &&) -> EnterpriseManagedAuthorizationProvider & = delete;
  ~EnterpriseManagedAuthorizationProvider() override;

  /// Throws EnterpriseAuthorizationError for failures of the exchange or the jwt-bearer grant.
  [[nodiscard]] auto accessToken() -> std::optional<std::string> override;
  [[nodiscard]] auto accessTokenWithContext() -> std::optional<TokenWithContext> override;
  auto handleUnauthorized(const AccessTokenRejection &rejection) -> void override;
  /// Context of the cached access token (issuer and token generation); std::nullopt before the
  /// first challenge.
  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override;

  [[nodiscard]] auto mcpEndpointUrl() const -> std::string;
  /// Issuer the resource-side credentials are bound to; empty before the first discovery of an
  /// unpinned client.
  [[nodiscard]] auto authorizationServerIssuer() const -> std::string;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mcp::auth
