#pragma once

#include <string>
#include <vector>

#include <mcp/auth/authorization_server_metadata.hpp>
#include <mcp/auth/oauth_query_parameter.hpp>

namespace mcp::auth
{

struct OAuthTokenExchangeRequest
{
  AuthorizationServerMetadata authorizationServerMetadata;
  std::string clientId;
  std::string redirectUri;
  std::string authorizationCode;
  std::string codeVerifier;
  std::string resource;
  // RFC 9207 iss value observed in the authorization response, when present.
  // Validated against the recorded authorization server issuer before the code
  // is transmitted to the token endpoint.
  std::optional<std::string> authorizationResponseIss;
  std::vector<OAuthQueryParameter> additionalParameters;
};

}  // namespace mcp::auth
