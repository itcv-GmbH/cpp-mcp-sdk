#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "mcp/auth/enterprise_managed_authorization_provider.hpp"

#include "mcp/auth/access_token_rejection.hpp"
#include "mcp/auth/detail/resource_authorization_session.hpp"
#include "mcp/auth/enterprise_authorization_error.hpp"
#include "mcp/auth/enterprise_identity_assertion.hpp"
#include "mcp/auth/enterprise_managed_authorization_options.hpp"
#include "mcp/auth/enterprise_subject_token_type.hpp"
#include "mcp/auth/oauth_client_error.hpp"
#include "mcp/auth/oauth_client_error_code.hpp"
#include "mcp/auth/oauth_clock.hpp"
#include "mcp/auth/oauth_query_parameter.hpp"
#include "mcp/auth/oauth_resource_authorization_options.hpp"
#include "mcp/auth/oauth_scope_set.hpp"
#include "mcp/auth/oauth_token_endpoint.hpp"
#include "mcp/auth/oauth_token_error_response.hpp"
#include "mcp/auth/oauth_token_request.hpp"
#include "mcp/auth/oauth_token_result.hpp"
#include "mcp/auth/oauth_token_success.hpp"
#include "mcp/detail/ascii.hpp"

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

struct EnterpriseManagedAuthorizationProvider::Impl
{
  explicit Impl(EnterpriseManagedAuthorizationOptions options)
    : identity(requireOptions(std::move(options)))
    , session(std::move(identity.resourceAuthorization),
              std::string(kFlowName),
              [this](const GrantTarget &target, const OAuthResourceAuthorizationOptions &resourceOptions) -> OAuthTokenResult { return acquire(target, resourceOptions); })
  {
  }

  /// One access token: present the cached ID-JAG while it may be reused, else (or when it is
  /// refused) obtain a fresh one, at most once per acquisition. Refresh tokens are never used.
  auto acquire(const GrantTarget &target, const OAuthResourceAuthorizationOptions &options) -> OAuthTokenResult
  {
    // The jwt-bearer request must authenticate as registered with the resource authorization
    // server: refuse before the IdP ever sees the subject token.
    static_cast<void>(selectClientAuthenticationMethod(target.authorizationServer, target.client));

    const std::scoped_lock lock(grantMutex);
    const std::chrono::system_clock::time_point now = currentTime(options.clock);
    if (grant.has_value() && reusable(*grant, target, now))
    {
      OAuthTokenResult result = presentGrant(target, options, grant->assertion);
      if (!isInvalidGrant(result))
      {
        return requireSuccess(std::move(result));
      }

      grant.reset();
    }

    grant = exchangeIdentityAssertion(target, options, now);
    OAuthTokenResult result = presentGrant(target, options, grant->assertion);
    if (isInvalidGrant(result))
    {
      grant.reset();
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

    OAuthTokenResult result = requestToken(request, options.tokenHttpExecutor);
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
      const std::chrono::seconds margin = std::min(options.refreshMargin, *success.expiresIn / 2);
      issued.reuseUntil = now + *success.expiresIn - margin;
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
    return requestToken(request, options.tokenHttpExecutor);
  }

  EnterpriseManagedAuthorizationOptions identity;
  std::mutex grantMutex;
  std::optional<IdentityGrant> grant;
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
