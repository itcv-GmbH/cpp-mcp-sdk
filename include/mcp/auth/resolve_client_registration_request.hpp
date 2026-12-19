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
  /// Holds one client per authorization server issuer. Concurrent dynamic registrations for one
  /// issuer through the same store object register one client: the later callers wait for the
  /// registration in flight and then use the client the store holds.
  std::shared_ptr<ClientCredentialsStore> credentialsStore = std::make_shared<InMemoryClientCredentialsStore>();
  ClientRegistrationHttpExecutor httpExecutor;
  /// Security policy applied to the untrusted `registration_endpoint` advertised by
  /// authorization server metadata (HTTPS, loopback/private IP blocking, optional DNS resolver).
  /// `allowLoopbackHttp` is honoured only when `authorizationServerMetadata.issuer` is itself a
  /// loopback HTTP/HTTPS host.
  OAuthHttpSecurityPolicy securityPolicy;
  /// Deadline of the built-in HTTP executor request, from connecting to the last response byte;
  /// with httpExecutor set, of the system DNS check of the registration endpoint host instead.
  /// Also bounds the wait for a registration in flight through the same store (see
  /// credentialsStore). Must be positive.
  std::chrono::milliseconds requestTimeout = kDefaultClientRegistrationTimeout;
};
/// Resolves the client identity under the configured strategy, registering one dynamically
/// when that strategy applies.
///
/// Callable from any thread, a thread of a runtime or the one that drives a manual runtime
/// included, and while the process exits: the built-in HTTP executor exchanges on the calling
/// thread. A system DNS lookup of the registration endpoint host runs on a lookup thread of
/// runtime::Runtime::shared() (which it creates when there is none yet), and `requestTimeout`
/// bounds the wait for it; once the shared runtime has ended at process exit, the lookup runs
/// on the calling thread and the system resolver alone bounds it.
MCP_SDK_EXPORT auto resolveClientRegistration(const ResolveClientRegistrationRequest &request) -> ClientRegistrationResult;

}  // namespace mcp::auth
