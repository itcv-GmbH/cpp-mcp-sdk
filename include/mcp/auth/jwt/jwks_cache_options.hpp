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
inline constexpr std::chrono::milliseconds kDefaultJwksFetchTimeout {10000};

/// Configuration of a JwksCache. The cache, throttle and size limits are SDK policy; no RFC
/// sets them (RFC 7517, RFC 8414 and RFC 9068 contain no caching rules).
struct JwksCacheOptions
{
  /// The authorization server's "jwks_uri" (RFC 8414 section 2): https. Plain http only for a
  /// loopback host (localhost, 127.0.0.0/8, [::1]) with `securityPolicy.allowLoopbackHttp`,
  /// meant for local test fixtures; `securityPolicy.requireHttps` cannot relax this.
  std::string jwksUri;

  /// Transport for the GET. Empty uses the SDK's discovery fetcher: HTTPS with certificate
  /// verification, bounded by `fetchTimeout` and `maxDocumentBytes` while it reads. Every
  /// request goes through the discovery security policy below. Like `dnsResolver` and
  /// `clock`, it may run on the refresh executor after the cache is destroyed, so it must
  /// own the state it uses (capture values or shared pointers, never references).
  DiscoveryHttpFetcher httpFetcher;

  /// DNS resolver for the private-address check. Empty uses the system resolver.
  DiscoveryDnsResolver dnsResolver;

  /// HTTPS, same-origin redirects and no private or loopback addresses by default. Its
  /// requestTimeout is replaced by `fetchTimeout`.
  DiscoverySecurityPolicy securityPolicy;

  /// Bounds one retrieval, redirects included: each GET gets the time left as its deadline
  /// (the built-in fetcher enforces it; a custom fetcher receives it as
  /// DiscoveryHttpRequest::timeout) and no GET is sent once it has passed. It is also the
  /// longest a lookup waits for a retrieval in flight before it answers from the cache as
  /// during an outage; a value too large for the clock means no limit. Must be positive.
  std::chrono::milliseconds fetchTimeout = kDefaultJwksFetchTimeout;

  /// Optional executor for retrievals (for example a thread pool's post). When set, no
  /// retrieval runs on a thread that calls resolve(): a set past its refresh interval whose
  /// key is still cached within the maximum age is answered at once and refreshed in the
  /// background, and a lookup that needs the retrieval (no set, unknown key, set past the
  /// maximum age) waits for it at most `fetchTimeout`. When empty, retrievals run inline on
  /// the calling thread. A task the executor drops ends the retrieval as failed. The cache
  /// destroys the executor in its destructor, on the destroying thread (so not on one of the
  /// executor's threads unless the cache's owner lets go there); a task already handed over
  /// may still run afterwards.
  std::function<void(std::function<void()>)> refreshExecutor;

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
