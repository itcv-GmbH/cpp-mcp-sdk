#pragma once

#include <chrono>
#include <optional>
#include <string>

#include <mcp/auth/caching_access_token_provider_options.hpp>
#include <mcp/auth/discovery_http_types.hpp>
#include <mcp/auth/discovery_security_policy.hpp>
#include <mcp/auth/oauth_client_authentication.hpp>
#include <mcp/auth/oauth_clock.hpp>
#include <mcp/auth/oauth_http_request_executor.hpp>
#include <mcp/auth/oauth_http_security_policy.hpp>
#include <mcp/auth/oauth_scope_set.hpp>

namespace mcp::auth
{

/// How a token provider reaches one protected MCP server over HTTP without user
/// interaction: the endpoint, the credentials registered with the server's authorization
/// server, and the HTTP plumbing for discovery and token requests. Shared by
/// OAuthClientCredentialsProvider and EnterpriseManagedAuthorizationProvider.
struct OAuthResourceAuthorizationOptions
{
  /// Streamable HTTP endpoint of the MCP server (http or https only: the providers serve
  /// HTTP transports). The canonical resource identifier its protected resource metadata
  /// confirms is the RFC 8707 `resource` of every token request.
  std::string mcpEndpointUrl;
  /// Credentials pre-registered with the authorization server: clientId plus clientSecret
  /// (client_secret_basic or client_secret_post) or assertionSigner (private_key_jwt); the
  /// method is chosen from the server's metadata. A non-empty `issuer` pins that server:
  /// discovery must find it in the protected resource metadata. An empty `issuer` binds the
  /// credentials to the first server discovery selects; any other server is refused later.
  OAuthClientAuthentication client;
  /// Scopes to request. When unset, the `scope` of the 401 challenge, else the protected
  /// resource metadata `scopes_supported`, is requested; with neither, no scope is sent.
  std::optional<OAuthScopeSet> scopes;
  /// Sends token endpoint requests. When empty, a built-in HTTP/1.1 client is used.
  OAuthHttpRequestExecutor tokenHttpExecutor;
  /// Fetches discovery documents. When empty, the built-in fetcher is used.
  DiscoveryHttpFetcher discoveryHttpFetcher;
  /// Resolves discovery hosts for the private-address check. When empty, system DNS.
  DiscoveryDnsResolver discoveryDnsResolver;
  DiscoverySecurityPolicy discoverySecurityPolicy;
  /// Applies to every token endpoint the provider calls.
  OAuthHttpSecurityPolicy tokenEndpointSecurityPolicy;
  /// Time source for token expiry and client assertions.
  OAuthClock clock;
  std::chrono::seconds refreshMargin = kDefaultTokenRefreshMargin;
};

}  // namespace mcp::auth
