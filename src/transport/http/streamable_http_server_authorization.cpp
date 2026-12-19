#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "mcp/transport/http/streamable_http_server.hpp"

#include "mcp/auth/oauth_async_token_verifier.hpp"
#include "mcp/auth/oauth_authorization_request_context.hpp"
#include "mcp/auth/oauth_protected_resource_metadata.hpp"
#include "mcp/auth/oauth_scope_set.hpp"
#include "mcp/auth/oauth_server_authorization_options.hpp"
#include "mcp/auth/oauth_token_verification_request.hpp"
#include "mcp/auth/oauth_token_verification_result.hpp"
#include "mcp/auth/oauth_token_verification_status.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/transport/http/deferrable_request_handler.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/request_validation_result.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
#include "transport/http/deferred_settle_record.hpp"
#include "transport/http/streamable_http_server_impl.hpp"

namespace mcp::transport::http
{
static constexpr std::string_view kBearerScheme = "Bearer";
static constexpr std::string_view kWwwAuthenticateErrorInsufficientScope = "insufficient_scope";
static constexpr std::string_view kWwwAuthenticateErrorInvalidToken = "invalid_token";

/// Refuses the token when an executor drops its verification task unrun.
struct PendingVerification
{
  explicit PendingVerification(auth::OAuthTokenVerificationCallback callback)
    : completion(std::move(callback))
  {
  }

  PendingVerification(const PendingVerification &) = delete;
  PendingVerification(PendingVerification &&) = delete;
  auto operator=(const PendingVerification &) -> PendingVerification & = delete;
  auto operator=(PendingVerification &&) -> PendingVerification & = delete;

  ~PendingVerification() { complete(std::nullopt); }

  auto complete(std::optional<auth::OAuthTokenVerificationResult> result) noexcept -> void
  {
    if (std::exchange(completed, true))
    {
      return;
    }

    try
    {
      completion(std::move(result));
    }
    catch (...)  // NOLINT(bugprone-empty-catch)
    {
      // Nothing to resume; the request ends at the deferred request timeout.
    }
  }

  auth::OAuthTokenVerificationCallback completion;
  bool completed = false;
};

static auto sameVerificationRequest(const auth::OAuthTokenVerificationRequest &left, const auth::OAuthTokenVerificationRequest &right) -> bool
{
  return left.bearerToken == right.bearerToken && left.expectedAudience == right.expectedAudience && left.request.httpMethod == right.request.httpMethod
    && left.request.httpPath == right.request.httpPath && left.request.sessionId == right.request.sessionId && left.requiredScopes.values == right.requiredScopes.values;
}

enum class BearerTokenParseStatus : std::uint8_t
{
  kMissing,
  kInvalid,
  kPresent,
};

struct BearerTokenParseResult
{
  BearerTokenParseStatus status = BearerTokenParseStatus::kMissing;
  std::string token;
};

static auto requestMethodToString(ServerRequestMethod method) -> std::string
{
  switch (method)
  {
    case ServerRequestMethod::kGet:
      return "GET";
    case ServerRequestMethod::kPost:
      return "POST";
    case ServerRequestMethod::kDelete:
      return "DELETE";
    case ServerRequestMethod::kOptions:
      return "OPTIONS";
  }

  return "POST";
}

namespace detail
{
auto normalizeEndpointPath(std::string path) -> std::string
{
  if (path.empty())
  {
    path = "/mcp";
  }

  if (path.front() != '/')
  {
    path.insert(path.begin(), '/');
  }

  if (path.size() > 1 && path.back() == '/')
  {
    path.pop_back();
  }

  return path;
}
}  // namespace detail

using detail::normalizeEndpointPath;

static auto pathBasedMetadataPathForEndpoint(std::string_view endpointPath) -> std::string
{
  const std::string normalizedEndpointPath = normalizeEndpointPath(std::string(endpointPath));
  if (normalizedEndpointPath == "/")
  {
    return std::string(kWellKnownOAuthProtectedResourcePath);
  }

  return std::string(kWellKnownOAuthProtectedResourcePath) + normalizedEndpointPath;
}

static auto parseBearerToken(const HeaderList &headers) -> BearerTokenParseResult
{
  const auto authorizationHeader = getHeader(headers, kHeaderAuthorization);
  if (!authorizationHeader.has_value())
  {
    return {};
  }

  const std::string_view trimmedAuthorization = detail::trimAsciiWhitespace(*authorizationHeader);
  if (trimmedAuthorization.empty())
  {
    BearerTokenParseResult result;
    result.status = BearerTokenParseStatus::kInvalid;
    return result;
  }

  const std::size_t schemeSeparator = trimmedAuthorization.find_first_of(" \t");
  if (schemeSeparator == std::string_view::npos)
  {
    BearerTokenParseResult result;
    result.status = BearerTokenParseStatus::kInvalid;
    return result;
  }

  const std::string_view scheme = trimmedAuthorization.substr(0, schemeSeparator);
  if (!detail::equalsIgnoreCaseAscii(scheme, kBearerScheme))
  {
    BearerTokenParseResult result;
    result.status = BearerTokenParseStatus::kInvalid;
    return result;
  }

  const std::string_view token = detail::trimAsciiWhitespace(trimmedAuthorization.substr(schemeSeparator + 1));
  if (token.empty())
  {
    BearerTokenParseResult result;
    result.status = BearerTokenParseStatus::kInvalid;
    return result;
  }

  const bool tokenHasWhitespace = std::any_of(token.begin(), token.end(), [](char character) -> bool { return std::isspace(static_cast<unsigned char>(character)) != 0; });
  if (tokenHasWhitespace)
  {
    BearerTokenParseResult result;
    result.status = BearerTokenParseStatus::kInvalid;
    return result;
  }

  BearerTokenParseResult result;
  result.status = BearerTokenParseStatus::kPresent;
  result.token = std::string(token);
  return result;
}

static auto sanitizeScopeSet(const auth::OAuthScopeSet &scopeSet) -> auth::OAuthScopeSet
{
  auth::OAuthScopeSet sanitized;
  for (const std::string &scope : scopeSet.values)
  {
    const std::string_view normalizedScope = detail::trimAsciiWhitespace(scope);
    if (normalizedScope.empty())
    {
      continue;
    }

    if (std::find(sanitized.values.begin(), sanitized.values.end(), normalizedScope) != sanitized.values.end())
    {
      continue;
    }

    sanitized.values.emplace_back(normalizedScope);
  }

  return sanitized;
}

static auto hasRequiredScopes(const auth::OAuthScopeSet &grantedScopes, const auth::OAuthScopeSet &requiredScopes) -> bool
{
  return std::all_of(requiredScopes.values.begin(),
                     requiredScopes.values.end(),
                     [&grantedScopes](const std::string &requiredScope) -> bool
                     { return std::find(grantedScopes.values.begin(), grantedScopes.values.end(), requiredScope) != grantedScopes.values.end(); });
}

static auto joinScopeValues(const auth::OAuthScopeSet &scopeSet) -> std::string
{
  std::string joined;
  for (std::size_t index = 0; index < scopeSet.values.size(); ++index)
  {
    if (index > 0)
    {
      joined.push_back(' ');
    }

    joined += scopeSet.values[index];
  }

  return joined;
}

static auto escapeHttpQuotedString(std::string_view value) -> std::string
{
  std::string escaped;
  escaped.reserve(value.size());

  for (const char character : value)
  {
    if (character == '\\' || character == '"')
    {
      escaped.push_back('\\');
    }

    escaped.push_back(character);
  }

  return escaped;
}

static auto toProtectedResourceMetadataBody(const auth::OAuthProtectedResourceMetadata &metadata) -> std::string
{
  jsonrpc::JsonValue metadataJson = jsonrpc::JsonValue::object();
  metadataJson["resource"] = metadata.resource;

  metadataJson["authorization_servers"] = jsonrpc::JsonValue::array();
  for (const std::string &authorizationServer : metadata.authorizationServers)
  {
    metadataJson["authorization_servers"].push_back(authorizationServer);
  }

  if (!metadata.scopesSupported.values.empty())
  {
    metadataJson["scopes_supported"] = jsonrpc::JsonValue::array();
    for (const std::string &scope : metadata.scopesSupported.values)
    {
      metadataJson["scopes_supported"].push_back(scope);
    }
  }

  std::string encodedMetadata;
  metadataJson.dump(encodedMetadata);
  return encodedMetadata;
}

static auto metadataOriginForResource(std::string_view resource) -> std::optional<std::string>
{
  if (resource.empty() || resource.find('#') != std::string_view::npos)
  {
    return std::nullopt;
  }

  const std::size_t schemeSeparator = resource.find("://");
  if (schemeSeparator == std::string_view::npos)
  {
    return std::nullopt;
  }

  const std::string scheme = detail::toLowerAscii(resource.substr(0, schemeSeparator));
  if (scheme != "https")
  {
    return std::nullopt;
  }

  const std::size_t authorityBegin = schemeSeparator + 3;
  if (authorityBegin >= resource.size())
  {
    return std::nullopt;
  }

  const std::size_t pathBegin = resource.find('/', authorityBegin);
  const std::size_t queryBegin = resource.find('?', authorityBegin);

  std::size_t authorityEnd = resource.size();
  if (pathBegin != std::string_view::npos)
  {
    authorityEnd = std::min(authorityEnd, pathBegin);
  }

  if (queryBegin != std::string_view::npos)
  {
    authorityEnd = std::min(authorityEnd, queryBegin);
  }

  if (authorityEnd <= authorityBegin)
  {
    return std::nullopt;
  }

  return std::string(resource.substr(0, authorityEnd));
}

static auto makeUnauthorizedChallenge(std::string_view resourceMetadataUrl, const auth::OAuthScopeSet &requiredScopes, UnauthorizedChallengeKind kind) -> std::string
{
  std::string challenge = std::string(kBearerScheme) + " resource_metadata=\"" + escapeHttpQuotedString(resourceMetadataUrl) + "\"";
  const std::string scopeValue = joinScopeValues(requiredScopes);
  if (!scopeValue.empty())
  {
    challenge += ", scope=\"" + escapeHttpQuotedString(scopeValue) + "\"";
  }

  if (kind == UnauthorizedChallengeKind::kInvalidToken)
  {
    challenge += ", error=\"" + std::string(kWwwAuthenticateErrorInvalidToken) + "\"";
  }

  return challenge;
}

static auto makeInsufficientScopeChallenge(std::string_view resourceMetadataUrl, const auth::OAuthScopeSet &requiredScopes) -> std::string
{
  const std::string scopeValue = joinScopeValues(requiredScopes);
  std::string challenge = std::string(kBearerScheme) + " error=\"" + std::string(kWwwAuthenticateErrorInsufficientScope) + "\"";
  challenge += ", scope=\"" + escapeHttpQuotedString(scopeValue) + "\"";
  challenge += ", resource_metadata=\"" + escapeHttpQuotedString(resourceMetadataUrl) + "\"";
  return challenge;
}

auto StreamableHttpServer::Impl::initializeAuthorizationConfiguration() -> void
{
  if (!options.http.authorization.has_value())
  {
    return;
  }

  auth::OAuthServerAuthorizationOptions &authorization = *options.http.authorization;

  if (!authorization.tokenVerifier)
  {
    throw std::invalid_argument("HTTP server authorization requires a token verifier");
  }

  asyncTokenVerifier = std::dynamic_pointer_cast<const auth::OAuthAsyncTokenVerifier>(authorization.tokenVerifier);
  authorization.defaultRequiredScopes = sanitizeScopeSet(authorization.defaultRequiredScopes);
  authorization.protectedResourceMetadata.scopesSupported = sanitizeScopeSet(authorization.protectedResourceMetadata.scopesSupported);

  if (authorization.protectedResourceMetadata.resource.empty())
  {
    throw std::invalid_argument("HTTP server authorization requires protected resource metadata.resource");
  }

  if (authorization.protectedResourceMetadata.resource.find('#') != std::string::npos)
  {
    throw std::invalid_argument("Protected resource metadata.resource must not contain a fragment");
  }

  if (authorization.protectedResourceMetadata.authorizationServers.empty())
  {
    throw std::invalid_argument("HTTP server authorization requires at least one authorization server");
  }

  if (!authorization.metadataPublication.publishAtPathBasedWellKnownUri && !authorization.metadataPublication.publishAtRootWellKnownUri)
  {
    throw std::invalid_argument("HTTP server authorization must publish metadata at path-based and/or root well-known URI");
  }

  rootMetadataPath = std::string(kWellKnownOAuthProtectedResourcePath);
  pathBasedMetadataPath = pathBasedMetadataPathForEndpoint(options.http.endpoint.path);
  protectedResourceMetadataBody = toProtectedResourceMetadataBody(authorization.protectedResourceMetadata);

  if (authorization.metadataPublication.challengeResourceMetadataUrl.has_value())
  {
    const std::string_view challengeUrl = detail::trimAsciiWhitespace(*authorization.metadataPublication.challengeResourceMetadataUrl);
    if (challengeUrl.empty())
    {
      throw std::invalid_argument("HTTP server authorization challengeResourceMetadataUrl must not be empty");
    }

    if (!metadataOriginForResource(challengeUrl).has_value())
    {
      throw std::invalid_argument("HTTP server authorization challengeResourceMetadataUrl must be an absolute HTTPS URL without fragments");
    }

    challengeResourceMetadataUrl = std::string(challengeUrl);
    return;
  }

  const auto metadataOrigin = metadataOriginForResource(authorization.protectedResourceMetadata.resource);
  if (!metadataOrigin.has_value())
  {
    throw std::invalid_argument("HTTP server authorization protected resource metadata.resource must be an absolute HTTPS URL without fragments");
  }

  const bool usePathBasedMetadataChallenge = authorization.metadataPublication.publishAtPathBasedWellKnownUri;
  challengeResourceMetadataUrl = *metadataOrigin + (usePathBasedMetadataChallenge ? pathBasedMetadataPath : rootMetadataPath);
}

auto StreamableHttpServer::Impl::makeAuthorizationRequestContext(const ServerRequest &request, const std::optional<std::string> &sessionId)
  -> auth::OAuthAuthorizationRequestContext
{
  auth::OAuthAuthorizationRequestContext authorizationRequest;
  authorizationRequest.httpMethod = requestMethodToString(request.method);
  authorizationRequest.httpPath = request.path;
  authorizationRequest.sessionId = sessionId;
  return authorizationRequest;
}

auto StreamableHttpServer::Impl::resolveRequiredScopes(const ServerRequest &request, const std::optional<std::string> &sessionId) const -> auth::OAuthScopeSet
{
  if (!options.http.authorization.has_value())
  {
    return {};
  }

  const auth::OAuthServerAuthorizationOptions &authorization = *options.http.authorization;
  if (authorization.requiredScopesResolver)
  {
    return sanitizeScopeSet(authorization.requiredScopesResolver(makeAuthorizationRequestContext(request, sessionId)));
  }

  return sanitizeScopeSet(authorization.defaultRequiredScopes);
}

auto StreamableHttpServer::Impl::unauthorizedResponse(const auth::OAuthScopeSet &requiredScopes, UnauthorizedChallengeKind kind) const -> ServerResponse
{
  ServerResponse response = statusResponse(kStatusUnauthorized);
  setHeader(response.headers, kHeaderWwwAuthenticate, makeUnauthorizedChallenge(challengeResourceMetadataUrl, requiredScopes, kind));
  return response;
}

auto StreamableHttpServer::Impl::insufficientScopeResponse(const auth::OAuthScopeSet &requiredScopes) const -> ServerResponse
{
  ServerResponse response = statusResponse(kStatusForbidden);
  setHeader(response.headers, kHeaderWwwAuthenticate, makeInsufficientScopeChallenge(challengeResourceMetadataUrl, requiredScopes));
  return response;
}

auto StreamableHttpServer::Impl::verifyBlocking(const auth::OAuthServerAuthorizationOptions &authorization, const auth::OAuthTokenVerificationRequest &verificationRequest)
  -> std::optional<auth::OAuthTokenVerificationResult>
{
  try
  {
    if (!authorization.tokenVerificationExecutor)
    {
      return authorization.tokenVerifier->verifyToken(verificationRequest);
    }

    // Only the closure handed to the executor owns the task, and the task
    // owns a copy of the request and a share of the verifier. An executor
    // that destroys the closure unrun breaks the promise, so pending.get()
    // throws and the token is refused; one that runs it after this call
    // returned (it threw, for example) touches nothing on this stack.
    auto task = std::make_shared<std::packaged_task<auth::OAuthTokenVerificationResult()>>(
      [verifier = authorization.tokenVerifier, verificationRequest]() -> auth::OAuthTokenVerificationResult { return verifier->verifyToken(verificationRequest); });
    std::future<auth::OAuthTokenVerificationResult> pending = task->get_future();
    authorization.tokenVerificationExecutor([task = std::move(task)]() -> void { (*task)(); });
    return pending.get();
  }
  catch (...)
  {
    return std::nullopt;
  }
}

/// Row G-79: marks the deferred wait of a request on the frame-holding path (the runner's) as
/// server-settleable and hands the stop path the resume to settle it through, so stop()
/// answers the request with a stop error instead of waiting for its verification (until a pass
/// goes on to the request's handler, whose answer stop() waits for), and a second pass over it
/// can defer it again instead of waiting for a handler that defers. Returns the record, null for
/// every other request. Called on the thread that runs the first pass, before the runtime's wait
/// reads the record; a second pass that verifies again finds the record marked by its first
/// pass, which the stop path may read by now, so it is left as it is.
static auto markServerSettleable(const AuthorizationPass &pass) -> std::shared_ptr<detail::DeferredSettleRecord>
{
  if (pass.request == nullptr || (*pass.request)->deferredSettle == nullptr)
  {
    return nullptr;
  }

  std::shared_ptr<detail::DeferredSettleRecord> settleRecord = (*pass.request)->deferredSettle;
  if (!settleRecord->serverSettleable)
  {
    settleRecord->serverSettleable = true;
    settleRecord->settleResume = *pass.resume;
  }

  return settleRecord;
}

auto StreamableHttpServer::Impl::verifyWithoutWaiting(const auth::OAuthServerAuthorizationOptions &authorization,
                                                      const auth::OAuthTokenVerificationRequest &verificationRequest,
                                                      const AuthorizationPass &pass) const -> FirstPassVerification
{
  if (!asyncTokenVerifier && !authorization.tokenVerificationExecutor)
  {
    return FirstPassVerification {verifyBlocking(authorization, verificationRequest)};
  }

  // Whatever thread learns the result only queues the second pass: it runs
  // on an I/O worker of the request's connection. The completion of a repeated
  // verification is a later call of the request's resume: it is announced on
  // the settle record first, so the request's deferred wait delivers it.
  const bool repeated = pass.verified != nullptr;
  auth::OAuthTokenVerificationCallback completion =
    [request = *pass.request, resume = *pass.resume, secondPass = *pass.secondPass, verificationRequest, repeated](std::optional<auth::OAuthTokenVerificationResult> result) -> void
  {
    auto verified = std::make_shared<const DeferredVerification>(DeferredVerification {verificationRequest, std::move(result)});
    if (repeated)
    {
      request->deferredSettle->announcedResumes.fetch_add(1U);
    }
    resume([request, secondPass, verified = std::move(verified)]() -> ServerResponse { return secondPass(*request, *verified); });
  };

  try
  {
    if (!authorization.tokenVerificationExecutor)
    {
      std::optional<auth::OAuthTokenVerificationResult> immediate = asyncTokenVerifier->verifyTokenAsync(verificationRequest, std::move(completion));
      if (immediate.has_value())
      {
        return FirstPassVerification {std::move(immediate)};
      }

      // Marked only once the request is deferred: a verification answered at once does not make
      // the request's wait settleable by the stop path. Nothing reads the record before the
      // runtime's wait picks it up, after this pass returned.
      static_cast<void>(markServerSettleable(pass));
      return std::nullopt;
    }

    const auto pending = std::make_shared<PendingVerification>(std::move(completion));

    // The task captures the record and checks its gate before calling the verifier: once stop()
    // has settled the request, the kept task never calls the user's verifier.
    const std::shared_ptr<detail::DeferredSettleRecord> settleRecord = markServerSettleable(pass);

    authorization.tokenVerificationExecutor(
      [verifier = authorization.tokenVerifier, verificationRequest, pending, settleRecord]() -> void
      {
        if (settleRecord != nullptr && settleRecord->verifierGate.load())
        {
          // Row G-79: stop() settled this request; the verifier is never called.
          pending->complete(std::nullopt);
          return;
        }

        std::optional<auth::OAuthTokenVerificationResult> result;
        try
        {
          result = verifier->verifyToken(verificationRequest);
        }
        catch (...)  // NOLINT(bugprone-empty-catch)
        {
          // A verifier that throws refuses the token.
        }

        pending->complete(std::move(result));
      });
    return std::nullopt;
  }
  catch (...)
  {
    // Refused at once. Should the verification still complete later, its
    // resume finds the request answered and is ignored.
    return FirstPassVerification {std::optional<auth::OAuthTokenVerificationResult> {}};
  }
}

auto StreamableHttpServer::Impl::authorizeRequest(const ServerRequest &request, RequestValidationResult &validation, AuthorizationPass &pass) const -> std::optional<ServerResponse>
{
  if (!options.http.authorization.has_value())
  {
    return std::nullopt;
  }

  const auth::OAuthServerAuthorizationOptions &authorization = *options.http.authorization;
  const auth::OAuthScopeSet requiredScopes = resolveRequiredScopes(request, validation.sessionId);

  const BearerTokenParseResult bearerToken = parseBearerToken(request.headers);
  if (bearerToken.status != BearerTokenParseStatus::kPresent)
  {
    return unauthorizedResponse(requiredScopes, UnauthorizedChallengeKind::kMissingToken);
  }

  auth::OAuthTokenVerificationRequest verificationRequest;
  verificationRequest.bearerToken = bearerToken.token;
  verificationRequest.expectedAudience = authorization.protectedResourceMetadata.resource;
  verificationRequest.request = makeAuthorizationRequestContext(request, validation.sessionId);
  verificationRequest.requiredScopes = requiredScopes;

  std::optional<auth::OAuthTokenVerificationResult> verified;
  if (pass.verified != nullptr && sameVerificationRequest(pass.verified->request, verificationRequest))
  {
    verified = pass.verified->result;
  }
  else if (pass.verificationRepeated)
  {
    // The request was verified again because its first verification no longer matched it, and
    // the repeated verification does not match it either (the session or the scope resolver
    // keeps changing): it is not repeated once more. Without a verification that matches the
    // request, it is refused as for a verification that could not complete (401 invalid_token).
    verified.reset();
  }
  else if (pass.resume != nullptr)
  {
    // A first pass, or a second pass whose verification no longer matches the request (the
    // session or the scope resolver changed in between) and that can defer the request again.
    FirstPassVerification firstPass = verifyWithoutWaiting(authorization, verificationRequest, pass);
    if (!firstPass.has_value())
    {
      pass.deferred = true;
      return statusResponse(kStatusServiceUnavailable);
    }

    verified = std::move(*firstPass);
  }
  else
  {
    // A caller that cannot be resumed (handleRequest), or a second pass whose verification no
    // longer matches the request and that has no channel to defer it again: wait for the
    // verifier here.
    verified = verifyBlocking(authorization, verificationRequest);
  }

  if (!verified.has_value())
  {
    return unauthorizedResponse(requiredScopes, UnauthorizedChallengeKind::kInvalidToken);
  }

  auth::OAuthTokenVerificationResult verificationResult = std::move(*verified);
  verificationResult.authorizationContext.grantedScopes = sanitizeScopeSet(verificationResult.authorizationContext.grantedScopes);

  if (verificationResult.status == auth::OAuthTokenVerificationStatus::kInvalidToken || !verificationResult.audienceBound
      || verificationResult.authorizationContext.taskIsolationKey.empty())
  {
    return unauthorizedResponse(requiredScopes, UnauthorizedChallengeKind::kInvalidToken);
  }

  const bool missingRequiredScopes = !hasRequiredScopes(verificationResult.authorizationContext.grantedScopes, requiredScopes);
  if (verificationResult.status == auth::OAuthTokenVerificationStatus::kInsufficientScope || missingRequiredScopes)
  {
    return insufficientScopeResponse(requiredScopes);
  }

  validation.authorizationContext = verificationResult.authorizationContext;
  if (request.deferredSettle != nullptr)
  {
    // The request goes on to its handler: stop() now waits for its answer instead of settling it.
    request.deferredSettle->handlerEntered.store(true);
  }
  return std::nullopt;
}

auto StreamableHttpServer::Impl::handleProtectedResourceMetadataRequest(const ServerRequest &request) const -> std::optional<ServerResponse>
{
  if (!options.http.authorization.has_value())
  {
    return std::nullopt;
  }

  const auth::OAuthServerAuthorizationOptions &authorization = *options.http.authorization;
  const bool isRootMetadataPath = request.path == rootMetadataPath;
  const bool isPathMetadataPath = request.path == pathBasedMetadataPath;

  if (!isRootMetadataPath && !isPathMetadataPath)
  {
    return std::nullopt;
  }

  const bool rootPublished = isRootMetadataPath && authorization.metadataPublication.publishAtRootWellKnownUri;
  const bool pathPublished = isPathMetadataPath && authorization.metadataPublication.publishAtPathBasedWellKnownUri;
  if (!rootPublished && !pathPublished)
  {
    return statusResponse(kStatusNotFound);
  }

  if (request.method != ServerRequestMethod::kGet)
  {
    return statusResponse(kStatusMethodNotAllowed);
  }

  return jsonResponse(kStatusOk, protectedResourceMetadataBody);
}

/// Whether a pass over a deferred request may verify it again when the verification it carries
/// no longer matches the request.
enum class RepeatedVerification : std::uint8_t
{
  /// The second pass: it may repeat the verification once.
  kAllowed,
  /// The pass that runs after the repeated verification: it refuses a mismatch instead.
  kSpent,
};

namespace
{
/// The answer a handler gives through its resume on a pass that defers its request again when
/// the handler defers (deferredRequestPass). That answer is a later call of the request's resume
/// only once the pass knows the handler deferred: it is then announced on the settle record and
/// handed to the request's resume. An answer given while the handler still runs waits for that;
/// an answer to a request the pass answered at once, and every answer after the first, is
/// dropped (StreamableRequestResume: only the first call counts).
class ReDeferredAnswer
{
public:
  ReDeferredAnswer(HttpResumeFunction resume, std::shared_ptr<detail::DeferredSettleRecord> settleRecord)
    : resume_(std::move(resume))
    , settleRecord_(std::move(settleRecord))
  {
  }

  /// The handler gave its answer; any thread.
  auto give(HttpResponseContinuation answer) -> void
  {
    if (given_.exchange(true))
    {
      return;
    }

    answer_ = std::move(answer);
    Phase phase = Phase::kHandling;
    if (!phase_.compare_exchange_strong(phase, Phase::kGiven) && phase == Phase::kDeferred)
    {
      deliver();
    }
  }

  /// The pass's handling returned @p response. With one the pass answered the request at once,
  /// and an answer the handler gives is dropped; the response enters the delivery as the
  /// application's answer, so a status 0 does not read as the re-deferral marker. Without one
  /// the handler deferred, and the pass defers the request again: the handler's answer goes on
  /// to the request's resume. Returns the pass's result.
  auto handlerReturned(std::optional<ServerResponse> response) -> ServerResponse
  {
    if (response.has_value())
    {
      phase_.store(Phase::kAnswered);
      return detail::applicationAnswer(std::move(*response));
    }

    if (phase_.exchange(Phase::kDeferred) == Phase::kGiven)
    {
      deliver();
    }
    return detail::reDeferredResult();
  }

private:
  enum class Phase : std::uint8_t
  {
    /// The handler runs.
    kHandling,
    /// The handler gave its answer before the pass learned how the handler ended.
    kGiven,
    /// The handler deferred: an answer goes on to the request's resume.
    kDeferred,
    /// The pass answered the request at once: an answer is dropped.
    kAnswered,
  };

  auto deliver() -> void
  {
    settleRecord_->announcedResumes.fetch_add(1U);
    resume_(std::move(answer_));
  }

  HttpResumeFunction resume_;
  std::shared_ptr<detail::DeferredSettleRecord> settleRecord_;
  std::atomic<bool> given_ {false};
  std::atomic<Phase> phase_ {Phase::kHandling};
  HttpResponseContinuation answer_;
};

}  // namespace

/// The pass that repeats a request deferred by handleRequestDeferrable() once its verification
/// is known. It runs inside the continuation handed to @p resume: on an I/O worker of the
/// request's connection, or on the handler executor when the runtime hops second passes.
///
/// A frame-holding request (the runner's) carries a settle record, which lets the pass defer the
/// request again instead of blocking a thread: it returns detail::reDeferredResult(), which the
/// runtime's wait drops while it keeps standing, and a later resume delivers the answer through
/// the resume chain (first-wins against the cancel-settle at stop and the deadline). The marker
/// travels on the pass's own result, so the wait comes out right whichever of the pass's result
/// and the later answer reaches the connection first. Blocking would hold a thread - and the
/// stopper's own request hold - and a handler that calls stop() from inside would wait for
/// itself. Two things defer again:
///
/// - A verification that no longer matches the request (the session or the scope resolver
///   changed in between) is repeated like a first pass, without waiting, and a pass built with
///   RepeatedVerification::kSpent runs with the new result. That pass does not verify again: a
///   request whose repeated verification does not match it either is refused as for a
///   verification that could not complete (401 invalid_token).
/// - A handler that defers, when the transport wait is server-settleable (the settle record
///   carries a settle resume): the re-established wait then receives the handler's answer through
///   the resume chain (ReDeferredAnswer). stop() waits for that answer: the pass went on to the
///   handler (DeferredSettleRecord::handlerEntered).
///
/// Without that channel the pass waits: for the verifier when the verification no longer
/// matches, and for a handler that defers. A handler that answers at once never defers.
///
/// The pass holds the server weakly: whatever keeps the pass - a verifier or an executor that
/// never completes the verification - must not keep the server, and with it that verifier, alive
/// once the server's last handle is dropped. A pass that finds the server gone answers that the
/// server is shutting down, and so does a pass that runs after the stop path settled its request
/// (DeferredSettleRecord::verifierGate): no handler starts once stop() has answered the request.
template<typename ServerCore>
static auto deferredRequestPass(std::weak_ptr<ServerCore> server, std::shared_ptr<const ServerRequest> request, HttpResumeFunction resume, RepeatedVerification repeat)
  -> DeferredRequestPass
{
  return [server = std::move(server), request = std::move(request), resume = std::move(resume), repeat](const ServerRequest &deferredRequest,
                                                                                                        const DeferredVerification &verified) -> ServerResponse
  {
    if (deferredRequest.deferredSettle != nullptr && deferredRequest.deferredSettle->verifierGate.load())
    {
      return detail::shuttingDownResponse();
    }

    const std::shared_ptr<ServerCore> impl = server.lock();
    if (impl == nullptr)
    {
      return detail::shuttingDownResponse();
    }

    AuthorizationPass pass;
    pass.verified = &verified;
    pass.verificationRepeated = repeat == RepeatedVerification::kSpent;

    // Only built when the request can be deferred again for a repeated verification: the pass
    // that runs after it.
    DeferredRequestPass nextPass;
    if (repeat == RepeatedVerification::kAllowed && deferredRequest.deferredSettle != nullptr)
    {
      nextPass = deferredRequestPass(server, request, resume, RepeatedVerification::kSpent);
      pass.request = &request;
      pass.resume = &resume;
      pass.secondPass = &nextPass;
    }

    // On a pass that can defer the request again, the handler's answer goes on through the
    // session's resume chain; the re-established transport wait receives it on the strand.
    const bool reDeferable =
      deferredRequest.deferredSettle != nullptr && deferredRequest.deferredSettle->serverSettleable && static_cast<bool>(deferredRequest.deferredSettle->settleResume);
    const std::shared_ptr<ReDeferredAnswer> reDeferredAnswer = reDeferable ? std::make_shared<ReDeferredAnswer>(resume, deferredRequest.deferredSettle) : nullptr;
    const auto promise = std::make_shared<std::promise<ServerResponse>>();
    std::future<ServerResponse> answer = promise->get_future();
    const HttpResumeFunction streamableResume = [promise, reDeferredAnswer](HttpResponseContinuation continuation) -> void
    {
      if (reDeferredAnswer != nullptr)
      {
        reDeferredAnswer->give(std::move(continuation));
      }
      else
      {
        try
        {
          promise->set_value(continuation());
        }
        catch (...)
        {
          promise->set_exception(std::current_exception());
        }
      }
    };

    std::optional<ServerResponse> response = impl->handleRequest(deferredRequest, pass, streamableResume);
    if (pass.deferred)
    {
      // The repeated verification waits for the verifier: its resume runs nextPass.
      return detail::reDeferredResult();
    }

    if (reDeferredAnswer != nullptr)
    {
      // An answer at once is the pass's result; a handler that deferred makes the pass defer the
      // request again instead of blocking, and its answer (or the deadline) completes the wait.
      return reDeferredAnswer->handlerReturned(std::move(response));
    }

    if (response.has_value())
    {
      // A route handler's answer enters the delivery here, before the runtime's wait reads the
      // pass's result: an application's status 0 must not read as the re-deferral marker.
      return detail::applicationAnswer(std::move(*response));
    }

    ServerResponse answered = answer.get();
    return answered;
  };
}

auto StreamableHttpServer::handleRequestDeferrable(const std::shared_ptr<const ServerRequest> &request, const HttpResumeFunction &resume) -> std::optional<ServerResponse>
{
  if (!request || !resume)
  {
    throw std::invalid_argument("handleRequestDeferrable requires a request and a resume function");
  }

  // The request runs user code - the scopes resolver, the token verifier, route and request
  // handlers - that may release the last handle of this server: the call holds the state it
  // runs on until it returns.
  const std::shared_ptr<Impl> impl = impl_;
  const DeferredRequestPass secondPass = deferredRequestPass(std::weak_ptr<Impl>(impl), request, resume, RepeatedVerification::kAllowed);
  AuthorizationPass pass;
  pass.request = &request;
  pass.resume = &resume;
  pass.secondPass = &secondPass;
  std::optional<ServerResponse> response = impl->handleRequest(*request, pass, resume);
  if (pass.deferred)
  {
    return std::nullopt;
  }

  return response;
}

}  // namespace mcp::transport::http
