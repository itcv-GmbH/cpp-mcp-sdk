#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "mcp/auth/detail/resource_authorization_session.hpp"

#include "mcp/auth/access_token_provider.hpp"
#include "mcp/auth/access_token_rejection.hpp"
#include "mcp/auth/authorization_discovery_request.hpp"
#include "mcp/auth/authorization_discovery_result.hpp"
#include "mcp/auth/authorization_server_metadata.hpp"
#include "mcp/auth/caching_access_token_provider.hpp"
#include "mcp/auth/caching_access_token_provider_options.hpp"
#include "mcp/auth/detail/captured_exception.hpp"
#include "mcp/auth/detail/token_endpoint_policy.hpp"
#include "mcp/auth/oauth_client_error.hpp"
#include "mcp/auth/oauth_client_error_code.hpp"
#include "mcp/auth/oauth_http_header.hpp"
#include "mcp/auth/oauth_http_response.hpp"
#include "mcp/auth/oauth_http_security_policy.hpp"
#include "mcp/auth/oauth_resource_authorization_options.hpp"
#include "mcp/auth/oauth_scope_set.hpp"
#include "mcp/auth/oauth_token_http_request.hpp"
#include "mcp/auth/oauth_token_result.hpp"
#include "mcp/detail/ascii.hpp"
#include "mcp/detail/blocked_address.hpp"
#include "mcp/detail/url.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/http_client_address_blocked_error.hpp"
#include "mcp/transport/http/http_client_options.hpp"
#include "mcp/transport/http/http_client_runtime.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace)

namespace mcp::auth::detail
{
namespace
{

/// The token endpoint client refuses responses above 1 MiB; the built-in executor stops
/// reading there instead of buffering more.
constexpr std::uint64_t kMaximumTokenResponseBytes = 1048576U;

/// Built-in token endpoint executor: one HTTP/1.1 POST per call over the SDK's HTTP client
/// runtime (TLS peer verification on), bounded by `timeout` from connecting to the last
/// response byte. Transport failures, the deadline included, become kNetworkFailure.
auto executeTokenHttpRequest(const OAuthTokenHttpRequest &request, std::chrono::milliseconds timeout, const OAuthHttpSecurityPolicy &policy) -> OAuthHttpResponse
{
  if (request.method != "POST")
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "Token endpoint requests must use POST");
  }

  const std::optional<mcp::detail::ParsedAbsoluteUrl> parsedUrl = mcp::detail::parseAbsoluteUrl(request.url);
  if (!parsedUrl.has_value())
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "Token endpoint request URL must be an absolute URL");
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
    options.requestTimeout = timeout;
    options.maxResponseBodyBytes = kMaximumTokenResponseBytes;
    options.dnsResolver = policy.dnsResolver;
    options.addressFilter = [host = parsedUrl->host, allowPrivate = policy.allowPrivateAndLocalAddresses, allowLoopback = policy.allowLoopbackHttp](
                              std::string_view address) -> bool { return mcp::detail::isAllowedOutboundAddressText(address, host, allowPrivate, allowLoopback); };
    const transport::http::HttpClientRuntime runtime(std::move(options));
    httpResponse = runtime.execute(httpRequest);
  }
  catch (const transport::http::HttpClientAddressBlockedError &error)
  {
    throw OAuthClientError(OAuthClientErrorCode::kSecurityPolicyViolation, error.what());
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

/// True when @p clientId is a portable HTTPS Client ID Metadata Document URL (with a non-root
/// path component and no fragment/control characters), as defined by MCP Client Registration.
auto isPortableClientIdMetadataDocumentUrl(std::string_view clientId) -> bool
{
  const std::string_view trimmed = mcp::detail::trimAsciiWhitespace(clientId);
  if (trimmed.empty() || trimmed.size() != clientId.size() || mcp::detail::containsAsciiWhitespaceOrControl(trimmed) || trimmed.find('#') != std::string_view::npos)
  {
    return false;
  }

  const std::optional<mcp::detail::ParsedAbsoluteUrl> parsed = mcp::detail::parseAbsoluteUrl(trimmed);
  return parsed.has_value() && parsed->scheme == "https" && parsed->path.size() > 1U;
}

}  // namespace

ResourceAuthorizationSession::ResourceAuthorizationSession(OAuthResourceAuthorizationOptions options,
                                                           std::string flowName,
                                                           Grant grant,
                                                           AuthorizationServerFallbackPolicy fallbackPolicy)
  : options_(std::move(options))
  , flowName_(std::move(flowName))
  , grant_(std::move(grant))
  , fallbackPolicy_(fallbackPolicy)
{
  const std::optional<mcp::detail::ParsedAbsoluteUrl> endpoint = mcp::detail::parseAbsoluteUrl(options_.mcpEndpointUrl);
  if (!endpoint.has_value() || (endpoint->scheme != "http" && endpoint->scheme != "https"))
  {
    // The extensions are defined for HTTP transports: stdio and other transports have no
    // place for a bearer token.
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput,
                           flowName_ + " requires an HTTP transport: mcpEndpointUrl must be an absolute http or https URL (stdio is not supported)");
  }

  if (!mcp::detail::isLoopbackHost(endpoint->host))
  {
    // The loopback opt-ins exist for local harnesses that serve everything on loopback. A
    // remote resource must not use them to reach local ports or to receive the credentials
    // over plain HTTP.
    options_.discoverySecurityPolicy.allowLoopbackHttp = false;
    options_.tokenEndpointSecurityPolicy.allowLoopbackHttp = false;
  }

  const DiscoverySecurityPolicy &policy = options_.discoverySecurityPolicy;
  if (endpoint->scheme == "http" && policy.requireHttps && !policy.allowLoopbackHttp)
  {
    throw OAuthClientError(OAuthClientErrorCode::kSecurityPolicyViolation,
                           flowName_ + " requires an https mcpEndpointUrl; plain http is accepted only for a loopback host with allowLoopbackHttp");
  }

  if (options_.client.clientId.empty())
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, flowName_ + " requires the client_id registered with the authorization server");
  }

  const bool hasSecret = options_.client.clientSecret.has_value() && !options_.client.clientSecret->empty();
  if (hasSecret && options_.client.issuer.empty() && !options_.bindCredentialsOnFirstDiscovery)
  {
    // MCP "Authorization Server Binding": a pre-registered secret belongs to one issuer.
    // Without it the resource server would choose who receives the secret.
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput,
                           flowName_ + " requires client.issuer, the authorization server the client secret is registered with (or bindCredentialsOnFirstDiscovery)");
  }

  if (!grant_)
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, flowName_ + " requires a grant");
  }

  if (options_.tokenRequestTimeout <= std::chrono::milliseconds::zero())
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, flowName_ + " requires a positive tokenRequestTimeout");
  }

  if (!options_.tokenEndpointSecurityPolicy.dnsResolver && options_.discoveryDnsResolver)
  {
    options_.tokenEndpointSecurityPolicy.dnsResolver = options_.discoveryDnsResolver;
  }

  if (!options_.tokenHttpExecutor)
  {
    tokenEndpointHostCheckMode_ = TokenEndpointHostCheckMode::kBuiltInConnectFilter;
    options_.tokenHttpExecutor = [timeout = options_.tokenRequestTimeout, policy = options_.tokenEndpointSecurityPolicy](const OAuthTokenHttpRequest &request) -> OAuthHttpResponse
    { return executeTokenHttpRequest(request, timeout, policy); };
  }
  else
  {
    tokenEndpointHostCheckMode_ = TokenEndpointHostCheckMode::kStrictPreflight;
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

auto ResourceAuthorizationSession::accessTokenWithContext() -> std::optional<AccessTokenProvider::TokenWithContext>
{
  std::shared_ptr<CachingAccessTokenProvider> tokens;
  {
    const std::scoped_lock lock(mutex_);
    tokens = tokens_;
  }

  if (!tokens)
  {
    return AccessTokenProvider::TokenWithContext {std::nullopt, std::nullopt};
  }

  return tokens->accessTokenWithContext();
}

auto ResourceAuthorizationSession::waitForDiscovery(const std::shared_ptr<PendingDiscovery> &pending, bool coalesced, const AccessTokenRejection &rejection) -> bool
{
  CapturedException failure;
  {
    std::unique_lock pendingLock(pending->mutex);
    pending->cv.wait(pendingLock, [&pending]() -> bool { return pending->done; });
    failure = pending->failure;
  }

  if (!coalesced)
  {
    return false;
  }

  if (failure.hasError())
  {
    failure.rethrow();
  }

  if (rejection.rejectedToken.has_value() && rejection.rejectedToken != pending->rejectedToken)
  {
    std::shared_ptr<CachingAccessTokenProvider> tokens;
    {
      const std::scoped_lock lock(mutex_);
      tokens = tokens_;
    }

    if (tokens != nullptr)
    {
      tokens->handleUnauthorized(rejection);
    }
  }

  return true;
}

auto ResourceAuthorizationSession::runDiscovery(const AccessTokenRejection &rejection, const std::string &requiredIssuer) -> void
{
  AuthorizationDiscoveryRequest discovery;
  discovery.mcpEndpointUrl = options_.mcpEndpointUrl;
  discovery.wwwAuthenticateHeaderValues = rejection.wwwAuthenticate;
  discovery.httpFetcher = options_.discoveryHttpFetcher;
  discovery.dnsResolver = options_.discoveryDnsResolver;
  discovery.securityPolicy = options_.discoverySecurityPolicy;
  // Pre-registered credentials stay with the server they belong to: the pinned issuer, or the
  // first server the resource names (MCP "Authorization Server Binding"). Multi-issuer fallback
  // is permitted only for portable CIMD clients without issuer-bound credentials.
  discovery.authorizationServerIssuer = requiredIssuer;
  const bool hasSecret = options_.client.clientSecret.has_value() && !options_.client.clientSecret->empty();
  discovery.allowAuthorizationServerFallback = (fallbackPolicy_ == AuthorizationServerFallbackPolicy::kPortableClientOnly) && requiredIssuer.empty() && !hasSecret
    && !options_.bindCredentialsOnFirstDiscovery && isPortableClientIdMetadataDocumentUrl(options_.client.clientId);
  AuthorizationDiscoveryResult discovered = discoverAuthorizationMetadata(discovery);

  GrantTarget target;
  target.authorizationServer = std::move(discovered.authorizationServerMetadata);
  target.resource = std::move(discovered.protectedResourceMetadata.resource);
  target.scopes = options_.scopes.has_value() ? options_.scopes : discovered.selectedScopes;
  target.client = options_.client;
  target.client.issuer = target.authorizationServer.issuer;
  target.tokenEndpointHostCheckMode = tokenEndpointHostCheckMode_;
  auto acquire = [this, target]() -> OAuthTokenResult { return grant_(target, options_); };

  std::shared_ptr<CachingAccessTokenProvider> existingTokens;
  bool needsCreate = false;
  bool needsRebind = false;
  {
    const std::scoped_lock lock(mutex_);
    if (!target_.has_value())
    {
      needsCreate = true;
    }
    else if (!sameGrantTarget(*target_, target))
    {
      existingTokens = tokens_;
      needsRebind = true;
    }
    else
    {
      existingTokens = tokens_;
    }
  }

  if (needsCreate)
  {
    CachingAccessTokenProviderOptions cacheOptions;
    cacheOptions.issuer = target.authorizationServer.issuer;
    cacheOptions.acquireToken = std::move(acquire);
    cacheOptions.refreshMargin = options_.refreshMargin;
    cacheOptions.clock = options_.clock;
    auto createdTokens = std::make_shared<CachingAccessTokenProvider>(std::move(cacheOptions));
    const std::scoped_lock lock(mutex_);
    tokens_ = std::move(createdTokens);
    target_ = std::move(target);
    return;
  }

  if (needsRebind)
  {
    existingTokens->rebind(target.authorizationServer.issuer, std::move(acquire));
  }
  else
  {
    existingTokens->handleUnauthorized(rejection);
  }

  std::optional<GrantTarget> previousTarget;
  {
    const std::scoped_lock lock(mutex_);
    previousTarget = std::move(target_);
    target_ = std::move(target);
  }
}

auto ResourceAuthorizationSession::handleUnauthorized(const AccessTokenRejection &rejection) -> void
{
  for (;;)
  {
    std::shared_ptr<PendingDiscovery> pending;
    bool isLeader = false;
    bool coalesced = false;
    std::string requiredIssuer;

    {
      const std::scoped_lock lock(mutex_);
      requiredIssuer = target_.has_value() ? target_->authorizationServer.issuer : options_.client.issuer;
      if (inFlightDiscovery_ != nullptr)
      {
        pending = inFlightDiscovery_;
        coalesced = pending->wwwAuthenticate == rejection.wwwAuthenticate && pending->requiredIssuer == requiredIssuer;
      }
      else
      {
        pending = std::make_shared<PendingDiscovery>();
        pending->wwwAuthenticate = rejection.wwwAuthenticate;
        pending->requiredIssuer = requiredIssuer;
        pending->rejectedToken = rejection.rejectedToken;
        inFlightDiscovery_ = pending;
        isLeader = true;
      }
    }

    if (!isLeader)
    {
      if (waitForDiscovery(pending, coalesced, rejection))
      {
        return;
      }

      continue;
    }

    CapturedException failure;
    try
    {
      runDiscovery(rejection, requiredIssuer);
    }
    catch (...)
    {
      failure = CapturedException::captureCurrent();
    }

    {
      const std::scoped_lock lock(mutex_);
      if (inFlightDiscovery_ == pending)
      {
        inFlightDiscovery_.reset();
      }
    }

    {
      const std::scoped_lock pendingLock(pending->mutex);
      pending->failure = failure;
      pending->done = true;
    }
    pending->cv.notify_all();

    if (failure.hasError())
    {
      failure.rethrow();
    }

    return;
  }
}

auto ResourceAuthorizationSession::authorizationContext() const -> std::optional<std::string>
{
  std::shared_ptr<CachingAccessTokenProvider> tokens;
  {
    const std::scoped_lock lock(mutex_);
    tokens = tokens_;
  }

  if (!tokens)
  {
    return std::nullopt;
  }

  return tokens->authorizationContext();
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
