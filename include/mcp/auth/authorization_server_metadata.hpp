#pragma once

#include <optional>
#include <string>
#include <vector>

namespace mcp::auth
{

struct AuthorizationServerMetadata
{
  std::string issuer;
  std::optional<std::string> authorizationEndpoint;
  std::optional<std::string> tokenEndpoint;
  std::optional<std::string> registrationEndpoint;
  std::vector<std::string> codeChallengeMethodsSupported;
  bool clientIdMetadataDocumentSupported = false;
  // RFC 9207: the authorization server advertises that authorization responses,
  // including error responses, carry the iss parameter. When true, an
  // authorization response without iss must be rejected.
  bool authorizationResponseIssParameterSupported = false;
};

}  // namespace mcp::auth
