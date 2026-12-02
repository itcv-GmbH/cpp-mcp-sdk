#pragma once

#include <cstddef>

namespace mcp::auth
{

struct OAuthHttpSecurityPolicy
{
  bool requireHttps = true;
  /// Accepts plain http for a loopback host (localhost, 127.0.0.0/8, [::1]) although
  /// requireHttps is true, for local harnesses such as the MCP conformance suite. Off by
  /// default; every other host still needs HTTPS.
  bool allowLoopbackHttp = false;
  bool requireSameOriginRedirects = true;
  std::size_t maxRedirects = 2;
};

}  // namespace mcp::auth
