#pragma once

#include <functional>
#include <string>
#include <vector>

#include <mcp/auth/bearer_www_authenticate_challenge.hpp>
#include <mcp/auth/discovery_http_types.hpp>
#include <mcp/auth/discovery_security_policy.hpp>

namespace mcp::auth
{

struct AuthorizationDiscoveryRequest
{
  std::string mcpEndpointUrl;
  std::vector<std::string> wwwAuthenticateHeaderValues;
  DiscoveryHttpFetcher httpFetcher;
  DiscoveryDnsResolver dnsResolver;
  DiscoverySecurityPolicy securityPolicy;
  /// When non-empty, the authorization server to use: the protected resource metadata must
  /// list exactly this issuer, otherwise discovery fails with kMetadataValidation, and no
  /// fallback to other listed servers occurs. Clients with pre-registered credentials pass
  /// the issuer they are registered with (MCP "Authorization Server Binding"). When empty
  /// and allowAuthorizationServerFallback is true, usable HTTPS issuers listed in protected
  /// resource metadata are tried in order on discovery failure.
  std::string authorizationServerIssuer;
  /// Controls whether unpinned discovery (empty authorizationServerIssuer) falls back to
  /// subsequent entries in protected resource metadata `authorization_servers` when the
  /// first usable entry fails metadata discovery. Set to false when credentials belong to a
  /// single authorization server (or bind to whichever server the resource names first) so
  /// discovery never falls back to another independent authorization server.
  bool allowAuthorizationServerFallback = true;
};

}  // namespace mcp::auth
