#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/auth/oauth_http_request_executor.hpp>
#include <mcp/auth/oauth_http_response.hpp>
#include <mcp/auth/oauth_http_security_policy.hpp>
#include <mcp/auth/oauth_token_request.hpp>
#include <mcp/auth/oauth_token_request_execution_request.hpp>
#include <mcp/auth/oauth_token_result.hpp>
#include <mcp/detail/cancel_source.hpp>
#include <mcp/export.hpp>

namespace mcp::auth::detail
{

/// Controls how pre-flight host/address validation treats DNS resolution for token endpoints.
enum class TokenEndpointHostCheckMode : std::uint8_t
{
  /// Custom executors have no connect-time address filter, so pre-flight resolves DNS and
  /// refuses if any returned address is blocked.
  kStrictPreflight,
  /// The SDK's built-in HTTP executor enforces connect-time filtering via HttpClientRuntime:
  /// a host with at least one allowed address connects only to allowed addresses, and a host
  /// with none is refused before opening a socket.
  kBuiltInConnectFilter,
};

/// Validates token endpoint host rules that need no DNS resolution (allowPrivateAndLocalAddresses,
/// opted-in loopback host, localhost/subdomain names, and IP literals). Returns true when @p host
/// is a non-literal hostname that still requires DNS resolution. Throws OAuthClientError on failure.
[[nodiscard]] auto validateTokenEndpointHostWithoutDns(std::string_view host, const OAuthHttpSecurityPolicy &policy) -> bool;

/// Validates a token endpoint host against @p policy using @p mode. The system name resolution
/// it may make ends with kNetworkFailure at its bound or, earlier, once @p stop is cancelled; the
/// policy's own `dnsResolver` is not interrupted. Throws OAuthClientError.
auto validateTokenEndpointHost(std::string_view host,
                               const OAuthHttpSecurityPolicy &policy,
                               TokenEndpointHostCheckMode mode = TokenEndpointHostCheckMode::kStrictPreflight,
                               const mcp::detail::CancelToken &stop = {}) -> void;

/// Executes a token HTTP request under @p request.securityPolicy. When @p hostCheckMode is
/// kBuiltInConnectFilter, per-hop DNS resolution is left to the built-in executor's connect-time
/// filter so each hop resolves DNS once instead of twice. Once @p stop is cancelled no hop is
/// sent, and the pre-flight of a hop ends as validateTokenEndpointHost() says; a request
/// executor that runs is not interrupted.
[[nodiscard]] auto executeTokenRequestWithPolicy(const OAuthTokenRequestExecutionRequest &request,
                                                 TokenEndpointHostCheckMode hostCheckMode,
                                                 const mcp::detail::CancelToken &stop = {}) -> OAuthHttpResponse;

/// Builds, sends, and parses a token request with explicit host-check mode; @p stop ends it as
/// executeTokenRequestWithPolicy() says.
[[nodiscard]] auto requestToken(const OAuthTokenRequest &request,
                                const OAuthHttpRequestExecutor &executor,
                                TokenEndpointHostCheckMode hostCheckMode,
                                const mcp::detail::CancelToken &stop = {}) -> OAuthTokenResult;

/// Looks up the addresses of a host, as numeric literals, blocking the calling thread as the
/// system resolver does; throws when the lookup fails.
using TokenEndpointHostLookup = std::function<std::vector<std::string>(const std::string &host)>;

/// Test seam: installs or clears (empty callable) the process-wide lookup that the strict
/// pre-flight of a token endpoint host makes in place of the system resolver, under the same
/// deadline and stop. The pre-flight refuses a host whose addresses include a blocked one, and
/// it judges the addresses this lookup returns: an installed lookup decides what the pre-flight
/// lets through, so it weakens the protection against requests to blocked addresses. Never
/// install one outside tests. A copy of it runs on a lookup thread and may still run after the
/// call that started it has returned, so it must own what it uses. Safe to call concurrently,
/// also while the process exits.
MCP_SDK_EXPORT auto setTokenEndpointHostLookupHook(TokenEndpointHostLookup lookup) -> void;

/// The lookup setTokenEndpointHostLookupHook() installed; empty when none is. Takes no lock
/// while none is installed.
[[nodiscard]] auto tokenEndpointHostLookupHook() -> TokenEndpointHostLookup;

/// Deterministic synchronization points inside CachingAccessTokenProvider::accessTokenWithContext(),
/// invoked outside all provider and pending locks when a test hook is installed.
enum class CachingTokenProviderSyncPoint : std::uint8_t
{
  kWaiterAfterAttach,
  kWaiterAfterWake,
  kLeaderAfterCommitBeforeNotify,
  /// A waiter's acquisitionWaitTimeout passed; it has not withdrawn from the acquisition yet.
  kWaiterAfterWaitTimeout,
};

/// Installs or clears (empty callable) the process-wide test synchronization hook for
/// CachingAccessTokenProvider. Safe to call concurrently; never invoked or destroyed under locks.
MCP_SDK_EXPORT auto setCachingTokenProviderSyncHook(std::function<void(CachingTokenProviderSyncPoint)> hook) -> void;

}  // namespace mcp::auth::detail
