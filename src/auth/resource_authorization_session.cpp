#include <chrono>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/auth/detail/resource_authorization_session.hpp"

#include "auth/bounded_exchange.hpp"
#include "mcp/auth/access_token_provider.hpp"
#include "mcp/auth/access_token_rejection.hpp"
#include "mcp/auth/authorization_discovery_error.hpp"
#include "mcp/auth/authorization_discovery_request.hpp"
#include "mcp/auth/authorization_discovery_result.hpp"
#include "mcp/auth/authorization_server_metadata.hpp"
#include "mcp/auth/caching_access_token_provider.hpp"
#include "mcp/auth/caching_access_token_provider_options.hpp"
#include "mcp/auth/detail/captured_exception.hpp"
#include "mcp/auth/detail/token_endpoint_policy.hpp"
#include "mcp/auth/discovery_security_policy.hpp"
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
#include "mcp/detail/async_scope.hpp"
#include "mcp/detail/blocked_address.hpp"
#include "mcp/detail/cancel_source.hpp"
#include "mcp/detail/completion.hpp"
#include "mcp/detail/url.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/http_client_address_blocked_error.hpp"
#include "mcp/transport/http/http_client_options.hpp"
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
/// response byte and ended early when `stop` is cancelled. Transport failures, the deadline
/// and the stop included, become kNetworkFailure.
auto executeTokenHttpRequest(const OAuthTokenHttpRequest &request, std::chrono::milliseconds timeout, const OAuthHttpSecurityPolicy &policy, const mcp::detail::CancelToken &stop)
  -> OAuthHttpResponse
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
    httpResponse = exchangeHttp(std::move(options), std::move(httpRequest), stop);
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

/// What a caller waiting for another caller's discovery receives: its failure, if any.
struct DiscoveryAnswer
{
  CapturedException failure;
};

/// A waiting caller's answer slot. Destroyed unanswered, it answers "dropped", which a caller
/// still waiting takes as "start over".
using DiscoveryWaiter = mcp::detail::Completion<DiscoveryAnswer>;

/// One discovery in flight and the callers waiting for it.
struct Discovery
{
  std::vector<std::string> wwwAuthenticate;
  std::string requiredIssuer;
  std::optional<std::string> rejectedToken;
  /// The leader runs discovery inside an invocation of this scope, so a call that finds itself
  /// inside it is nested in this discovery.
  mcp::detail::AsyncScope leaderFrames;
  /// Guarded by the session's mutex: swapped out under it, answered outside it.
  std::vector<DiscoveryWaiter> waiters;
};

auto sessionEndedError(const std::string &flowName) -> AuthorizationDiscoveryError
{
  return {AuthorizationDiscoveryErrorCode::kNetworkFailure, flowName + " ended"};
}

}  // namespace

struct ResourceAuthorizationSession::Core : std::enable_shared_from_this<ResourceAuthorizationSession::Core>
{
  enum class Role : std::uint8_t
  {
    kStopped,
    kNested,
    kFollower,
    kLeader,
  };

  Core(OAuthResourceAuthorizationOptions optionsIn, std::string flowNameIn, Grant grantIn, AuthorizationServerFallbackPolicy fallbackPolicyIn)
    : options(std::move(optionsIn))
    , flowName(std::move(flowNameIn))
    , grant(std::move(grantIn))
    , fallbackPolicy(fallbackPolicyIn)
  {
    const std::optional<mcp::detail::ParsedAbsoluteUrl> endpoint = mcp::detail::parseAbsoluteUrl(options.mcpEndpointUrl);
    if (!endpoint.has_value() || (endpoint->scheme != "http" && endpoint->scheme != "https"))
    {
      // The extensions are defined for HTTP transports: stdio and other transports have no
      // place for a bearer token.
      throw OAuthClientError(OAuthClientErrorCode::kInvalidInput,
                             flowName + " requires an HTTP transport: mcpEndpointUrl must be an absolute http or https URL (stdio is not supported)");
    }

    if (!mcp::detail::isLoopbackHost(endpoint->host))
    {
      // The loopback opt-ins exist for local harnesses that serve everything on loopback. A
      // remote resource must not use them to reach local ports or to receive the credentials
      // over plain HTTP.
      options.discoverySecurityPolicy.allowLoopbackHttp = false;
      options.tokenEndpointSecurityPolicy.allowLoopbackHttp = false;
    }

    const DiscoverySecurityPolicy &policy = options.discoverySecurityPolicy;
    if (endpoint->scheme == "http" && policy.requireHttps && !policy.allowLoopbackHttp)
    {
      throw OAuthClientError(OAuthClientErrorCode::kSecurityPolicyViolation,
                             flowName + " requires an https mcpEndpointUrl; plain http is accepted only for a loopback host with allowLoopbackHttp");
    }

    if (options.client.clientId.empty())
    {
      throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, flowName + " requires the client_id registered with the authorization server");
    }

    const bool hasSecret = options.client.clientSecret.has_value() && !options.client.clientSecret->empty();
    if (hasSecret && options.client.issuer.empty() && !options.bindCredentialsOnFirstDiscovery)
    {
      // MCP "Authorization Server Binding": a pre-registered secret belongs to one issuer.
      // Without it the resource server would choose who receives the secret.
      throw OAuthClientError(OAuthClientErrorCode::kInvalidInput,
                             flowName + " requires client.issuer, the authorization server the client secret is registered with (or bindCredentialsOnFirstDiscovery)");
    }

    if (!grant)
    {
      throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, flowName + " requires a grant");
    }

    if (options.tokenRequestTimeout <= std::chrono::milliseconds::zero())
    {
      throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, flowName + " requires a positive tokenRequestTimeout");
    }

    if (!options.tokenEndpointSecurityPolicy.dnsResolver && options.discoveryDnsResolver)
    {
      options.tokenEndpointSecurityPolicy.dnsResolver = options.discoveryDnsResolver;
    }

    if (!options.tokenHttpExecutor)
    {
      tokenEndpointHostCheckMode = TokenEndpointHostCheckMode::kBuiltInConnectFilter;
      options.tokenHttpExecutor = [timeout = options.tokenRequestTimeout, tokenPolicy = options.tokenEndpointSecurityPolicy, stop = stopSource.token()](
                                    const OAuthTokenHttpRequest &request) -> OAuthHttpResponse { return executeTokenHttpRequest(request, timeout, tokenPolicy, stop); };
    }
    else
    {
      tokenEndpointHostCheckMode = TokenEndpointHostCheckMode::kStrictPreflight;
    }
  }

  [[nodiscard]] auto tokensSnapshot() const -> std::shared_ptr<CachingAccessTokenProvider>
  {
    const std::scoped_lock lock(mutex);
    return tokens;
  }

  [[nodiscard]] auto isStopped() const -> bool
  {
    const std::scoped_lock lock(mutex);
    return stopped;
  }

  [[nodiscard]] auto boundIssuer() const -> std::string
  {
    const std::scoped_lock lock(mutex);
    return target.has_value() ? target->authorizationServer.issuer : options.client.issuer;
  }

  auto handleUnauthorized(const AccessTokenRejection &rejection) -> void
  {
    for (;;)
    {
      Role role = Role::kStopped;
      std::shared_ptr<Discovery> discovery;
      bool coalesced = false;
      std::string requiredIssuer;
      std::future<DiscoveryWaiter::Result> answerFuture;

      {
        const std::scoped_lock lock(mutex);
        requiredIssuer = target.has_value() ? target->authorizationServer.issuer : options.client.issuer;
        if (stopped)
        {
          role = Role::kStopped;
        }
        else if (inFlightDiscovery != nullptr && inFlightDiscovery->leaderFrames.isCurrentThreadActive())
        {
          role = Role::kNested;
        }
        else if (inFlightDiscovery != nullptr)
        {
          const auto promise = std::make_shared<std::promise<DiscoveryWaiter::Result>>();
          std::future<DiscoveryWaiter::Result> future = promise->get_future();
          inFlightDiscovery->waiters.reserve(inFlightDiscovery->waiters.size() + 1U);
          DiscoveryWaiter completion([promise](DiscoveryWaiter::Result result) -> void { promise->set_value(std::move(result)); });
          inFlightDiscovery->waiters.push_back(std::move(completion));
          discovery = inFlightDiscovery;
          coalesced = discovery->wwwAuthenticate == rejection.wwwAuthenticate && discovery->requiredIssuer == requiredIssuer;
          answerFuture = std::move(future);
          role = Role::kFollower;
        }
        else
        {
          auto next = std::make_shared<Discovery>();
          next->wwwAuthenticate = rejection.wwwAuthenticate;
          next->requiredIssuer = requiredIssuer;
          next->rejectedToken = rejection.rejectedToken;
          inFlightDiscovery = next;
          discovery = std::move(next);
          role = Role::kLeader;
        }
      }

      switch (role)
      {
        case Role::kStopped:
          throw sessionEndedError(flowName);
        case Role::kNested:
          throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kInvalidInput,
                                            flowName + ": handleUnauthorized() was called from inside the authorization discovery it would wait for");
        case Role::kFollower:
          if (awaitDiscovery(*discovery, coalesced, rejection, std::move(answerFuture)))
          {
            return;
          }
          continue;
        case Role::kLeader:
          break;
      }

      leadDiscovery(discovery, rejection, requiredIssuer);
      return;
    }
  }

  auto stop() noexcept -> void
  {
    std::shared_ptr<CachingAccessTokenProvider> boundTokens;
    std::shared_ptr<Discovery> running;
    std::vector<DiscoveryWaiter> waiting;
    {
      const std::scoped_lock lock(mutex);
      if (stopped)
      {
        return;
      }

      stopped = true;
      boundTokens = tokens;
      running = std::move(inFlightDiscovery);
      if (running != nullptr)
      {
        waiting.swap(running->waiters);
      }
    }

    // Ends a built-in token request or discovery retrieval that is on the wire.
    stopSource.cancel();

    for (DiscoveryWaiter &waiter : waiting)
    {
      waiter.fail(DiscoveryWaiter::Error::stopped());
    }

    if (boundTokens != nullptr)
    {
      boundTokens->stop();
    }
  }

  /// Immutable once the constructor returns: read without the lock.
  OAuthResourceAuthorizationOptions options;
  const std::string flowName;
  const Grant grant;
  const AuthorizationServerFallbackPolicy fallbackPolicy;
  TokenEndpointHostCheckMode tokenEndpointHostCheckMode = TokenEndpointHostCheckMode::kStrictPreflight;

  /// Waits on the caller's own thread for the discovery another caller leads, until the leader
  /// or stop() answers it. false: the caller starts over.
  auto awaitDiscovery(Discovery &discovery, bool coalesced, const AccessTokenRejection &rejection, std::future<DiscoveryWaiter::Result> answerFuture) -> bool
  {
    DiscoveryWaiter::Result result = answerFuture.get();
    if (const auto *error = std::get_if<DiscoveryWaiter::Error>(&result); error != nullptr)
    {
      if (error->status == mcp::detail::CompletionStatus::kStopped)
      {
        throw sessionEndedError(flowName);
      }

      return false;
    }

    if (!coalesced)
    {
      return false;
    }

    const auto &answer = std::get<DiscoveryAnswer>(result);
    if (answer.failure.hasError())
    {
      answer.failure.rethrow();
    }

    if (rejection.rejectedToken.has_value() && rejection.rejectedToken != discovery.rejectedToken)
    {
      if (const std::shared_ptr<CachingAccessTokenProvider> current = tokensSnapshot(); current != nullptr)
      {
        current->handleUnauthorized(rejection);
      }
    }

    return true;
  }

  /// Runs the discovery this caller leads and answers its waiters. The discovery runs inside a
  /// try block, so the commit always runs: it clears inFlightDiscovery and answers every waiter.
  auto leadDiscovery(const std::shared_ptr<Discovery> &discovery, const AccessTokenRejection &rejection, const std::string &requiredIssuer) -> void
  {
    CapturedException failure;
    try
    {
      const std::optional<mcp::detail::AsyncScope::Invocation> frame = discovery->leaderFrames.tryEnter();
      runDiscovery(rejection, requiredIssuer);
    }
    catch (...)
    {
      failure = CapturedException::captureCurrent();
    }

    std::vector<DiscoveryWaiter> waiting;
    {
      const std::scoped_lock lock(mutex);
      if (inFlightDiscovery == discovery)
      {
        inFlightDiscovery.reset();
      }
      waiting.swap(discovery->waiters);
    }

    for (DiscoveryWaiter &waiter : waiting)
    {
      DiscoveryAnswer answer;
      answer.failure = failure;
      waiter.complete(std::move(answer));
    }
    waiting.clear();

    if (failure.hasError())
    {
      failure.rethrow();
    }
  }

  auto runDiscovery(const AccessTokenRejection &rejection, const std::string &requiredIssuer) -> void
  {
    AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = options.mcpEndpointUrl;
    request.wwwAuthenticateHeaderValues = rejection.wwwAuthenticate;
    request.httpFetcher = options.discoveryHttpFetcher;
    request.dnsResolver = options.discoveryDnsResolver;
    request.securityPolicy = options.discoverySecurityPolicy;
    // Pre-registered credentials stay with the server they belong to: the pinned issuer, or the
    // first server the resource names (MCP "Authorization Server Binding"). Multi-issuer fallback
    // is permitted only for portable CIMD clients without issuer-bound credentials.
    request.authorizationServerIssuer = requiredIssuer;
    const bool hasSecret = options.client.clientSecret.has_value() && !options.client.clientSecret->empty();
    request.allowAuthorizationServerFallback = (fallbackPolicy == AuthorizationServerFallbackPolicy::kPortableClientOnly) && requiredIssuer.empty() && !hasSecret
      && !options.bindCredentialsOnFirstDiscovery && isPortableClientIdMetadataDocumentUrl(options.client.clientId);
    AuthorizationDiscoveryResult discovered = discoverAuthorizationMetadata(request, stopSource.token());

    GrantTarget grantTarget;
    grantTarget.authorizationServer = std::move(discovered.authorizationServerMetadata);
    grantTarget.resource = std::move(discovered.protectedResourceMetadata.resource);
    grantTarget.scopes = options.scopes.has_value() ? options.scopes : discovered.selectedScopes;
    grantTarget.client = options.client;
    grantTarget.client.issuer = grantTarget.authorizationServer.issuer;
    grantTarget.tokenEndpointHostCheckMode = tokenEndpointHostCheckMode;
    grantTarget.stop = stopSource.token();
    // The token cache stores this closure, and the session core owns the token cache: the
    // closure holds the core weakly, and a call keeps it alive while the grant runs.
    auto acquire = [weakCore = weak_from_this(), grantTarget]() -> OAuthTokenResult
    {
      const std::shared_ptr<Core> core = weakCore.lock();
      if (core == nullptr || core->isStopped())
      {
        throw OAuthClientError(OAuthClientErrorCode::kNetworkFailure, "The token provider ended before its token request started");
      }

      return core->grant(grantTarget, core->options);
    };

    std::shared_ptr<CachingAccessTokenProvider> existingTokens;
    bool needsCreate = false;
    bool needsRebind = false;
    {
      const std::scoped_lock lock(mutex);
      if (!target.has_value())
      {
        needsCreate = true;
      }
      else if (!sameGrantTarget(*target, grantTarget))
      {
        existingTokens = tokens;
        needsRebind = true;
      }
      else
      {
        existingTokens = tokens;
      }
    }

    if (needsCreate)
    {
      CachingAccessTokenProviderOptions cacheOptions;
      cacheOptions.issuer = grantTarget.authorizationServer.issuer;
      cacheOptions.acquireToken = std::move(acquire);
      cacheOptions.refreshMargin = options.refreshMargin;
      cacheOptions.clock = options.clock;
      const auto createdTokens = std::make_shared<CachingAccessTokenProvider>(std::move(cacheOptions));
      bool installed = false;
      {
        const std::scoped_lock lock(mutex);
        if (!stopped)
        {
          tokens = createdTokens;
          target = std::move(grantTarget);
          installed = true;
        }
      }

      if (!installed)
      {
        createdTokens->stop();
        throw sessionEndedError(flowName);
      }

      return;
    }

    if (needsRebind)
    {
      existingTokens->rebind(grantTarget.authorizationServer.issuer, std::move(acquire));
    }
    else
    {
      existingTokens->handleUnauthorized(rejection);
    }

    std::optional<GrantTarget> previousTarget;
    {
      const std::scoped_lock lock(mutex);
      previousTarget = std::move(target);
      target = std::move(grantTarget);
    }
  }

  /// Leaf lock over the members below: held only to read and update them, never while
  /// discovery, the grant or a user callback runs, nor while a waiter is answered or waits.
  mutable std::mutex mutex;
  std::optional<GrantTarget> target;
  std::shared_ptr<CachingAccessTokenProvider> tokens;
  std::shared_ptr<Discovery> inFlightDiscovery;
  bool stopped = false;
  /// Cancelled by stop(): the built-in token executor, the discovery retrievals and the token
  /// endpoint checks and requests of the grant end with it.
  mcp::detail::CancelSource stopSource;
};

ResourceAuthorizationSession::ResourceAuthorizationSession(OAuthResourceAuthorizationOptions options,
                                                           std::string flowName,
                                                           Grant grant,
                                                           AuthorizationServerFallbackPolicy fallbackPolicy)
  : core_(std::make_shared<Core>(std::move(options), std::move(flowName), std::move(grant), fallbackPolicy))
{
}

ResourceAuthorizationSession::~ResourceAuthorizationSession()
{
  core_->stop();
}

auto ResourceAuthorizationSession::accessToken() -> std::optional<std::string>
{
  const std::shared_ptr<CachingAccessTokenProvider> tokens = core_->tokensSnapshot();
  if (!tokens)
  {
    // No challenge yet: the request goes out without credentials, and a 401 starts discovery.
    return std::nullopt;
  }

  return tokens->accessToken();
}

auto ResourceAuthorizationSession::accessTokenWithContext() -> std::optional<AccessTokenProvider::TokenWithContext>
{
  const std::shared_ptr<CachingAccessTokenProvider> tokens = core_->tokensSnapshot();
  if (!tokens)
  {
    return AccessTokenProvider::TokenWithContext {std::nullopt, std::nullopt};
  }

  return tokens->accessTokenWithContext();
}

auto ResourceAuthorizationSession::handleUnauthorized(const AccessTokenRejection &rejection) -> void
{
  // The call keeps the core alive, also when the session is destroyed while it waits.
  const std::shared_ptr<Core> core = core_;
  core->handleUnauthorized(rejection);
}

auto ResourceAuthorizationSession::authorizationContext() const -> std::optional<std::string>
{
  const std::shared_ptr<CachingAccessTokenProvider> tokens = core_->tokensSnapshot();
  if (!tokens)
  {
    return std::nullopt;
  }

  return tokens->authorizationContext();
}

auto ResourceAuthorizationSession::options() const noexcept -> const OAuthResourceAuthorizationOptions &
{
  return core_->options;
}

auto ResourceAuthorizationSession::boundIssuer() const -> std::string
{
  return core_->boundIssuer();
}

}  // namespace mcp::auth::detail

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)
