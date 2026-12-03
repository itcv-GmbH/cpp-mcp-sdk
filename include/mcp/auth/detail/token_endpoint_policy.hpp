#pragma once

#include <cstdint>
#include <string_view>

#include <mcp/auth/oauth_http_request_executor.hpp>
#include <mcp/auth/oauth_http_response.hpp>
#include <mcp/auth/oauth_http_security_policy.hpp>
#include <mcp/auth/oauth_token_request.hpp>
#include <mcp/auth/oauth_token_request_execution_request.hpp>
#include <mcp/auth/oauth_token_result.hpp>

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

/// Validates a token endpoint host against @p policy using @p mode. Throws OAuthClientError.
auto validateTokenEndpointHost(std::string_view host, const OAuthHttpSecurityPolicy &policy, TokenEndpointHostCheckMode mode = TokenEndpointHostCheckMode::kStrictPreflight)
  -> void;

/// Executes a token HTTP request under @p request.securityPolicy. When @p hostCheckMode is
/// kBuiltInConnectFilter, per-hop DNS resolution is left to the built-in executor's connect-time
/// filter so each hop resolves DNS once instead of twice.
[[nodiscard]] auto executeTokenRequestWithPolicy(const OAuthTokenRequestExecutionRequest &request, TokenEndpointHostCheckMode hostCheckMode) -> OAuthHttpResponse;

/// Builds, sends, and parses a token request with explicit host-check mode.
[[nodiscard]] auto requestToken(const OAuthTokenRequest &request, const OAuthHttpRequestExecutor &executor, TokenEndpointHostCheckMode hostCheckMode) -> OAuthTokenResult;

}  // namespace mcp::auth::detail
