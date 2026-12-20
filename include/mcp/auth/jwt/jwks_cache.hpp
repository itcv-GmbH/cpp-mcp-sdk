#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <mcp/auth/jose/jws_algorithm.hpp>
#include <mcp/auth/jwt/jwks_cache_options.hpp>
#include <mcp/auth/jwt/key_resolution.hpp>
#include <mcp/export.hpp>

namespace mcp::auth::jwt
{

/// Receives the answer of a key lookup that had to wait for a retrieval.
using KeyResolutionCallback = std::function<void(KeyResolution)>;

/// Retrieves and caches an authorization server's JWK Set. Thread-safe.
///
/// Where retrievals run:
/// - With a `refreshExecutor`, every retrieval is handed to it; the thread of a lookup runs
///   none (unless the executor runs its task inline).
/// - Without one, a resolve() call that needs a retrieval which has not started runs it on its
///   own thread: one the call begins, or one that resolveAsync() has queued and no thread has
///   taken up yet. A retrieval that resolveAsync() begins is queued on the blocking executor
///   of the options' `runtime` and runs there unless a resolve() call takes it first.
///   resolveAsync() never runs one on its caller's thread.
///
/// One retrieval runs at a time. Each gets `fetchTimeout`: at that deadline the lookups still
/// waiting for it are answered as during an outage, also when the executor never runs the task
/// or a custom fetcher ignores its timeout. A retrieval that overruns its deadline stays the one
/// in flight until it ends: no second one starts meanwhile, and lookups answer from the cache
/// without waiting.
///
/// Refresh rules:
/// - The first lookup retrieves the set. A set older than `refreshInterval` is refreshed
///   before use (with a refresh executor: in the background while its key is still cached).
/// - A lookup that finds no key retrieves the set once more, unless a retrieval started less
///   than `minimumFetchInterval` ago (at most one refetch per interval for unknown keys).
/// - A failed retrieval (network, policy, deadline, status other than 200, oversize or
///   unusable document, a throwing clock) keeps the cached set. So does a retrieval still
///   running after `fetchTimeout`. Cached keys keep verifying until the set is older than
///   `maximumAge`; unknown keys are refused; past the maximum age every lookup is refused.
///
/// Destruction stops the cache and does not wait for its retrievals: no retrieval starts
/// afterwards, and the retrieval in flight is stopped. The built-in fetcher and the system name
/// resolution then give up at once; a custom `httpFetcher` or `dnsResolver` is not interrupted,
/// but no redirect is followed after the stop. resolve() calls blocked waiting for the
/// retrieval return kUnavailable at once; one that runs it returns when it ends.
/// resolveAsync() callbacks still waiting are answered when it ends (a retrieval the stop ended
/// answers them as during an outage) or at its deadline, possibly after the destructor has
/// returned. A retrieval can therefore outlive the cache: `httpFetcher`, `dnsResolver` and
/// `clock` may still run after the destructor returns, and are then destroyed on the thread
/// that ends the retrieval. They must own what they use.
///
/// When the cache holds the last owner of its `runtime` or `refreshExecutor`, the destructor
/// destroys that runtime or executor (a runtime first waits for the tasks running on its
/// threads). A retrieval task destroyed unrun then, such as one still queued on the runtime,
/// ends its retrieval as failed: the resolveAsync() callbacks waiting for it run inside the
/// destructor, on the destroying thread.
///
/// The destructor may run while calls on other threads are in progress: from its first step a
/// call holds what it uses and no longer touches the cache object. As for any object, no call
/// may begin once the destructor has begun. `refreshExecutor` is destroyed, and `runtime` let
/// go of, on the thread that destroys the cache, unless a call still holds them because it has
/// not yet handed its retrieval over: that call lets go of them on its own thread once it has
/// (a resolve() call before it starts waiting for or running the retrieval). Retrievals and
/// their deadlines never hold them.
class MCP_SDK_EXPORT JwksCache
{
public:
  /// Throws std::invalid_argument for an empty, fragment-bearing or non-HTTPS URI (plain http
  /// only for a loopback host with allowLoopbackHttp), a non-positive refresh interval or fetch
  /// timeout, a maximum age shorter than the refresh interval, a negative fetch interval, or
  /// zero size limits. Nothing is fetched here.
  explicit JwksCache(JwksCacheOptions options);
  JwksCache(const JwksCache &) = delete;
  auto operator=(const JwksCache &) -> JwksCache & = delete;
  JwksCache(JwksCache &&) = delete;
  auto operator=(JwksCache &&) -> JwksCache & = delete;
  ~JwksCache();

  /// Candidate keys for a JWS with `algorithm` and the optional untrusted `keyId`, at most
  /// `maxCandidates` of them. Never throws for remote failures; they surface as kUnavailable,
  /// kExpired or kUnknownKey.
  ///
  /// Blocks the calling thread while the lookup needs a retrieval that is due or in flight.
  /// Without a refresh executor the call runs a retrieval that has not started on its own
  /// thread (see above), so a call on a thread of the runtime's blocking executor never waits
  /// for a free thread there, and returns when the retrieval ends: `fetchTimeout` bounds it as
  /// it bounds any retrieval (the built-in fetcher enforces it, a custom fetcher receives it as
  /// its deadline), and the cache's destruction ends the built-in fetcher at once. A call that
  /// waits for a retrieval running elsewhere does so until it ends, its `fetchTimeout` passes
  /// (then the outage rule answers) or the cache is destroyed.
  ///
  /// resolve() must not be called on a thread of `refreshExecutor` when `fetchTimeout` is too
  /// large for the clock (no limit): the retrieval it waits for is queued on that executor
  /// behind the call itself, and with no deadline nothing ends the wait, so the call may never
  /// return. With a bounded `fetchTimeout` such a call is answered at the deadline, as during
  /// an outage.
  [[nodiscard]] auto resolve(jose::JwsAlgorithm algorithm, const std::optional<std::string> &keyId, std::size_t maxCandidates) const -> KeyResolution;

  /// resolve() for a caller that must not wait, such as a thread of a server's runtime. The refresh
  /// rules are the same; the calling thread neither waits nor runs a retrieval (unless the
  /// refresh executor runs its task inline).
  ///
  /// - Returns the answer when the cache has one now.
  /// - Otherwise returns std::nullopt: the lookup needs a retrieval that is due or in flight
  ///   (no key set yet, an unfamiliar "kid", a set past its maximum age, and without a
  ///   refresh executor also a set past its refresh interval). `onWait` is then called once,
  ///   with no lock of the cache held and before this function returns, for the callback that
  ///   receives the answer. That callback runs exactly once: on the thread that ends the
  ///   retrieval (the one that ran it, which may be a resolve() caller's; a thread of
  ///   `refreshExecutor` when there is one; or the one that destroyed its task unrun, which
  ///   can be the cache's destructor, see the class comment), or on the handler executor of the
  ///   options' `runtime` when the `fetchTimeout` deadline comes first (the outage rule
  ///   answers); also after the cache is destroyed. It may run before this function returns.
  ///
  /// `onWait` and the callback must not block. The callback runs with no lock of the cache
  /// held. It may look up keys again, except when it runs inside the cache's destructor, where
  /// the cache is already being destroyed. It may release the cache's last owner, except on a
  /// thread of a `refreshExecutor` that owns its threads (a pool). Releasing it there destroys
  /// the executor on one of its own threads, and a pool would join its own thread.
  [[nodiscard]] auto resolveAsync(jose::JwsAlgorithm algorithm,
                                  const std::optional<std::string> &keyId,
                                  std::size_t maxCandidates,
                                  const std::function<KeyResolutionCallback()> &onWait) const -> std::optional<KeyResolution>;

private:
  struct Impl;
  struct Handle;
  /// The state shared with the retrievals, together with `refreshExecutor` and the options'
  /// `runtime`, which retrievals never hold: one that outlives the cache must neither destroy
  /// the executor on one of its threads (a pool would join its own thread) nor keep alive the
  /// runtime whose executors queue it and its deadline. Each call holds it while it plans and
  /// hands over its retrieval (a resolve() call that runs it: until it has armed its deadline).
  std::shared_ptr<const Handle> handle_;
};

}  // namespace mcp::auth::jwt
