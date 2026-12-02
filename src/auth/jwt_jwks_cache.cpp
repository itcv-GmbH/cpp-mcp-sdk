#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "mcp/auth/authorization_discovery_result.hpp"
#include "mcp/auth/discovery_http_response.hpp"
#include "mcp/auth/jose/jws_algorithm.hpp"
#include "mcp/auth/jwt/jwks_cache.hpp"
#include "mcp/auth/jwt/jwks_cache_options.hpp"
#include "mcp/auth/jwt/key_resolution.hpp"
#include "mcp/auth/jwt/key_resolution_status.hpp"
#include "mcp/auth/jwt/key_set.hpp"
#include "mcp/detail/ascii.hpp"
#include "mcp/detail/url.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace)

namespace mcp::auth::jwt
{
namespace
{

constexpr std::uint16_t kHttpStatusOk = 200;
constexpr std::string_view kHttpsScheme = "https://";
constexpr std::string_view kHttpScheme = "http://";

auto hasScheme(std::string_view uri, std::string_view scheme) -> bool
{
  return uri.size() > scheme.size() && mcp::detail::equalsIgnoreCaseAscii(uri.substr(0, scheme.size()), scheme);
}

auto validateOptions(const JwksCacheOptions &options) -> void
{
  const std::string_view uri = mcp::detail::trimAsciiWhitespace(options.jwksUri);
  if (uri.empty() || uri.size() != options.jwksUri.size())
  {
    throw std::invalid_argument("JWKS cache requires a jwks_uri without surrounding whitespace");
  }

  // RFC 8414 section 2: jwks_uri is an https URL. Plain HTTP only when the policy allows it:
  // requireHttps cleared, or allowLoopbackHttp for a loopback host (as the fetch itself does).
  const auto parsed = mcp::detail::parseAbsoluteUrl(uri);
  const bool loopbackHttp = options.securityPolicy.allowLoopbackHttp && hasScheme(uri, kHttpScheme) && parsed.has_value() && mcp::detail::isLoopbackHost(parsed->host);
  const bool allowedScheme = hasScheme(uri, kHttpsScheme) || (hasScheme(uri, kHttpScheme) && !options.securityPolicy.requireHttps) || loopbackHttp;
  if (!allowedScheme)
  {
    throw std::invalid_argument("JWKS cache requires an https jwks_uri");
  }

  if (options.refreshInterval.count() <= 0)
  {
    throw std::invalid_argument("JWKS cache refresh interval must be positive");
  }

  if (options.maximumAge < options.refreshInterval)
  {
    throw std::invalid_argument("JWKS cache maximum age must not be shorter than the refresh interval");
  }

  if (options.minimumFetchInterval.count() < 0)
  {
    throw std::invalid_argument("JWKS cache minimum fetch interval must not be negative");
  }

  if (options.maxDocumentBytes == 0U || options.maxKeys == 0U)
  {
    throw std::invalid_argument("JWKS cache size limits must be positive");
  }
}

}  // namespace

struct JwksCache::Impl
{
  using TimePoint = std::chrono::steady_clock::time_point;

  explicit Impl(JwksCacheOptions cacheOptions)
    : options(std::move(cacheOptions))
  {
  }

  [[nodiscard]] auto now() const -> TimePoint { return options.clock ? options.clock() : std::chrono::steady_clock::now(); }

  /// One retrieval through the discovery fetcher and policy. Any failure yields std::nullopt.
  [[nodiscard]] auto retrieve() const -> std::optional<KeySet>
  {
    try
    {
      const DiscoveryHttpResponse response = fetchDiscoveryResource(options.jwksUri, options.httpFetcher, options.dnsResolver, options.securityPolicy);
      if (response.statusCode != kHttpStatusOk || response.body.size() > options.maxDocumentBytes)
      {
        return std::nullopt;
      }

      return KeySet::parse(response.body, options.maxKeys);
    }
    catch (...)
    {
      return std::nullopt;
    }
  }

  [[nodiscard]] auto mayAttempt(TimePoint instant) const -> bool { return !lastAttempt.has_value() || instant - *lastAttempt >= options.minimumFetchInterval; }

  [[nodiscard]] auto stale(TimePoint instant) const -> bool { return !keys.has_value() || !fetchedAt.has_value() || instant - *fetchedAt >= options.refreshInterval; }

  /// Answers from the cache as it is now.
  [[nodiscard]] auto answer(TimePoint instant, jose::JwsAlgorithm algorithm, const std::optional<std::string> &keyId, std::size_t maxCandidates) const -> KeyResolution
  {
    KeyResolution resolution;
    if (!keys.has_value() || !fetchedAt.has_value())
    {
      resolution.status = KeyResolutionStatus::kUnavailable;
      return resolution;
    }

    if (instant - *fetchedAt >= options.maximumAge)
    {
      resolution.status = KeyResolutionStatus::kExpired;
      return resolution;
    }

    resolution.keys = keys->select(algorithm, keyId, maxCandidates);
    resolution.status = resolution.keys.empty() ? KeyResolutionStatus::kUnknownKey : KeyResolutionStatus::kFound;
    return resolution;
  }

  /// Runs one retrieval with the lock released, so lookups the cache can answer are not held
  /// up by a slow endpoint.
  auto refresh(std::unique_lock<std::mutex> &lock, TimePoint startedAt) const -> void
  {
    fetching = true;
    lastAttempt = startedAt;
    lock.unlock();
    std::optional<KeySet> retrieved = retrieve();
    lock.lock();
    if (retrieved.has_value())
    {
      keys = std::move(retrieved);
      fetchedAt = now();
    }

    fetching = false;
    ++generation;
    retrievalFinished.notify_all();
  }

  JwksCacheOptions options;
  mutable std::mutex mutex;
  mutable std::condition_variable retrievalFinished;
  mutable std::optional<KeySet> keys;
  mutable std::optional<TimePoint> fetchedAt;
  mutable std::optional<TimePoint> lastAttempt;
  mutable bool fetching = false;
  mutable std::uint64_t generation = 0;
};

JwksCache::JwksCache(JwksCacheOptions options)
{
  validateOptions(options);
  impl_ = std::make_unique<Impl>(std::move(options));
}

JwksCache::~JwksCache() = default;

auto JwksCache::resolve(jose::JwsAlgorithm algorithm, const std::optional<std::string> &keyId, std::size_t maxCandidates) const -> KeyResolution
{
  Impl &state = *impl_;
  std::unique_lock<std::mutex> lock(state.mutex);

  // A lookup sees at most one completed retrieval: its own, or the one that was in flight
  // when it arrived. This bounds refetches for unknown keys and avoids retry loops.
  bool retrievalSeen = false;
  while (true)
  {
    const Impl::TimePoint instant = state.now();
    if (state.fetching)
    {
      KeyResolution cached = state.answer(instant, algorithm, keyId, maxCandidates);
      if (cached.status == KeyResolutionStatus::kFound || retrievalSeen)
      {
        return cached;
      }

      const std::uint64_t awaited = state.generation;
      state.retrievalFinished.wait(lock, [&state, awaited]() -> bool { return state.generation != awaited; });
      retrievalSeen = true;
      continue;
    }

    if (!retrievalSeen && state.stale(instant) && state.mayAttempt(instant))
    {
      state.refresh(lock, instant);
      retrievalSeen = true;
      continue;
    }

    KeyResolution resolution = state.answer(instant, algorithm, keyId, maxCandidates);
    if (resolution.status == KeyResolutionStatus::kUnknownKey && !retrievalSeen && state.mayAttempt(instant))
    {
      // OIDC Core section 10.1.1: an unfamiliar "kid" sends the verifier back to jwks_uri.
      state.refresh(lock, instant);
      retrievalSeen = true;
      continue;
    }

    return resolution;
  }
}

}  // namespace mcp::auth::jwt

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)
