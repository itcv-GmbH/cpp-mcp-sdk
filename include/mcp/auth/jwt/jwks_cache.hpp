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

/// Retrieves and caches an authorization server's JWK Set. Thread-safe. Without a
/// `refreshExecutor`, retrievals run on the thread that calls resolve(); with an HTTP server
/// this is the token verification executor when one is configured
/// (OAuthServerAuthorizationOptions::tokenVerificationExecutor). With one, they run on it.
/// Only one retrieval is in flight at a time; callers that need its result wait for it at
/// most `fetchTimeout`, callers the cache can already answer do not wait.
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
/// A retrieval on the refresh executor can outlive the cache: `httpFetcher`, `dnsResolver`
/// and `clock` may still run after the destructor returns, and are then destroyed on the
/// executor's thread. They must own what they use. `refreshExecutor` itself is not handed
/// to retrievals: the destructor destroys it, on the thread that destroys the cache.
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
  [[nodiscard]] auto resolve(jose::JwsAlgorithm algorithm, const std::optional<std::string> &keyId, std::size_t maxCandidates) const -> KeyResolution;

private:
  struct Impl;
  /// Shared with retrievals running on the refresh executor.
  std::shared_ptr<Impl> impl_;
  /// Kept out of Impl: a retrieval that outlives the cache releases Impl on an executor
  /// thread, which must not destroy the executor (a pool would join its own thread).
  std::function<void(std::function<void()>)> refreshExecutor_;
};

}  // namespace mcp::auth::jwt
