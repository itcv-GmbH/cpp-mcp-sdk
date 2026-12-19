#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>

#include <mcp/auth/discovery_http_types.hpp>
#include <mcp/auth/discovery_security_policy.hpp>
#include <mcp/auth/jwt/key_set.hpp>
#include <mcp/runtime/runtime.hpp>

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
  /// `clock`, it runs on the thread of a retrieval (see `refreshExecutor`), possibly after the
  /// cache is destroyed, so it must own the state it uses (capture values or shared pointers,
  /// never references).
  DiscoveryHttpFetcher httpFetcher;

  /// DNS resolver for the private-address check. Empty uses the system resolver.
  DiscoveryDnsResolver dnsResolver;

  /// HTTPS, same-origin redirects and no private or loopback addresses by default. Its
  /// requestTimeout is replaced by `fetchTimeout`.
  DiscoverySecurityPolicy securityPolicy;

  /// Bounds one retrieval, redirects included: each GET gets the time left as its deadline
  /// (the built-in fetcher enforces it; a custom fetcher receives it as
  /// DiscoveryHttpRequest::timeout) and no GET is sent once it has passed. At that deadline the
  /// lookups still waiting for the retrieval are answered from the cache as during an outage,
  /// whether or not the retrieval has ended or even started; no other retrieval starts before
  /// it has ended. A value too large for the clock means no limit; JwksCache::resolve() must
  /// then not be called on a thread of `refreshExecutor` (see there). Must be positive.
  std::chrono::milliseconds fetchTimeout = kDefaultJwksFetchTimeout;

  /// Optional executor for retrievals (for example a thread pool's post). When set, every
  /// retrieval is handed to it, and a set past its refresh interval whose key is still cached
  /// within the maximum age is answered at once and refreshed in the background; a lookup that
  /// needs the retrieval (no set, unknown key, set past the maximum age) waits for it at most
  /// `fetchTimeout`. When empty, a JwksCache::resolve() call runs a retrieval it needs that has
  /// not started on its own thread, a retrieval that JwksCache::resolveAsync() begins is queued
  /// on the blocking executor of `runtime`, and a set past its refresh interval is refreshed
  /// before use. A task the executor drops or refuses ends the retrieval as failed; a task
  /// already handed over may still run after the cache is destroyed. The cache destroys the
  /// executor on the thread that destroys the cache (or on the thread of a lookup still handing
  /// a retrieval over at that moment). With an executor that owns its threads (a pool) that
  /// must not be one of them: a lookup callback that a retrieval answers runs on such a thread,
  /// and must not release the cache's last owner there. A JwksCache::resolve() call must not be
  /// made on one of its threads when `fetchTimeout` has no limit: the retrieval it waits for is
  /// queued on this executor behind the call itself, and the call may never return.
  std::function<void(std::function<void()>)> refreshExecutor;

  /// Runs the retrievals that JwksCache::resolveAsync() begins when there is no
  /// `refreshExecutor` (its blocking executor; a resolve() call may take over one that has not
  /// started there) and keeps the `fetchTimeout` deadline of every retrieval (its I/O
  /// executor; the lookups a deadline answers are called back on its handler executor). It
  /// does not run the built-in fetcher's HTTP exchange or the system name resolution: these
  /// use runtime::Runtime::shared() whatever is set here. Empty uses
  /// runtime::Runtime::shared(). The cache keeps it until it is destroyed; a retrieval still
  /// queued on it or a pending deadline does not keep it alive, so the last owner of a manual
  /// runtime nobody drives can let it go, and the lookups still waiting are then answered as
  /// during an outage.
  std::shared_ptr<runtime::Runtime> runtime;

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
