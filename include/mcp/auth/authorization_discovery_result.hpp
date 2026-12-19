#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <mcp/auth/authorization_discovery_request.hpp>
#include <mcp/auth/authorization_server_metadata.hpp>
#include <mcp/auth/bearer_www_authenticate_challenge.hpp>
#include <mcp/auth/oauth_scope_set.hpp>
#include <mcp/auth/protected_resource_metadata_data.hpp>
#include <mcp/export.hpp>

namespace mcp::auth
{

struct AuthorizationDiscoveryResult
{
  std::vector<BearerWwwAuthenticateChallenge> bearerChallenges;
  std::optional<BearerWwwAuthenticateChallenge> selectedBearerChallenge;
  std::string protectedResourceMetadataUrl;
  ProtectedResourceMetadata protectedResourceMetadata;
  std::string selectedAuthorizationServer;
  std::string authorizationServerMetadataUrl;
  AuthorizationServerMetadata authorizationServerMetadata;
  std::optional<OAuthScopeSet> selectedScopes;
};

// Free functions for parsing and authorization discovery
MCP_SDK_EXPORT auto parseBearerWwwAuthenticateChallenges(const std::vector<std::string> &headerValues) -> std::vector<BearerWwwAuthenticateChallenge>;
MCP_SDK_EXPORT auto parseProtectedResourceMetadata(std::string_view jsonDocument) -> ProtectedResourceMetadata;
MCP_SDK_EXPORT auto parseAuthorizationServerMetadata(std::string_view jsonDocument) -> AuthorizationServerMetadata;
MCP_SDK_EXPORT auto selectScopesForAuthorization(const std::vector<BearerWwwAuthenticateChallenge> &bearerChallenges, const ProtectedResourceMetadata &metadata)
  -> std::optional<OAuthScopeSet>;
/// Discovers the protected resource and authorization server metadata of `request` (RFC 9728,
/// RFC 8414), each document retrieved as fetchDiscoveryResource() retrieves one. Callable from
/// any thread, see there.
MCP_SDK_EXPORT auto discoverAuthorizationMetadata(const AuthorizationDiscoveryRequest &request) -> AuthorizationDiscoveryResult;
/// One GET under the discovery security policy: HTTPS, private-address checks, the redirect
/// rules and the request deadline of `policy`. An empty `fetcher` uses the SDK's HTTPS fetcher
/// (certificate verification on), which stops reading a body longer than `maxResponseBytes`
/// (zero: the transport default); an empty `resolver` uses system DNS. Throws
/// AuthorizationDiscoveryError.
///
/// Callable from any thread, a thread of a runtime or the one that drives a manual runtime
/// included, and while the process exits: the SDK's fetcher exchanges on the calling thread.
/// A system DNS lookup runs on a lookup thread of runtime::Runtime::shared() (which it creates
/// when there is none yet), and the request deadline bounds the wait for it; once the shared
/// runtime has ended at process exit, the lookup runs on the calling thread and the system
/// resolver alone bounds it.
MCP_SDK_EXPORT auto fetchDiscoveryResource(const std::string &url,
                                           const DiscoveryHttpFetcher &fetcher,
                                           const DiscoveryDnsResolver &resolver,
                                           const DiscoverySecurityPolicy &policy,
                                           std::size_t maxResponseBytes = 0) -> DiscoveryHttpResponse;

}  // namespace mcp::auth
