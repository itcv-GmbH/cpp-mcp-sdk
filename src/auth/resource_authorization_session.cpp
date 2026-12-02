#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "mcp/auth/detail/resource_authorization_session.hpp"

#include "mcp/auth/access_token_rejection.hpp"
#include "mcp/auth/authorization_discovery_request.hpp"
#include "mcp/auth/authorization_discovery_result.hpp"
#include "mcp/auth/authorization_server_metadata.hpp"
#include "mcp/auth/caching_access_token_provider.hpp"
#include "mcp/auth/caching_access_token_provider_options.hpp"
#include "mcp/auth/oauth_client_error.hpp"
#include "mcp/auth/oauth_client_error_code.hpp"
#include "mcp/auth/oauth_http_header.hpp"
#include "mcp/auth/oauth_http_response.hpp"
#include "mcp/auth/oauth_resource_authorization_options.hpp"
#include "mcp/auth/oauth_scope_set.hpp"
#include "mcp/auth/oauth_token_http_request.hpp"
#include "mcp/auth/oauth_token_result.hpp"
#include "mcp/detail/url.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/http_client_options.hpp"
#include "mcp/transport/http/http_client_runtime.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace)

namespace mcp::auth::detail
{
namespace
{

/// Built-in token endpoint executor: one HTTP/1.1 POST per call over the SDK's HTTP client
/// runtime (TLS peer verification on). Transport failures become kNetworkFailure.
auto executeTokenHttpRequest(const OAuthTokenHttpRequest &request) -> OAuthHttpResponse
{
  if (request.method != "POST")
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "Token endpoint requests must use POST");
  }

  transport::http::ServerRequest httpRequest;
  httpRequest.method = transport::http::ServerRequestMethod::kPost;
  httpRequest.path.clear();
  httpRequest.body = request.body;
  for (const OAuthHttpHeader &header : request.headers)
  {
    httpRequest.headers.push_back(transport::http::Header {header.name, header.value});
  }

  transport::http::ServerResponse httpResponse;
  try
  {
    transport::http::HttpClientOptions options;
    options.endpointUrl = request.url;
    options.tls.verifyPeer = true;
    const transport::http::HttpClientRuntime runtime(std::move(options));
    httpResponse = runtime.execute(httpRequest);
  }
  catch (const std::exception &error)
  {
    throw OAuthClientError(OAuthClientErrorCode::kNetworkFailure, std::string("Token endpoint request failed: ") + error.what());
  }

  OAuthHttpResponse response;
  response.statusCode = httpResponse.statusCode;
  response.body = std::move(httpResponse.body);
  for (transport::http::Header &header : httpResponse.headers)
  {
    response.headers.push_back(OAuthHttpHeader {std::move(header.name), std::move(header.value)});
  }

  return response;
}

auto sameScopes(const std::optional<OAuthScopeSet> &left, const std::optional<OAuthScopeSet> &right) -> bool
{
  if (left.has_value() != right.has_value())
  {
    return false;
  }

  return !left.has_value() || left->values == right->values;
}

/// True when a token acquired for `left` is equally valid for `right`.
auto sameGrantTarget(const ResourceAuthorizationSession::GrantTarget &left, const ResourceAuthorizationSession::GrantTarget &right) -> bool
{
  const AuthorizationServerMetadata &leftServer = left.authorizationServer;
  const AuthorizationServerMetadata &rightServer = right.authorizationServer;
  return leftServer.issuer == rightServer.issuer && leftServer.tokenEndpoint == rightServer.tokenEndpoint
    && leftServer.tokenEndpointAuthMethodsSupported == rightServer.tokenEndpointAuthMethodsSupported
    && leftServer.tokenEndpointAuthSigningAlgValuesSupported == rightServer.tokenEndpointAuthSigningAlgValuesSupported && left.resource == right.resource
    && sameScopes(left.scopes, right.scopes);
}

}  // namespace

ResourceAuthorizationSession::ResourceAuthorizationSession(OAuthResourceAuthorizationOptions options, std::string flowName, Grant grant)
  : options_(std::move(options))
  , flowName_(std::move(flowName))
  , grant_(std::move(grant))
{
  const std::optional<mcp::detail::ParsedAbsoluteUrl> endpoint = mcp::detail::parseAbsoluteUrl(options_.mcpEndpointUrl);
  if (!endpoint.has_value() || (endpoint->scheme != "http" && endpoint->scheme != "https"))
  {
    // The extensions are defined for HTTP transports: stdio and other transports have no
    // place for a bearer token.
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput,
                           flowName_ + " requires an HTTP transport: mcpEndpointUrl must be an absolute http or https URL (stdio is not supported)");
  }

  const DiscoverySecurityPolicy &policy = options_.discoverySecurityPolicy;
  if (endpoint->scheme == "http" && policy.requireHttps && !(policy.allowLoopbackHttp && mcp::detail::isLoopbackHost(endpoint->host)))
  {
    throw OAuthClientError(OAuthClientErrorCode::kSecurityPolicyViolation,
                           flowName_ + " requires an https mcpEndpointUrl; plain http is accepted only for a loopback host with allowLoopbackHttp");
  }

  if (options_.client.clientId.empty())
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, flowName_ + " requires the client_id registered with the authorization server");
  }

  if (!grant_)
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, flowName_ + " requires a grant");
  }

  if (!options_.tokenHttpExecutor)
  {
    options_.tokenHttpExecutor = executeTokenHttpRequest;
  }
}

auto ResourceAuthorizationSession::accessToken() -> std::optional<std::string>
{
  std::shared_ptr<CachingAccessTokenProvider> tokens;
  {
    const std::scoped_lock lock(mutex_);
    tokens = tokens_;
  }

  if (!tokens)
  {
    // No challenge yet: the request goes out without credentials, and a 401 starts discovery.
    return std::nullopt;
  }

  return tokens->accessToken();
}

auto ResourceAuthorizationSession::handleUnauthorized(const AccessTokenRejection &rejection) -> void
{
  const std::scoped_lock lock(mutex_);

  AuthorizationDiscoveryRequest discovery;
  discovery.mcpEndpointUrl = options_.mcpEndpointUrl;
  discovery.wwwAuthenticateHeaderValues = rejection.wwwAuthenticate;
  discovery.httpFetcher = options_.discoveryHttpFetcher;
  discovery.dnsResolver = options_.discoveryDnsResolver;
  discovery.securityPolicy = options_.discoverySecurityPolicy;
  // Pre-registered credentials stay with the server they belong to: the pinned issuer, or the
  // one the first discovery bound them to (MCP "Authorization Server Binding").
  discovery.authorizationServerIssuer = target_.has_value() ? target_->authorizationServer.issuer : options_.client.issuer;
  AuthorizationDiscoveryResult discovered = discoverAuthorizationMetadata(discovery);

  GrantTarget target;
  target.authorizationServer = std::move(discovered.authorizationServerMetadata);
  target.resource = std::move(discovered.protectedResourceMetadata.resource);
  target.scopes = options_.scopes.has_value() ? options_.scopes : discovered.selectedScopes;
  target.client = options_.client;
  target.client.issuer = target.authorizationServer.issuer;

  auto acquire = [this, target]() -> OAuthTokenResult { return grant_(target, options_); };
  if (!target_.has_value())
  {
    CachingAccessTokenProviderOptions cacheOptions;
    cacheOptions.issuer = target.authorizationServer.issuer;
    cacheOptions.acquireToken = std::move(acquire);
    cacheOptions.refreshMargin = options_.refreshMargin;
    cacheOptions.clock = options_.clock;
    tokens_ = std::make_shared<CachingAccessTokenProvider>(std::move(cacheOptions));
  }
  else if (!sameGrantTarget(*target_, target))
  {
    tokens_->rebind(target.authorizationServer.issuer, std::move(acquire));
  }
  else
  {
    tokens_->handleUnauthorized(rejection);
  }

  target_ = std::move(target);
}

auto ResourceAuthorizationSession::options() const noexcept -> const OAuthResourceAuthorizationOptions &
{
  return options_;
}

auto ResourceAuthorizationSession::boundIssuer() const -> std::string
{
  const std::scoped_lock lock(mutex_);
  return target_.has_value() ? target_->authorizationServer.issuer : options_.client.issuer;
}

}  // namespace mcp::auth::detail

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)
