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
  /// list exactly this issuer, otherwise discovery fails with kMetadataValidation. Clients
  /// with pre-registered credentials pass the issuer they are registered with (MCP
  /// "Authorization Server Binding"). When empty, the first HTTPS issuer listed is used.
  std::string authorizationServerIssuer;
};

}  // namespace mcp::auth
