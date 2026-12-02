#pragma once

#include <mcp/auth/authorization_server_metadata.hpp>
#include <mcp/auth/enterprise_identity_assertion.hpp>
#include <mcp/auth/oauth_client_authentication.hpp>
#include <mcp/auth/oauth_resource_authorization_options.hpp>

namespace mcp::auth
{

struct EnterpriseManagedAuthorizationOptions
{
  /// The MCP endpoint, the client's credentials at the resource authorization server (used
  /// to authenticate the jwt-bearer request), scopes and the HTTP plumbing. Scopes are
  /// requested from the IdP; the resource authorization server reads them from the ID-JAG.
  OAuthResourceAuthorizationOptions resourceAuthorization;
  /// The enterprise IdP: `issuer` and `token_endpoint` at least. Its
  /// token_endpoint_auth_methods_supported decides how identityProviderClient authenticates
  /// (absent means client_secret_basic; list "none" for a public client).
  AuthorizationServerMetadata identityProvider;
  /// The client's registration at the IdP. An empty `issuer` is taken from identityProvider.
  /// Without secret or signer the client sends only its client_id (method "none").
  OAuthClientAuthentication identityProviderClient;
  /// Supplies the identity assertion from the application's single sign-on.
  EnterpriseIdentityAssertionCallback identityAssertion;
};

}  // namespace mcp::auth
