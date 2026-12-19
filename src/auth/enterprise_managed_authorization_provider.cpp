#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "mcp/auth/enterprise_managed_authorization_provider.hpp"

#include "mcp/auth/access_token_provider.hpp"
#include "mcp/auth/access_token_rejection.hpp"
#include "mcp/auth/authorization_server_metadata.hpp"
#include "mcp/auth/client_authentication_method.hpp"
#include "mcp/auth/detail/resource_authorization_session.hpp"
#include "mcp/auth/detail/token_endpoint_policy.hpp"
#include "mcp/auth/enterprise_authorization_error.hpp"
#include "mcp/auth/enterprise_identity_assertion.hpp"
#include "mcp/auth/enterprise_managed_authorization_options.hpp"
#include "mcp/auth/enterprise_subject_token_type.hpp"
#include "mcp/auth/oauth_client_error.hpp"
#include "mcp/auth/oauth_client_error_code.hpp"
#include "mcp/auth/oauth_clock.hpp"
#include "mcp/auth/oauth_http_security_policy.hpp"
#include "mcp/auth/oauth_query_parameter.hpp"
#include "mcp/auth/oauth_resource_authorization_options.hpp"
#include "mcp/auth/oauth_scope_set.hpp"
#include "mcp/auth/oauth_token_endpoint.hpp"
#include "mcp/auth/oauth_token_error_response.hpp"
#include "mcp/auth/oauth_token_request.hpp"
#include "mcp/auth/oauth_token_result.hpp"
#include "mcp/auth/oauth_token_success.hpp"
#include "mcp/detail/ascii.hpp"
#include "mcp/detail/cancel_source.hpp"
#include "mcp/detail/url.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace)

namespace mcp::auth
{
namespace
{

using GrantTarget = detail::ResourceAuthorizationSession::GrantTarget;

constexpr std::string_view kFlowName = "Enterprise-managed authorization";
/// RFC 8693 section 2.2.1: the issued token is not an access token.
constexpr std::string_view kTokenTypeNotApplicable = "N_A";
constexpr std::string_view kErrorInvalidGrant = "invalid_grant";
constexpr std::string_view kErrorInvalidTarget = "invalid_target";
constexpr std::string_view kErrorAccessDenied = "access_denied";

auto currentTime(const OAuthClock &clock) -> std::chrono::system_clock::time_point
{
  return clock ? clock() : std::chrono::system_clock::now();
}

/// Adds a non-negative second count to a system_clock::time_point, clamping at time_point::max()
/// without signed duration overflow on any clock tick resolution (ns, us, 100ns).
auto saturatingAddNonNegativeSeconds(std::chrono::system_clock::time_point base, std::chrono::seconds delta) noexcept -> std::chrono::system_clock::time_point
{
  using Duration = std::chrono::system_clock::duration;
  using TimePoint = std::chrono::system_clock::time_point;

  if (delta <= std::chrono::seconds::zero())
  {
    return base;
  }

  constexpr auto kMaxRepresentableSeconds = std::chrono::duration_cast<std::chrono::seconds>(Duration::max());
  const Duration baseTicks = base.time_since_epoch();
  if (baseTicks >= Duration::zero())
  {
    const Duration room = Duration::max() - baseTicks;
    if (delta > std::chrono::duration_cast<std::chrono::seconds>(room))
    {
      return TimePoint::max();
    }

    return TimePoint(baseTicks + std::chrono::duration_cast<Duration>(delta));
  }

  if (delta <= kMaxRepresentableSeconds)
  {
    return TimePoint(baseTicks + std::chrono::duration_cast<Duration>(delta));
  }

  const auto stepTicks = std::chrono::duration_cast<Duration>(kMaxRepresentableSeconds);
  const Duration shifted = baseTicks + stepTicks;
  const std::chrono::seconds remaining = delta - kMaxRepresentableSeconds;
  if (shifted < Duration::zero())
  {
    if (remaining > kMaxRepresentableSeconds)
    {
      return TimePoint::max();
    }

    return TimePoint(shifted + std::chrono::duration_cast<Duration>(remaining));
  }

  const Duration room = Duration::max() - shifted;
  if (remaining > std::chrono::duration_cast<std::chrono::seconds>(room))
  {
    return TimePoint::max();
  }

  return TimePoint(shifted + std::chrono::duration_cast<Duration>(remaining));
}

auto computeReuseUntil(std::chrono::system_clock::time_point now, std::chrono::seconds expiresIn, std::chrono::seconds refreshMargin) noexcept
  -> std::chrono::system_clock::time_point
{
  if (expiresIn <= std::chrono::seconds::zero())
  {
    return now;
  }

  constexpr std::int64_t kHalfDivisor = 2;
  const std::chrono::seconds clampedMargin = (std::max)(std::chrono::seconds::zero(), refreshMargin);
  const std::chrono::seconds effectiveMargin = (std::min)(clampedMargin, expiresIn / kHalfDivisor);
  const std::chrono::seconds effectiveLifetime = expiresIn - effectiveMargin;
  return saturatingAddNonNegativeSeconds(now, effectiveLifetime);
}

auto validateTokenEndpoint(const AuthorizationServerMetadata &metadata,
                           const OAuthHttpSecurityPolicy &policy,
                           detail::TokenEndpointHostCheckMode hostCheckMode,
                           const mcp::detail::CancelToken &stop) -> void
{
  if (!metadata.tokenEndpoint.has_value())
  {
    throw OAuthClientError(OAuthClientErrorCode::kMetadataValidation, "Authorization server metadata does not include token_endpoint");
  }

  const std::string_view endpointText = *metadata.tokenEndpoint;
  if (endpointText.empty() || mcp::detail::containsAsciiWhitespaceOrControl(endpointText))
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "token_endpoint must be non-empty and contain no whitespace or control characters");
  }

  if (endpointText.find('#') != std::string_view::npos)
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "token_endpoint must not include a fragment");
  }

  const std::optional<mcp::detail::ParsedAbsoluteUrl> parsed = mcp::detail::parseAbsoluteUrl(endpointText);
  if (!parsed.has_value() || parsed->host.empty())
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "token_endpoint must be an absolute URL");
  }

  const bool loopbackHttp = policy.allowLoopbackHttp && parsed->scheme == "http" && mcp::detail::isLoopbackHost(parsed->host);
  const bool allowedScheme = parsed->scheme == "https" || (parsed->scheme == "http" && (!policy.requireHttps || loopbackHttp));
  if (!allowedScheme)
  {
    throw OAuthClientError(OAuthClientErrorCode::kSecurityPolicyViolation, "token_endpoint must use HTTPS");
  }

  detail::validateTokenEndpointHost(parsed->host, policy, hostCheckMode, stop);
}

auto validateResourceGrantTarget(const GrantTarget &target, const OAuthResourceAuthorizationOptions &options) -> void
{
  validateTokenEndpoint(target.authorizationServer, options.tokenEndpointSecurityPolicy, target.tokenEndpointHostCheckMode, target.stop);
  const ClientAuthenticationMethod method = selectClientAuthenticationMethod(target.authorizationServer, target.client);
  if (method == ClientAuthenticationMethod::kPrivateKeyJwt && target.client.assertionLifetime <= std::chrono::seconds::zero())
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "Client assertion lifetime must be positive");
  }
}

auto sameScopes(const std::optional<OAuthScopeSet> &left, const std::optional<OAuthScopeSet> &right) -> bool
{
  if (left.has_value() != right.has_value())
  {
    return false;
  }

  return !left.has_value() || left->values == right->values;
}

/// invalid_target and access_denied are the ID-JAG draft-06 refusals; both also exist for
/// any token request (RFC 8707, RFC 6749).
auto exchangeErrorReason(std::string_view error) -> EnterpriseAuthorizationErrorCode
{
  if (error == kErrorInvalidTarget)
  {
    return EnterpriseAuthorizationErrorCode::kInvalidTarget;
  }

  if (error == kErrorAccessDenied)
  {
    return EnterpriseAuthorizationErrorCode::kAccessDenied;
  }

  return EnterpriseAuthorizationErrorCode::kTokenExchangeRejected;
}

auto accessTokenErrorReason(std::string_view error) -> EnterpriseAuthorizationErrorCode
{
  if (error == kErrorInvalidGrant)
  {
    return EnterpriseAuthorizationErrorCode::kInvalidGrant;
  }

  if (error == kErrorInvalidTarget)
  {
    return EnterpriseAuthorizationErrorCode::kInvalidTarget;
  }

  if (error == kErrorAccessDenied)
  {
    return EnterpriseAuthorizationErrorCode::kAccessDenied;
  }

  return EnterpriseAuthorizationErrorCode::kAccessTokenRequestRejected;
}

auto baseErrorCode(EnterpriseAuthorizationErrorCode reason) -> OAuthClientErrorCode
{
  switch (reason)
  {
    case EnterpriseAuthorizationErrorCode::kIdentityAssertionUnavailable:
      return OAuthClientErrorCode::kInvalidInput;
    case EnterpriseAuthorizationErrorCode::kInvalidTokenExchangeResponse:
      return OAuthClientErrorCode::kInvalidTokenResponse;
    case EnterpriseAuthorizationErrorCode::kTokenExchangeRejected:
    case EnterpriseAuthorizationErrorCode::kInvalidTarget:
    case EnterpriseAuthorizationErrorCode::kAccessDenied:
    case EnterpriseAuthorizationErrorCode::kInvalidGrant:
    case EnterpriseAuthorizationErrorCode::kAccessTokenRequestRejected:
      break;
  }

  return OAuthClientErrorCode::kTokenEndpointError;
}

auto describeReason(EnterpriseAuthorizationErrorCode reason) -> std::string_view
{
  switch (reason)
  {
    case EnterpriseAuthorizationErrorCode::kIdentityAssertionUnavailable:
      return "the identity assertion callback supplied no subject token";
    case EnterpriseAuthorizationErrorCode::kInvalidTokenExchangeResponse:
      return "the IdP token exchange response is not an ID-JAG (issued_token_type id-jag and token_type N_A required)";
    case EnterpriseAuthorizationErrorCode::kTokenExchangeRejected:
      return "the IdP refused the token exchange";
    case EnterpriseAuthorizationErrorCode::kInvalidTarget:
      return "the requested audience or resource was refused";
    case EnterpriseAuthorizationErrorCode::kAccessDenied:
      return "policy denied access";
    case EnterpriseAuthorizationErrorCode::kInvalidGrant:
      return "the resource authorization server refused the ID-JAG";
    case EnterpriseAuthorizationErrorCode::kAccessTokenRequestRejected:
      return "the resource authorization server refused the jwt-bearer request";
  }

  return "unknown failure";
}

/// Fixed text plus the server's error code and status: never a token, assertion or secret.
auto describeError(EnterpriseAuthorizationErrorCode reason, const std::optional<OAuthTokenErrorResponse> &response) -> std::string
{
  std::string message = std::string(kFlowName) + " failed: " + std::string(describeReason(reason));
  if (response.has_value())
  {
    message += " ('" + response->error + "', HTTP " + std::to_string(response->statusCode) + ")";
  }

  return message;
}

/// An ID-JAG and what it was issued for. The assertion is a credential: never logged.
struct IdentityGrant
{
  std::string assertion;
  std::string audience;
  std::string resource;
  std::optional<OAuthScopeSet> scopes;
  /// Last moment the grant is presented again; std::nullopt when the IdP gave no lifetime.
  std::optional<std::chrono::system_clock::time_point> reuseUntil;
};

auto requireOptions(EnterpriseManagedAuthorizationOptions options) -> EnterpriseManagedAuthorizationOptions
{
  if (!options.identityAssertion)
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, std::string(kFlowName) + " requires an identity assertion callback; the SDK performs no single sign-on");
  }

  if (options.identityProvider.issuer.empty() || !options.identityProvider.tokenEndpoint.has_value())
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, std::string(kFlowName) + " requires the IdP issuer and token endpoint");
  }

  if (options.identityProviderClient.clientId.empty())
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, std::string(kFlowName) + " requires the client_id registered with the IdP");
  }

  if (options.identityProviderClient.issuer.empty())
  {
    options.identityProviderClient.issuer = options.identityProvider.issuer;
  }
  else if (options.identityProviderClient.issuer != options.identityProvider.issuer)
  {
    throw OAuthClientError(OAuthClientErrorCode::kSecurityPolicyViolation,
                           std::string(kFlowName) + ": the IdP client credentials are bound to another issuer than the configured IdP");
  }

  return options;
}

}  // namespace

EnterpriseAuthorizationError::EnterpriseAuthorizationError(EnterpriseAuthorizationErrorCode reason, std::optional<OAuthTokenErrorResponse> response)
  : OAuthClientError(baseErrorCode(reason), describeError(reason, response))
  , reason_(reason)
  , response_(std::move(response))
{
}

auto EnterpriseAuthorizationError::reason() const noexcept -> EnterpriseAuthorizationErrorCode
{
  return reason_;
}

auto EnterpriseAuthorizationError::response() const noexcept -> const std::optional<OAuthTokenErrorResponse> &
{
  return response_;
}

namespace
{

/// The grant's state. The session stores the grant closure, and the closure owns this state, so
/// a token acquisition in flight keeps it alive after its provider is gone.
struct EnterpriseGrant
{
  explicit EnterpriseGrant(EnterpriseManagedAuthorizationOptions options)
    : identity(std::move(options))
  {
  }

  /// One access token: present the cached ID-JAG while it may be reused, else (or when it is
  /// refused) obtain a fresh one, at most once per acquisition. Refresh tokens are never used.
  auto acquire(const GrantTarget &target, const OAuthResourceAuthorizationOptions &options) -> OAuthTokenResult
  {
    // The jwt-bearer request must target a policy-compliant token endpoint and authenticate as
    // registered with the resource authorization server: refuse before the IdP ever sees the
    // subject token.
    validateResourceGrantTarget(target, options);

    const std::chrono::system_clock::time_point now = currentTime(options.clock);
    std::optional<IdentityGrant> cachedGrant;
    {
      const std::scoped_lock lock(grantMutex);
      if (grant.has_value() && reusable(*grant, target, now))
      {
        cachedGrant = *grant;
      }
    }

    if (cachedGrant.has_value())
    {
      OAuthTokenResult result = presentGrant(target, options, cachedGrant->assertion);
      if (!isInvalidGrant(result))
      {
        return requireSuccess(std::move(result));
      }

      const std::scoped_lock lock(grantMutex);
      if (grant.has_value() && grant->assertion == cachedGrant->assertion)
      {
        grant.reset();
      }
    }

    const IdentityGrant freshGrant = exchangeIdentityAssertion(target, options, now);
    {
      const std::scoped_lock lock(grantMutex);
      grant = freshGrant;
    }

    OAuthTokenResult result = presentGrant(target, options, freshGrant.assertion);
    if (isInvalidGrant(result))
    {
      const std::scoped_lock lock(grantMutex);
      if (grant.has_value() && grant->assertion == freshGrant.assertion)
      {
        grant.reset();
      }
    }

    return requireSuccess(std::move(result));
  }

  static auto reusable(const IdentityGrant &cached, const GrantTarget &target, std::chrono::system_clock::time_point now) -> bool
  {
    return cached.audience == target.authorizationServer.issuer && cached.resource == target.resource && sameScopes(cached.scopes, target.scopes)
      && (!cached.reuseUntil.has_value() || now < *cached.reuseUntil);
  }

  static auto isInvalidGrant(const OAuthTokenResult &result) -> bool
  {
    const auto *error = std::get_if<OAuthTokenErrorResponse>(&result);
    return error != nullptr && error->error == kErrorInvalidGrant;
  }

  static auto requireSuccess(OAuthTokenResult result) -> OAuthTokenResult
  {
    if (const auto *error = std::get_if<OAuthTokenErrorResponse>(&result); error != nullptr)
    {
      throw EnterpriseAuthorizationError(accessTokenErrorReason(error->error), *error);
    }

    return result;
  }

  /// RFC 8693 token exchange at the IdP for an ID-JAG (ID-JAG draft-04 section 4.3).
  auto exchangeIdentityAssertion(const GrantTarget &target, const OAuthResourceAuthorizationOptions &options, std::chrono::system_clock::time_point now) const -> IdentityGrant
  {
    validateTokenEndpoint(identity.identityProvider, options.tokenEndpointSecurityPolicy, target.tokenEndpointHostCheckMode, target.stop);
    EnterpriseIdentityAssertion assertion = identity.identityAssertion();
    if (assertion.subjectToken.empty())
    {
      throw EnterpriseAuthorizationError(EnterpriseAuthorizationErrorCode::kIdentityAssertionUnavailable, std::nullopt);
    }

    OAuthTokenRequest request;
    request.authorizationServerMetadata = identity.identityProvider;
    request.grantType = std::string(kGrantTypeTokenExchange);
    request.grantParameters = {
      OAuthQueryParameter {"requested_token_type", std::string(kTokenTypeIdJag)},
      // EMA section 4: audience MUST be the issuer identifier of the resource authorization server.
      OAuthQueryParameter {"audience", target.authorizationServer.issuer},
      OAuthQueryParameter {"subject_token", std::move(assertion.subjectToken)},
      OAuthQueryParameter {"subject_token_type", std::string(enterpriseSubjectTokenTypeUri(assertion.subjectTokenType))},
    };
    // Always sent, although optional in the profile: the ID-JAG then names the MCP server.
    request.resource = target.resource;
    request.scopes = target.scopes;
    request.client = identity.identityProviderClient;
    request.securityPolicy = options.tokenEndpointSecurityPolicy;
    request.clock = options.clock;

    OAuthTokenResult result = detail::requestToken(request, options.tokenHttpExecutor, target.tokenEndpointHostCheckMode, target.stop);
    if (const auto *error = std::get_if<OAuthTokenErrorResponse>(&result); error != nullptr)
    {
      throw EnterpriseAuthorizationError(exchangeErrorReason(error->error), *error);
    }

    auto &success = std::get<OAuthTokenSuccess>(result);
    if (success.issuedTokenType != std::optional<std::string>(kTokenTypeIdJag) || !mcp::detail::equalsIgnoreCaseAscii(success.tokenType, kTokenTypeNotApplicable))
    {
      throw EnterpriseAuthorizationError(EnterpriseAuthorizationErrorCode::kInvalidTokenExchangeResponse, std::nullopt);
    }

    IdentityGrant issued;
    issued.assertion = std::move(success.accessToken);
    issued.audience = target.authorizationServer.issuer;
    issued.resource = target.resource;
    issued.scopes = target.scopes;
    if (success.expiresIn.has_value())
    {
      issued.reuseUntil = computeReuseUntil(now, *success.expiresIn, options.refreshMargin);
    }

    return issued;
  }

  /// RFC 7523 jwt-bearer grant with the ID-JAG at the resource authorization server
  /// (ID-JAG draft-04 section 4.4), authenticated with the resource-side credentials.
  static auto presentGrant(const GrantTarget &target, const OAuthResourceAuthorizationOptions &options, const std::string &assertion) -> OAuthTokenResult
  {
    OAuthTokenRequest request;
    request.authorizationServerMetadata = target.authorizationServer;
    request.grantType = std::string(kGrantTypeJwtBearer);
    request.grantParameters = {OAuthQueryParameter {"assertion", assertion}};
    request.resource = target.resource;
    request.client = target.client;
    request.securityPolicy = options.tokenEndpointSecurityPolicy;
    request.clock = options.clock;
    return detail::requestToken(request, options.tokenHttpExecutor, target.tokenEndpointHostCheckMode, target.stop);
  }

  EnterpriseManagedAuthorizationOptions identity;
  /// Leaf lock over `grant`: held only to copy, compare or replace it, never while a token
  /// request or the identity assertion callback runs.
  std::mutex grantMutex;
  std::optional<IdentityGrant> grant;
};

}  // namespace

struct EnterpriseManagedAuthorizationProvider::Impl
{
  explicit Impl(EnterpriseManagedAuthorizationOptions options)
    : grantState(std::make_shared<EnterpriseGrant>(requireOptions(std::move(options))))
    , session(
        std::move(grantState->identity.resourceAuthorization),
        std::string(kFlowName),
        [state = grantState](const GrantTarget &target, const OAuthResourceAuthorizationOptions &resourceOptions) -> OAuthTokenResult
        { return state->acquire(target, resourceOptions); },
        detail::ResourceAuthorizationSession::AuthorizationServerFallbackPolicy::kPortableClientOnly)
  {
  }

  std::shared_ptr<EnterpriseGrant> grantState;
  detail::ResourceAuthorizationSession session;
};

EnterpriseManagedAuthorizationProvider::EnterpriseManagedAuthorizationProvider(EnterpriseManagedAuthorizationOptions options)
  : impl_(std::make_unique<Impl>(std::move(options)))
{
}

EnterpriseManagedAuthorizationProvider::~EnterpriseManagedAuthorizationProvider() = default;

auto EnterpriseManagedAuthorizationProvider::accessToken() -> std::optional<std::string>
{
  return impl_->session.accessToken();
}

auto EnterpriseManagedAuthorizationProvider::accessTokenWithContext() -> std::optional<TokenWithContext>
{
  return impl_->session.accessTokenWithContext();
}
auto EnterpriseManagedAuthorizationProvider::handleUnauthorized(const AccessTokenRejection &rejection) -> void
{
  impl_->session.handleUnauthorized(rejection);
}

auto EnterpriseManagedAuthorizationProvider::authorizationContext() const -> std::optional<std::string>
{
  return impl_->session.authorizationContext();
}

auto EnterpriseManagedAuthorizationProvider::mcpEndpointUrl() const -> std::string
{
  return impl_->session.options().mcpEndpointUrl;
}

auto EnterpriseManagedAuthorizationProvider::authorizationServerIssuer() const -> std::string
{
  return impl_->session.boundIssuer();
}

}  // namespace mcp::auth

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)
