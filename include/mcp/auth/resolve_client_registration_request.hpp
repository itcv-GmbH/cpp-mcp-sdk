#pragma once

#include <chrono>
#include <functional>
#include <memory>

#include <mcp/auth/authorization_server_metadata.hpp>
#include <mcp/auth/client_credentials_store.hpp>
#include <mcp/auth/client_registration_http_request.hpp>
#include <mcp/auth/client_registration_http_response.hpp>
#include <mcp/auth/client_registration_result.hpp>
#include <mcp/auth/client_registration_strategy_configuration.hpp>
#include <mcp/auth/in_memory_client_credentials_store.hpp>
#include <mcp/auth/oauth_http_security_policy.hpp>
#include <mcp/export.hpp>

namespace mcp::auth
{

inline constexpr std::chrono::milliseconds kDefaultClientRegistrationTimeout {30000};

using ClientRegistrationHttpExecutor = std::function<ClientRegistrationHttpResponse(const ClientRegistrationHttpRequest &)>;

struct ResolveClientRegistrationRequest
{
  AuthorizationServerMetadata authorizationServerMetadata;
  ClientRegistrationStrategyConfiguration strategyConfiguration;
  std::shared_ptr<ClientCredentialsStore> credentialsStore = std::make_shared<InMemoryClientCredentialsStore>();
  ClientRegistrationHttpExecutor httpExecutor;
  /// Security policy applied to the untrusted `registration_endpoint` advertised by
  /// authorization server metadata (HTTPS, loopback/private IP blocking, optional DNS resolver).
  /// `allowLoopbackHttp` is honoured only when `authorizationServerMetadata.issuer` is itself a
  /// loopback HTTP/HTTPS host.
  OAuthHttpSecurityPolicy securityPolicy;
  /// Deadline of the built-in HTTP executor request, from connecting to the last response byte.
  /// Ignored when httpExecutor is set. Must be positive.
  std::chrono::milliseconds requestTimeout = kDefaultClientRegistrationTimeout;
};
// Free function for client registration resolution
MCP_SDK_EXPORT auto resolveClientRegistration(const ResolveClientRegistrationRequest &request) -> ClientRegistrationResult;

}  // namespace mcp::auth
