#pragma once

#include <cstddef>

#include <mcp/auth/discovery_http_types.hpp>

namespace mcp::auth
{

struct OAuthHttpSecurityPolicy
{
  bool requireHttps = true;
  /// Accepts plain http for a loopback host (localhost, 127.0.0.0/8, [::1]) although
  /// requireHttps is true, and exempts exactly those hosts from the private-address block,
  /// for local harnesses such as the MCP conformance suite. Off by default; every other
  /// host still needs HTTPS and a public address.
  bool allowLoopbackHttp = false;
  /// Retained for compatibility; cross-origin redirects on token requests are always
  /// refused regardless of this setting because token requests carry client credentials,
  /// grants, or assertions bound to the authorization server origin.
  bool requireSameOriginRedirects = true;
  std::size_t maxRedirects = 2;
  /// Allows token endpoint hosts that are (or resolve to) private, loopback, link-local,
  /// or other non-public IP addresses. Off by default; enable explicitly when the
  /// authorization server runs on a private network.
  bool allowPrivateAndLocalAddresses = false;
  /// Optional DNS resolver used for token endpoint SSRF address validation and by the
  /// built-in token HTTP executor at connect time. When unset, system DNS is used; a lookup
  /// for the address validation ends after 30 seconds at most (for a client registration,
  /// after ResolveClientRegistrationRequest::requestTimeout).
  DiscoveryDnsResolver dnsResolver;
};

}  // namespace mcp::auth
