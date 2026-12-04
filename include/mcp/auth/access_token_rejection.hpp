#pragma once

#include <optional>
#include <string>
#include <vector>

namespace mcp::auth
{

/// A protected resource answered HTTP 401.
struct AccessTokenRejection
{
  /// The token the rejected request carried; std::nullopt when it carried none.
  std::optional<std::string> rejectedToken;
  /// WWW-Authenticate values of the 401 response (untrusted peer data).
  std::vector<std::string> wwwAuthenticate;
};

}  // namespace mcp::auth
