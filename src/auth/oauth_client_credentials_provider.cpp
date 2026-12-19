#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "mcp/auth/oauth_client_credentials_provider.hpp"

#include "mcp/auth/access_token_provider.hpp"
#include "mcp/auth/access_token_rejection.hpp"
#include "mcp/auth/client_authentication_method.hpp"
#include "mcp/auth/detail/resource_authorization_session.hpp"
#include "mcp/auth/detail/token_endpoint_policy.hpp"
#include "mcp/auth/oauth_client_error.hpp"
#include "mcp/auth/oauth_client_error_code.hpp"
#include "mcp/auth/oauth_resource_authorization_options.hpp"
#include "mcp/auth/oauth_token_endpoint.hpp"
#include "mcp/auth/oauth_token_request.hpp"
#include "mcp/auth/oauth_token_result.hpp"
// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace)

namespace mcp::auth
{
namespace
{

constexpr std::string_view kFlowName = "OAuth client credentials";

auto requestClientCredentialsToken(const detail::ResourceAuthorizationSession::GrantTarget &target, const OAuthResourceAuthorizationOptions &options) -> OAuthTokenResult
{
  OAuthTokenRequest request;
  request.authorizationServerMetadata = target.authorizationServer;
  request.grantType = std::string(kGrantTypeClientCredentials);
  request.resource = target.resource;
  request.scopes = target.scopes;
  request.client = target.client;
  request.securityPolicy = options.tokenEndpointSecurityPolicy;
  request.clock = options.clock;
  return detail::requestToken(request, options.tokenHttpExecutor, target.tokenEndpointHostCheckMode, target.stop);
}
auto requireCredentials(OAuthResourceAuthorizationOptions options) -> OAuthResourceAuthorizationOptions
{
  if (options.client.method == ClientAuthenticationMethod::kNone)
  {
    // The extension's clients MUST authenticate; explicit method "none" is never permitted.
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, std::string(kFlowName) + " does not permit client authentication method 'none'; clients must authenticate");
  }

  const bool hasSecret = options.client.clientSecret.has_value() && !options.client.clientSecret->empty();
  if (!hasSecret && options.client.assertionSigner == nullptr)
  {
    // The extension's clients MUST authenticate, with a JWT assertion or a client secret.
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, std::string(kFlowName) + " requires a client secret or an assertion signer");
  }

  return options;
}

}  // namespace

struct OAuthClientCredentialsProvider::Impl
{
  explicit Impl(OAuthResourceAuthorizationOptions options)
    : session(requireCredentials(std::move(options)),
              std::string(kFlowName),
              requestClientCredentialsToken,
              detail::ResourceAuthorizationSession::AuthorizationServerFallbackPolicy::kDisabled)
  {
  }
  detail::ResourceAuthorizationSession session;
};

OAuthClientCredentialsProvider::OAuthClientCredentialsProvider(OAuthResourceAuthorizationOptions options)
  : impl_(std::make_unique<Impl>(std::move(options)))
{
}

OAuthClientCredentialsProvider::~OAuthClientCredentialsProvider() = default;

auto OAuthClientCredentialsProvider::accessToken() -> std::optional<std::string>
{
  return impl_->session.accessToken();
}

auto OAuthClientCredentialsProvider::accessTokenWithContext() -> std::optional<TokenWithContext>
{
  return impl_->session.accessTokenWithContext();
}
auto OAuthClientCredentialsProvider::handleUnauthorized(const AccessTokenRejection &rejection) -> void
{
  impl_->session.handleUnauthorized(rejection);
}

auto OAuthClientCredentialsProvider::authorizationContext() const -> std::optional<std::string>
{
  return impl_->session.authorizationContext();
}

auto OAuthClientCredentialsProvider::mcpEndpointUrl() const -> std::string
{
  return impl_->session.options().mcpEndpointUrl;
}

auto OAuthClientCredentialsProvider::authorizationServerIssuer() const -> std::string
{
  return impl_->session.boundIssuer();
}

}  // namespace mcp::auth

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)
