#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>

#include <mcp/auth/client_authentication_method.hpp>
#include <mcp/auth/jose/jws_signer.hpp>

namespace mcp::auth
{

inline constexpr std::chrono::seconds kDefaultClientAssertionLifetime {300};

/// How a confidential client authenticates at a token endpoint (RFC 6749 section 2.3).
struct OAuthClientAuthentication
{
  std::string clientId;
  /// Issuer identifier of the authorization server these credentials are registered with.
  /// Required: a token request whose metadata names another issuer is refused before any
  /// network traffic (MCP "Authorization Server Binding").
  std::string issuer;
  /// Secret for client_secret_basic and client_secret_post.
  std::optional<std::string> clientSecret;
  /// Signing key for private_key_jwt; may be backed by an HSM or KMS.
  std::shared_ptr<const jose::JwsSigner> assertionSigner;
  /// Forces one method. It must still be advertised by the authorization server. When unset
  /// the method is chosen from token_endpoint_auth_methods_supported.
  std::optional<ClientAuthenticationMethod> method;
  /// exp - iat of private_key_jwt assertions.
  std::chrono::seconds assertionLifetime = kDefaultClientAssertionLifetime;
};

}  // namespace mcp::auth
