#pragma once

#include <chrono>
#include <cstddef>
#include <functional>

#include <mcp/auth/discovery_http_types.hpp>
#include <mcp/auth/discovery_security_policy.hpp>

namespace mcp::ext::server_card
{

inline constexpr std::size_t kDefaultMaxServerCardDocumentBytes = std::size_t {1024} * 1024;

struct ServerCardClientOptions
{
  /// Performs each GET (one call per hop; redirects are followed by the
  /// client). Unset: the SDK HTTP client with TLS peer verification.
  auth::DiscoveryHttpFetcher httpFetcher;

  /// Resolves host names for the private-address check. Unset: system DNS.
  auth::DiscoveryDnsResolver dnsResolver;

  /// Applied to every hop: HTTPS, redirect limit, same-origin redirects and
  /// private addresses. With `requireSameOriginRedirects = false` a
  /// cross-origin redirect is followed, but the card's `extensionsInfo` is
  /// then never trusted.
  auth::DiscoverySecurityPolicy securityPolicy;

  /// Largest accepted card or catalog body.
  std::size_t maxDocumentBytes = kDefaultMaxServerCardDocumentBytes;

  /// Clock for `Cache-Control` freshness. Unset: std::chrono::steady_clock.
  std::function<std::chrono::steady_clock::time_point()> clock;
};

}  // namespace mcp::ext::server_card
