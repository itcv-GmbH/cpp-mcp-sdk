#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "mcp/auth/authorization_discovery_result.hpp"
#include "mcp/auth/discovery_http_response.hpp"
#include "mcp/auth/discovery_security_policy.hpp"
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

auto validateOptions(const JwksCacheOptions &options) -> void
{
  const std::string_view uri = mcp::detail::trimAsciiWhitespace(options.jwksUri);
  if (uri.empty() || uri.size() != options.jwksUri.size())
  {
    throw std::invalid_argument("JWKS cache requires a jwks_uri without surrounding whitespace");
  }

  // RFC 8414 section 2: jwks_uri is an https URL. Plain HTTP only for a loopback test fixture.
  const std::optional<mcp::detail::ParsedAbsoluteUrl> parsed = mcp::detail::parseAbsoluteUrl(uri);
  const bool loopbackHttp = parsed.has_value() && parsed->scheme == "http" && options.securityPolicy.allowLoopbackHttp && mcp::detail::isLoopbackHost(parsed->host);
  if (!parsed.has_value() || (parsed->scheme != "https" && !loopbackHttp))
  {
    throw std::invalid_argument("JWKS cache requires an https jwks_uri (plain http only for a loopback host with allowLoopbackHttp)");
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

  if (options.fetchTimeout.count() <= 0)
  {
    throw std::invalid_argument("JWKS cache fetch timeout must be positive");
  }

  if (options.maxDocumentBytes == 0U || options.maxKeys == 0U)
  {
    throw std::invalid_argument("JWKS cache size limits must be positive");
  }
}

/// The discovery policy of every retrieval: HTTPS (plain http stays limited to the loopback
/// opt-in, redirects included) and the fetch timeout as the deadline of the whole retrieval.
auto retrievalPolicy(const JwksCacheOptions &options) -> DiscoverySecurityPolicy
{
  DiscoverySecurityPolicy policy = options.securityPolicy;
  policy.requireHttps = true;
  policy.requestTimeout = options.fetchTimeout;
  return policy;
}

}  // namespace

struct JwksCache::Impl
{
  using TimePoint = std::chrono::steady_clock::time_point;

  /// One retrieval begun by begin(). However it ends (it ran, the executor dropped it unrun,
  /// or the executor refused it), its destructor publishes the result and clears the in-flight
  /// state, so no failure path leaves the cache waiting for a retrieval that never finishes.
  class Attempt
  {
  public:
    explicit Attempt(std::shared_ptr<Impl> state)
      : state_(std::move(state))
    {
    }

    Attempt(const Attempt &) = delete;
    Attempt(Attempt &&) = delete;
    auto operator=(const Attempt &) -> Attempt & = delete;
    auto operator=(Attempt &&) -> Attempt & = delete;

    ~Attempt()
    {
      if (begun_)
      {
        state_->finish(std::move(retrieved_));
      }
    }

    /// Marks the retrieval in flight; the caller holds the cache lock and must release it
    /// before this object can be destroyed.
    auto begin(TimePoint startedAt) -> void
    {
      state_->fetching = true;
      state_->lastAttempt = startedAt;
      // A fetch timeout too large for the clock means no limit (no overflow).
      const std::chrono::steady_clock::time_point realNow = std::chrono::steady_clock::now();
      state_->waitLimit.reset();
      if (state_->options.fetchTimeout < std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::time_point::max() - realNow))
      {
        state_->waitLimit = realNow + state_->options.fetchTimeout;
      }
      begun_ = true;
    }

    auto run() -> void { retrieved_ = state_->retrieve(); }

  private:
    std::shared_ptr<Impl> state_;
    std::optional<KeySet> retrieved_;
    bool begun_ = false;
  };

  explicit Impl(JwksCacheOptions cacheOptions)
    : options(std::move(cacheOptions))
    , policy(retrievalPolicy(options))
  {
  }

  [[nodiscard]] auto now() const -> TimePoint { return options.clock ? options.clock() : std::chrono::steady_clock::now(); }

  /// One retrieval through the discovery fetcher and policy, without the lock held. Any
  /// failure yields std::nullopt.
  [[nodiscard]] auto retrieve() const -> std::optional<KeySet>
  {
    try
    {
      const DiscoveryHttpResponse response = fetchDiscoveryResource(options.jwksUri, options.httpFetcher, options.dnsResolver, policy, options.maxDocumentBytes);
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

  /// Publishes a finished retrieval and wakes the lookups waiting for it. Takes the lock.
  auto finish(std::optional<KeySet> retrieved) noexcept -> void
  {
    {
      const std::scoped_lock lock(mutex);
      if (retrieved.has_value())
      {
        try
        {
          const TimePoint retrievedAt = now();
          keys = std::move(retrieved);
          fetchedAt = retrievedAt;
        }
        catch (...)
        {
          // A clock that fails keeps the previous set, as any failed retrieval does.
        }
      }

      fetching = false;
      ++generation;
    }

    retrievalFinished.notify_all();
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

  /// Runs one retrieval on the calling thread with the lock released, so lookups the cache
  /// can answer are not held up by a slow endpoint.
  static auto retrieveInline(std::unique_lock<std::mutex> &lock, const std::shared_ptr<Impl> &self, TimePoint startedAt) -> void
  {
    {
      Attempt attempt(self);
      attempt.begin(startedAt);
      lock.unlock();
      attempt.run();
    }

    lock.lock();
  }

  /// Hands one retrieval to @p executor. The lock is released while the executor is called,
  /// because a task it drops (or runs at once) finishes the attempt.
  static auto retrieveInBackground(std::unique_lock<std::mutex> &lock,
                                   const std::shared_ptr<Impl> &self,
                                   TimePoint startedAt,
                                   const std::function<void(std::function<void()>)> &executor) -> void
  {
    auto attempt = std::make_shared<Attempt>(self);
    attempt->begin(startedAt);
    lock.unlock();
    try
    {
      executor([attempt]() -> void { attempt->run(); });
    }
    catch (...)
    {
      // Refused: the attempt finishes as failed once the last reference below is gone.
    }

    attempt.reset();
    lock.lock();
  }

  JwksCacheOptions options;
  DiscoverySecurityPolicy policy;
  std::mutex mutex;
  std::condition_variable retrievalFinished;
  std::optional<KeySet> keys;
  std::optional<TimePoint> fetchedAt;
  std::optional<TimePoint> lastAttempt;
  /// Real time until which lookups wait for the retrieval in flight; none when the fetch
  /// timeout is too large for the clock.
  std::optional<std::chrono::steady_clock::time_point> waitLimit;
  bool fetching = false;
  std::uint64_t generation = 0;
};

JwksCache::JwksCache(JwksCacheOptions options)
  : refreshExecutor_(std::move(options.refreshExecutor))  // owned here, not by Impl: see the member
{
  validateOptions(options);
  options.refreshExecutor = nullptr;
  impl_ = std::make_shared<Impl>(std::move(options));
}

JwksCache::~JwksCache() = default;

auto JwksCache::resolve(jose::JwsAlgorithm algorithm, const std::optional<std::string> &keyId, std::size_t maxCandidates) const -> KeyResolution
{
  Impl &state = *impl_;
  std::unique_lock<std::mutex> lock(state.mutex);

  // A lookup sees at most one completed retrieval: its own, or the one that was in flight
  // when it arrived. This bounds refetches for unknown keys and avoids retry loops.
  bool retrievalSeen = false;
  bool retrievalStarted = false;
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
      const auto retrievalEnded = [&state, awaited]() -> bool { return state.generation != awaited; };
      const std::optional<std::chrono::steady_clock::time_point> waitLimit = state.waitLimit;
      if (!waitLimit.has_value())
      {
        state.retrievalFinished.wait(lock, retrievalEnded);
      }
      else if (!state.retrievalFinished.wait_until(lock, *waitLimit, retrievalEnded))
      {
        // Still running after fetchTimeout: answer as during an outage.
        return state.answer(state.now(), algorithm, keyId, maxCandidates);
      }

      retrievalSeen = true;
      continue;
    }

    retrievalSeen = retrievalSeen || retrievalStarted;
    KeyResolution cached = state.answer(instant, algorithm, keyId, maxCandidates);
    // A set past the refresh interval is refreshed; an unfamiliar "kid" sends the verifier
    // back to jwks_uri (OIDC Core section 10.1.1).
    const bool retrievalDue = state.stale(instant) || cached.status == KeyResolutionStatus::kUnknownKey;
    if (retrievalSeen || !retrievalDue || !state.mayAttempt(instant))
    {
      return cached;
    }

    if (!refreshExecutor_)
    {
      Impl::retrieveInline(lock, impl_, instant);
      retrievalSeen = true;
      continue;
    }

    Impl::retrieveInBackground(lock, impl_, instant, refreshExecutor_);
    retrievalStarted = true;
    if (cached.status == KeyResolutionStatus::kFound)
    {
      // Past the refresh interval but within the maximum age: no request waits for the refresh.
      return cached;
    }
  }
}

}  // namespace mcp::auth::jwt

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)
