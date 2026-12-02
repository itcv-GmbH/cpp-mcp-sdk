#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>

#include <mcp/auth/jose/jws_algorithm.hpp>
#include <mcp/auth/jwt/jwks_cache_options.hpp>
#include <mcp/auth/jwt/key_resolution.hpp>
#include <mcp/export.hpp>

namespace mcp::auth::jwt
{

/// Retrieves and caches an authorization server's JWK Set. Thread-safe. Retrievals run on
/// the thread that calls resolve(); with an HTTP server this is the token verification
/// executor when one is configured (OAuthServerAuthorizationOptions::tokenVerificationExecutor).
/// Only one retrieval is in flight at a time; callers that need its result wait for it,
/// callers the cache can already answer do not.
///
/// Refresh rules:
/// - The first lookup retrieves the set. A set older than `refreshInterval` is refreshed
///   before use.
/// - A lookup that finds no key retrieves the set once more, unless a retrieval started less
///   than `minimumFetchInterval` ago (at most one refetch per interval for unknown keys).
/// - A failed retrieval (network, policy, status other than 200, oversize or unusable
///   document) keeps the cached set. Cached keys keep verifying until the set is older than
///   `maximumAge`; unknown keys are refused; past the maximum age every lookup is refused.
class MCP_SDK_EXPORT JwksCache
{
public:
  /// Throws std::invalid_argument for an empty or non-HTTPS URI (unless the policy allows
  /// HTTP), a non-positive refresh interval, a maximum age shorter than the refresh interval,
  /// a negative fetch interval, or zero size limits. Nothing is fetched here.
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
  std::unique_ptr<Impl> impl_;
};

}  // namespace mcp::auth::jwt
