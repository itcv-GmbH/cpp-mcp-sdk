#pragma once

#include <optional>
#include <string>

namespace mcp::auth
{

struct LoopbackAuthorizationCode
{
  // Present for successful authorization responses.
  std::string code;
  // Present for OAuth error responses (RFC 6749 section 4.1.2.1), e.g. "access_denied".
  std::optional<std::string> error;
  std::string state;
  // RFC 9207 issuer identifier from the authorization response, present when the
  // authorization server included an iss query parameter.
  std::optional<std::string> iss;
};

}  // namespace mcp::auth
