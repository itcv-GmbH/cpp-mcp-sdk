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

inline constexpr std::chrono::milliseconds kDefaultTokenRequestTimeout {30000};

/// How a token provider reaches one protected MCP server over HTTP without user
/// interaction: the endpoint, the credentials registered with the server's authorization
/// server, and the HTTP plumbing for discovery and token requests. Shared by
/// OAuthClientCredentialsProvider and EnterpriseManagedAuthorizationProvider.
///
/// A provider shares one discovery among concurrent challenges and one token acquisition among
/// concurrent token requests. A caller that finds one in flight waits for it on its own thread
/// without a deadline of its own: the discovery and the acquisition are bounded by the requests
/// they send (discoverySecurityPolicy.requestTimeout, tokenRequestTimeout), and the user code
/// they call (a custom fetcher, resolver or token executor, an identity assertion callback) by
/// itself. Destroying the provider ends every wait.
struct OAuthResourceAuthorizationOptions
{
  /// Streamable HTTP endpoint of the MCP server (http or https only: the providers serve
  /// HTTP transports). The canonical resource identifier its protected resource metadata
  /// confirms is the RFC 8707 `resource` of every token request. The loopback-HTTP opt-ins of
  /// both security policies take effect only when this endpoint is itself a loopback host.
  std::string mcpEndpointUrl;
  /// Credentials pre-registered with the authorization server: clientId plus clientSecret
  /// (client_secret_basic or client_secret_post) or assertionSigner (private_key_jwt); the
  /// method is chosen from the server's metadata. A non-empty `issuer` pins that server:
  /// discovery must find it in the protected resource metadata. An empty `issuer` binds the
  /// credentials to the first server discovery selects, and any other server is refused
  /// later; with a client secret that needs bindCredentialsOnFirstDiscovery.
  OAuthClientAuthentication client;
  /// Lets a client secret without `client.issuer` bind to whichever authorization server the
  /// protected resource names first. Off by default: the resource server then chooses who
  /// receives the secret, so only a trusted resource (or a test harness that cannot announce
  /// the issuer up front) should get it. Assertion-signer clients bind on first discovery
  /// without it: an assertion is addressed to that issuer and useless anywhere else.
  bool bindCredentialsOnFirstDiscovery = false;
  /// Scopes to request. When unset, the `scope` of the 401 challenge, else the protected
  /// resource metadata `scopes_supported`, is requested; with neither, no scope is sent.
  std::optional<OAuthScopeSet> scopes;
  /// Sends token endpoint requests. When empty, a built-in HTTP/1.1 client is used.
  OAuthHttpRequestExecutor tokenHttpExecutor;
  /// Deadline of each request of the built-in token executor, from connecting to the last
  /// response byte; a custom tokenHttpExecutor is not bounded by it. Must be positive.
  std::chrono::milliseconds tokenRequestTimeout = kDefaultTokenRequestTimeout;
  /// Fetches discovery documents. When empty, the built-in fetcher is used (bounded by
  /// discoverySecurityPolicy.requestTimeout).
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
