#pragma once

#include <chrono>
#include <cstddef>

namespace mcp::auth
{

inline constexpr std::chrono::milliseconds kDefaultDiscoveryRequestTimeout {30000};

struct DiscoverySecurityPolicy
{
  bool requireHttps = true;
  /// Accepts plain http for a loopback host (localhost, 127.0.0.0/8, [::1]) although
  /// requireHttps is true, and exempts exactly those hosts from the private-address block,
  /// for local harnesses such as the MCP conformance suite. Off by default.
  /// discoverAuthorizationMetadata honours it only when the MCP endpoint is itself a loopback
  /// host.
  bool allowLoopbackHttp = false;
  bool requireSameOriginRedirects = true;
  bool allowPrivateAndLocalAddresses = false;
  std::size_t maxRedirects = 4;
  /// Deadline of each discovery retrieval, redirects included, from the first connection to
  /// the last body byte. Every hop is sent with the time left, which the built-in fetcher
  /// enforces and a custom fetcher receives as DiscoveryHttpRequest::timeout; no hop is sent
  /// once it has passed. The system DNS check of a hop that a custom fetcher sends counts
  /// against it as well. Zero disables it.
  std::chrono::milliseconds requestTimeout = kDefaultDiscoveryRequestTimeout;
};

}  // namespace mcp::auth
