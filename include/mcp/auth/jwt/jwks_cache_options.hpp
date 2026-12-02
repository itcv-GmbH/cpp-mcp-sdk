#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <string>

#include <mcp/auth/discovery_http_types.hpp>
#include <mcp/auth/discovery_security_policy.hpp>
#include <mcp/auth/jwt/key_set.hpp>

namespace mcp::auth::jwt
{

inline constexpr std::size_t kDefaultMaxJwksDocumentBytes = 65536U;
inline constexpr std::chrono::seconds kDefaultJwksRefreshInterval {600};
inline constexpr std::chrono::seconds kDefaultJwksMaximumAge {3600};
inline constexpr std::chrono::seconds kDefaultJwksMinimumFetchInterval {30};

/// Configuration of a JwksCache. The cache, throttle and size limits are SDK policy; no RFC
/// sets them (RFC 7517, RFC 8414 and RFC 9068 contain no caching rules).
struct JwksCacheOptions
{
  /// The authorization server's "jwks_uri" (RFC 8414 section 2). HTTPS is required unless
  /// `securityPolicy.allowLoopbackHttp` is set for a loopback host or
  /// `securityPolicy.requireHttps` is cleared; both are meant for local test fixtures only.
  std::string jwksUri;

  /// Transport for the GET. Empty uses the SDK's discovery fetcher: HTTPS with certificate
  /// verification. Every request goes through the discovery security policy below.
  DiscoveryHttpFetcher httpFetcher;

  /// DNS resolver for the private-address check. Empty uses the system resolver.
  DiscoveryDnsResolver dnsResolver;

  /// HTTPS, same-origin redirects and no private or loopback addresses by default.
  DiscoverySecurityPolicy securityPolicy;

  /// A cached key set older than this is refreshed before its next use.
  std::chrono::seconds refreshInterval = kDefaultJwksRefreshInterval;

  /// While the endpoint is unreachable, a cached key set keeps verifying until it is this old
  /// (measured from its last successful retrieval); after that every token is refused until a
  /// retrieval succeeds. Must not be shorter than `refreshInterval`.
  std::chrono::seconds maximumAge = kDefaultJwksMaximumAge;

  /// Minimum spacing between two retrieval attempts. It bounds refetches for unknown "kid"
  /// values to one per interval and spaces out retries while the endpoint is unreachable.
  std::chrono::seconds minimumFetchInterval = kDefaultJwksMinimumFetchInterval;

  /// Response bodies larger than this are refused.
  std::size_t maxDocumentBytes = kDefaultMaxJwksDocumentBytes;

  /// Documents with more JWKs than this are refused.
  std::size_t maxKeys = kDefaultMaxJwkSetMembers;

  /// Monotonic clock for cache ages. Empty means std::chrono::steady_clock::now.
  std::function<std::chrono::steady_clock::time_point()> clock;
};

}  // namespace mcp::auth::jwt
