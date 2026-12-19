#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "mcp/auth/oauth_token_endpoint.hpp"

#include "mcp/auth/access_token_provider.hpp"
#include "mcp/auth/access_token_rejection.hpp"
#include "mcp/auth/authorization_server_metadata.hpp"
#include "mcp/auth/caching_access_token_provider.hpp"
#include "mcp/auth/caching_access_token_provider_options.hpp"
#include "mcp/auth/client_authentication_method.hpp"
#include "mcp/auth/detail/token_endpoint_policy.hpp"
#include "mcp/auth/oauth_client_error.hpp"
#include "mcp/auth/oauth_client_error_code.hpp"
#include "mcp/auth/oauth_http_request_executor.hpp"
#include "mcp/auth/oauth_http_response.hpp"
#include "mcp/auth/oauth_token_endpoint_error.hpp"
#include "mcp/auth/oauth_token_error_response.hpp"
#include "mcp/auth/oauth_token_http_request.hpp"
#include "mcp/auth/oauth_token_request.hpp"
#include "mcp/auth/oauth_token_result.hpp"
#include "mcp/detail/cancel_source.hpp"

// Build-time replacement for oauth_token_endpoint.cpp when MCP_SDK_ENABLE_AUTH=OFF: no
// token request is ever built or sent, matching the disabled OAuth client. The signatures
// mirror oauth_token_endpoint.cpp, so value parameters and non-static members stay as declared.
// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, performance-unnecessary-value-param, readability-convert-member-functions-to-static)

namespace mcp::auth
{
namespace
{

[[noreturn]] auto throwAuthDisabled() -> void
{
  throw OAuthClientError(OAuthClientErrorCode::kSecurityPolicyViolation, "OAuth client support is disabled at build time (MCP_SDK_ENABLE_AUTH=OFF).");
}

}  // namespace

OAuthTokenEndpointError::OAuthTokenEndpointError(OAuthTokenErrorResponse response)
  : OAuthClientError(OAuthClientErrorCode::kTokenEndpointError, "Token endpoint returned error '" + response.error + "' (HTTP " + std::to_string(response.statusCode) + ")")
  , response_(std::move(response))
{
}

auto OAuthTokenEndpointError::response() const noexcept -> const OAuthTokenErrorResponse &
{
  return response_;
}

auto selectClientAuthenticationMethod(const AuthorizationServerMetadata & /*metadata*/, const OAuthClientAuthentication & /*client*/) -> ClientAuthenticationMethod
{
  throwAuthDisabled();
}

auto buildClientAssertion(const AuthorizationServerMetadata & /*metadata*/, const OAuthClientAuthentication & /*client*/, std::chrono::system_clock::time_point /*issuedAt*/)
  -> std::string
{
  throwAuthDisabled();
}

auto buildTokenEndpointHttpRequest(const OAuthTokenRequest & /*request*/) -> OAuthTokenHttpRequest
{
  throwAuthDisabled();
}

auto parseTokenEndpointResponse(const OAuthHttpResponse & /*response*/, std::string_view /*issuer*/) -> OAuthTokenResult
{
  throwAuthDisabled();
}

namespace detail
{

auto requestToken(const OAuthTokenRequest & /*request*/,
                  const OAuthHttpRequestExecutor & /*executor*/,
                  TokenEndpointHostCheckMode /*hostCheckMode*/,
                  const mcp::detail::CancelToken & /*stop*/) -> OAuthTokenResult
{
  throwAuthDisabled();
}

auto setCachingTokenProviderSyncHook(std::function<void(CachingTokenProviderSyncPoint)> /*hook*/) -> void {}

auto setTokenEndpointHostLookupHook(TokenEndpointHostLookup /*lookup*/) -> void {}

auto tokenEndpointHostLookupHook() -> TokenEndpointHostLookup
{
  return {};
}

}  // namespace detail

auto requestToken(const OAuthTokenRequest & /*request*/, const OAuthHttpRequestExecutor & /*executor*/) -> OAuthTokenResult
{
  throwAuthDisabled();
}

CachingAccessTokenProvider::CachingAccessTokenProvider(CachingAccessTokenProviderOptions /*options*/)
{
  throwAuthDisabled();
}

CachingAccessTokenProvider::CachingAccessTokenProvider(CachingAccessTokenProviderOptions /*options*/, std::chrono::milliseconds /*acquisitionWaitTimeout*/)
{
  throwAuthDisabled();
}

CachingAccessTokenProvider::~CachingAccessTokenProvider() = default;

auto CachingAccessTokenProvider::accessToken() -> std::optional<std::string>
{
  throwAuthDisabled();
}

auto CachingAccessTokenProvider::accessTokenWithContext() -> std::optional<TokenWithContext>
{
  throwAuthDisabled();
}

auto CachingAccessTokenProvider::handleUnauthorized(const AccessTokenRejection & /*rejection*/) -> void
{
  throwAuthDisabled();
}

auto CachingAccessTokenProvider::authorizationContext() const -> std::optional<std::string>
{
  throwAuthDisabled();
}

auto CachingAccessTokenProvider::rebind(std::string /*issuer*/, std::function<OAuthTokenResult()> /*acquireToken*/) -> void
{
  throwAuthDisabled();
}

auto CachingAccessTokenProvider::stop() -> void
{
  throwAuthDisabled();
}

auto CachingAccessTokenProvider::issuer() const -> std::string
{
  throwAuthDisabled();
}

}  // namespace mcp::auth

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, performance-unnecessary-value-param, readability-convert-member-functions-to-static)
