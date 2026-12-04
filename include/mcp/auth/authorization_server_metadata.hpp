#pragma once

#include <optional>
#include <string>
#include <vector>

namespace mcp::auth
{

struct AuthorizationServerMetadata
{
  /// Issuer identifier exactly as published; discovery uses the document only when it is
  /// identical to the issuer the well-known URL was built from (RFC 8414 section 3.3).
  std::string issuer;
  /// Optional (RFC 8414 section 2): only grants that use the authorization endpoint need it.
  std::optional<std::string> authorizationEndpoint;
  std::optional<std::string> tokenEndpoint;
  std::optional<std::string> registrationEndpoint;
  std::vector<std::string> codeChallengeMethodsSupported;
  bool clientIdMetadataDocumentSupported = false;
  // RFC 9207: the authorization server advertises that authorization responses,
  // including error responses, carry the iss parameter. When true, an
  // authorization response without iss must be rejected.
  bool authorizationResponseIssParameterSupported = false;
  /// token_endpoint_auth_methods_supported; std::nullopt when absent, which RFC 8414
  /// defines as client_secret_basic only.
  std::optional<std::vector<std::string>> tokenEndpointAuthMethodsSupported;
  /// token_endpoint_auth_signing_alg_values_supported; std::nullopt when absent.
  std::optional<std::vector<std::string>> tokenEndpointAuthSigningAlgValuesSupported;
  /// grant_types_supported; std::nullopt when absent.
  std::optional<std::vector<std::string>> grantTypesSupported;
  /// authorization_grant_profiles_supported (advisory); std::nullopt when absent.
  std::optional<std::vector<std::string>> authorizationGrantProfilesSupported;
  /// jwks_uri as published; HTTPS is enforced where the keys are fetched.
  std::optional<std::string> jwksUri;
};

}  // namespace mcp::auth
