#pragma once

#include <optional>
#include <string>
#include <vector>

#include <mcp/auth/authorization_server_metadata.hpp>
#include <mcp/auth/oauth_client_authentication.hpp>
#include <mcp/auth/oauth_clock.hpp>
#include <mcp/auth/oauth_http_security_policy.hpp>
#include <mcp/auth/oauth_query_parameter.hpp>
#include <mcp/auth/oauth_scope_set.hpp>

namespace mcp::auth
{

/// One token endpoint request for any grant (RFC 6749 section 4, RFC 7523, RFC 8693). The
/// grant supplies `grantType` and `grantParameters`; the SDK adds resource, scope and the
/// client authentication.
struct OAuthTokenRequest
{
  /// Validated metadata of the authorization server: token_endpoint, issuer and the client
  /// authentication capabilities come from here.
  AuthorizationServerMetadata authorizationServerMetadata;
  /// grant_type, for example kGrantTypeClientCredentials.
  std::string grantType;
  /// Grant-specific body parameters, in wire order (assertion, subject_token, audience, ...).
  /// Names the SDK owns (grant_type, resource, scope, client_id, client_secret,
  /// client_assertion, client_assertion_type) are refused.
  std::vector<OAuthQueryParameter> grantParameters;
  /// RFC 8707 resource indicator, sent on every request.
  std::string resource;
  std::optional<OAuthScopeSet> scopes;
  OAuthClientAuthentication client;
  OAuthHttpSecurityPolicy securityPolicy;
  /// Time source for client assertions.
  OAuthClock clock;
};

}  // namespace mcp::auth
