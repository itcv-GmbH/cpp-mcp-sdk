#pragma once

#include <cstddef>

namespace mcp::auth
{

struct DiscoverySecurityPolicy
{
  bool requireHttps = true;
  /// Accepts plain http for a loopback host (localhost, 127.0.0.0/8, [::1]) although
  /// requireHttps is true, and exempts exactly those hosts from the private-address block,
  /// for local harnesses such as the MCP conformance suite. Off by default.
  bool allowLoopbackHttp = false;
  bool requireSameOriginRedirects = true;
  bool allowPrivateAndLocalAddresses = false;
  std::size_t maxRedirects = 4;
};

}  // namespace mcp::auth
