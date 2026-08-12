#pragma once

#include <optional>
#include <string>
#include <vector>

#include <mcp/auth/client_authentication_method.hpp>

namespace mcp::auth
{

struct PreRegisteredClientConfiguration
{
  std::string clientId;
  std::vector<std::string> redirectUris;
  ClientAuthenticationMethod authenticationMethod = ClientAuthenticationMethod::kNone;
  std::optional<std::string> clientSecret;
  // Issuer of the authorization server these credentials were registered with.
  // When set and non-empty, registration resolution rejects the configuration if
  // it does not match the authorization server indicated by protected resource
  // metadata, so credentials are never silently reused across authorization servers.
  std::optional<std::string> authorizationServerIssuer;
};

}  // namespace mcp::auth
