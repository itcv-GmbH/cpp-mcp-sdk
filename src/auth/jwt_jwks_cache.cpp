#include <atomic>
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
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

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

  if (uri.find('#') != std::string_view::npos)
  {
    throw std::invalid_argument("JWKS cache jwks_uri must not contain a fragment");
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
  const std::optional<mcp::detail::ParsedAbsoluteUrl> parsed = mcp::detail::parseAbsoluteUrl(options.jwksUri);
  policy.allowLoopbackHttp = policy.allowLoopbackHttp && parsed.has_value() && mcp::detail::isLoopbackHost(parsed->host);
  policy.requestTimeout = options.fetchTimeout;
  return policy;
}

/// True when at least @p threshold seconds have elapsed from @p since to @p until, without
/// converting @p threshold to steady_clock::duration ticks (which overflows int64_t nanoseconds
/// above ~292 years) or overflowing (until - since).
[[nodiscard]] auto elapsedAtLeast(std::chrono::steady_clock::time_point since, std::chrono::steady_clock::time_point until, std::chrono::seconds threshold) noexcept -> bool
{
  if (until < since)
  {
    return false;
  }

  if (threshold.count() <= 0)
  {
    return true;
  }

  using Rep = std::chrono::steady_clock::rep;
  using Period = std::chrono::steady_clock::period;
  using UnsignedRep = std::make_unsigned_t<Rep>;
  const UnsignedRep elapsedTicks = static_cast<UnsignedRep>(until.time_since_epoch().count()) - static_cast<UnsignedRep>(since.time_since_epoch().count());
  const auto thresholdSeconds = static_cast<std::uint64_t>(threshold.count());

  if constexpr (Period::num == 1)
  {
    const auto elapsedSeconds = static_cast<std::uint64_t>(elapsedTicks / static_cast<UnsignedRep>(Period::den));
    return elapsedSeconds >= thresholdSeconds;
  }
  else
  {
    const auto wholeChunks = static_cast<std::uint64_t>(elapsedTicks / static_cast<UnsignedRep>(Period::den));
    const auto remainderTicks = static_cast<std::uint64_t>(elapsedTicks % static_cast<UnsignedRep>(Period::den));
    const auto periodNum = static_cast<std::uint64_t>(Period::num);
    const auto periodDen = static_cast<std::uint64_t>(Period::den);
    if (wholeChunks >= (thresholdSeconds / periodNum) + 1U)
    {
      return true;
    }

    const std::uint64_t elapsedSeconds = (wholeChunks * periodNum) + ((remainderTicks * periodNum) / periodDen);
    return elapsedSeconds >= thresholdSeconds;
  }
}

}  // namespace

struct JwksCache::Impl
{
  using TimePoint = std::chrono::steady_clock::time_point;

  /// One retrieval begun by begin(). Finishing happens once: at the end of run(), or in the
  /// destructor if the executor dropped it unrun or refused it, so no failure path leaves the
  /// cache waiting for a retrieval that never finishes.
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

    ~Attempt() { complete(std::nullopt); }

    /// Marks the retrieval in flight; the caller holds the cache lock and must release it
    /// before this object can run or be destroyed.
    auto begin(TimePoint startedAt) -> void
    {
      state_->fetching = true;
      state_->lastAttempt = startedAt;
      // A fetch timeout too large for the clock means no limit (no overflow).
      const std::chrono::steady_clock::time_point realNow = std::chrono::steady_clock::now();
      state_->waitLimit.reset();
      const std::chrono::steady_clock::duration maxRemaining = realNow.time_since_epoch() >= std::chrono::steady_clock::duration::zero()
        ? (std::chrono::steady_clock::time_point::max() - realNow)
        : std::chrono::steady_clock::duration::max();
      if (state_->options.fetchTimeout < std::chrono::duration_cast<std::chrono::milliseconds>(maxRemaining))
      {
        state_->waitLimit = realNow + state_->options.fetchTimeout;
      }
      pending_.store(true, std::memory_order_release);
    }

    auto run() -> void { complete(state_->retrieve()); }

  private:
    auto complete(std::optional<KeySet> retrieved) noexcept -> void
    {
      if (pending_.exchange(false, std::memory_order_acq_rel))
      {
        state_->finish(std::move(retrieved));
      }
    }

    std::shared_ptr<Impl> state_;
    std::atomic<bool> pending_ {false};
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
    std::vector<Waiter> answered;
    std::vector<KeyResolution> answers;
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

      // Each waiting lookup gets what the cache answers after this one retrieval.
      answered.swap(waiters);
      try
      {
        answers.reserve(answered.size());
        const TimePoint instant = now();
        for (const Waiter &waiter : answered)
        {
          answers.push_back(answer(instant, waiter.algorithm, waiter.keyId, waiter.maxCandidates));
        }
      }
      catch (...)
      {
        // A failing clock or allocation: the remaining lookups are refused as unavailable.
      }
    }

    retrievalFinished.notify_all();

    for (std::size_t index = 0; index < answered.size(); ++index)
    {
      try
      {
        answered[index].completion(index < answers.size() ? std::move(answers[index]) : KeyResolution {KeyResolutionStatus::kUnavailable, {}});
      }
      catch (...)  // NOLINT(bugprone-empty-catch)
      {
        // A callback's failure concerns its own lookup only.
      }
    }
  }

  [[nodiscard]] auto mayAttempt(TimePoint instant) const -> bool { return !lastAttempt.has_value() || elapsedAtLeast(*lastAttempt, instant, options.minimumFetchInterval); }

  [[nodiscard]] auto stale(TimePoint instant) const -> bool { return !keys.has_value() || !fetchedAt.has_value() || elapsedAtLeast(*fetchedAt, instant, options.refreshInterval); }

  /// Answers from the cache as it is now.
  [[nodiscard]] auto answer(TimePoint instant, jose::JwsAlgorithm algorithm, const std::optional<std::string> &keyId, std::size_t maxCandidates) const -> KeyResolution
  {
    KeyResolution resolution;
    if (!keys.has_value() || !fetchedAt.has_value())
    {
      resolution.status = KeyResolutionStatus::kUnavailable;
      return resolution;
    }

    if (elapsedAtLeast(*fetchedAt, instant, options.maximumAge))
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
  /// because a task it drops (or runs at once) finishes the attempt. Returns the generation
  /// active when the attempt began so the caller can detect completion before relocking.
  static auto retrieveInBackground(std::unique_lock<std::mutex> &lock,
                                   const std::shared_ptr<Impl> &self,
                                   TimePoint startedAt,
                                   const std::function<void(std::function<void()>)> &executor) -> std::uint64_t
  {
    auto attempt = std::make_shared<Attempt>(self);
    attempt->begin(startedAt);
    const std::uint64_t startedGeneration = self->generation;
    lock.unlock();
    try
    {
      executor([attempt = std::move(attempt)]() -> void { attempt->run(); });
    }
    catch (...)
    {
      // Refused: the attempt finishes as failed once any remaining handle is gone.
    }

    attempt.reset();
    lock.lock();
    return startedGeneration;
  }

  /// A resolveAsync() lookup waiting for the retrieval in flight.
  struct Waiter
  {
    jose::JwsAlgorithm algorithm;
    std::optional<std::string> keyId;
    std::size_t maxCandidates;
    KeyResolutionCallback completion;
  };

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
  std::vector<Waiter> waiters;
  bool fetching = false;
  std::uint64_t generation = 0;
};

/// Runs one retrieval at a time on a thread of its own.
struct JwksCache::Worker
{
  Worker() = default;
  Worker(const Worker &) = delete;
  Worker(Worker &&) = delete;
  auto operator=(const Worker &) -> Worker & = delete;
  auto operator=(Worker &&) -> Worker & = delete;

  ~Worker()
  {
    if (!thread.joinable())
    {
      return;
    }

    if (thread.get_id() == std::this_thread::get_id())
    {
      // Destroyed by a lookup callback, against the contract: let the thread end on its own.
      thread.detach();
      return;
    }

    thread.join();
  }

  /// The previous retrieval has ended by now (the cache starts one at a time), but its
  /// thread may still be running lookup callbacks. The new thread waits for it, so the
  /// caller (an I/O thread) never does, and the destructor has one thread to join.
  auto run(std::function<void()> task) -> void
  {
    const std::scoped_lock lock(mutex);
    const auto previous = std::make_shared<std::thread>(std::move(thread));
    try
    {
      thread = std::thread(
        [previous, work = std::move(task)]() mutable -> void
        {
          if (previous->joinable())
          {
            previous->join();
          }

          work();
        });
    }
    catch (...)
    {
      // No thread could be started: the previous one stays the one to join.
      thread = std::move(*previous);
      throw;
    }
  }

  std::mutex mutex;
  std::thread thread;
};

JwksCache::JwksCache(JwksCacheOptions options)
  : refreshExecutor_(std::move(options.refreshExecutor))  // owned here, not by Impl: see the member
  , worker_(std::make_unique<Worker>())
{
  validateOptions(options);
  options.refreshExecutor = nullptr;
  impl_ = std::make_shared<Impl>(std::move(options));
}

JwksCache::~JwksCache() = default;

auto JwksCache::resolveAsync(jose::JwsAlgorithm algorithm,
                             const std::optional<std::string> &keyId,
                             std::size_t maxCandidates,
                             const std::function<KeyResolutionCallback()> &onWait) const -> std::optional<KeyResolution>
{
  Impl &state = *impl_;
  std::unique_lock<std::mutex> lock(state.mutex);

  const Impl::TimePoint instant = state.now();
  KeyResolution cached = state.answer(instant, algorithm, keyId, maxCandidates);
  if (state.fetching)
  {
    if (cached.status == KeyResolutionStatus::kFound)
    {
      return cached;
    }

    state.waiters.push_back(Impl::Waiter {algorithm, keyId, maxCandidates, onWait()});
    return std::nullopt;
  }

  const bool retrievalDue = state.stale(instant) || cached.status == KeyResolutionStatus::kUnknownKey;
  if (!retrievalDue || !state.mayAttempt(instant))
  {
    return cached;
  }

  // The refresh rules are those of resolve(): without a refresh executor a set past its
  // refresh interval is refreshed before this lookup uses it; with one, a key that is still
  // cached answers at once. The lookup is registered before the retrieval starts, so a
  // retrieval that ends at once (an executor that runs or drops the task inline) answers it
  // from retrieveInBackground().
  const bool mustWait = cached.status != KeyResolutionStatus::kFound || !refreshExecutor_;
  if (mustWait)
  {
    state.waiters.push_back(Impl::Waiter {algorithm, keyId, maxCandidates, onWait()});
  }

  if (refreshExecutor_)
  {
    Impl::retrieveInBackground(lock, impl_, instant, refreshExecutor_);
  }
  else
  {
    Impl::retrieveInBackground(lock, impl_, instant, [worker = worker_.get()](std::function<void()> task) -> void { worker->run(std::move(task)); });
  }

  if (mustWait)
  {
    return std::nullopt;
  }

  return cached;
}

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

    const std::uint64_t startedGeneration = Impl::retrieveInBackground(lock, impl_, instant, refreshExecutor_);
    if (cached.status == KeyResolutionStatus::kFound)
    {
      // Past the refresh interval but within the maximum age: no request waits for the refresh.
      return cached;
    }

    if (state.generation != startedGeneration)
    {
      // Our retrieval already finished while the lock was released; do not wait on any later
      // retrieval that another lookup may have started since.
      retrievalSeen = true;
    }
  }
}

}  // namespace mcp::auth::jwt

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)
