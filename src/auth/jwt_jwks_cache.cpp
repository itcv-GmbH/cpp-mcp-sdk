#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/system/error_code.hpp>

#include "auth/bounded_exchange.hpp"
#include "mcp/auth/discovery_http_response.hpp"
#include "mcp/auth/discovery_security_policy.hpp"
#include "mcp/auth/jose/jws_algorithm.hpp"
#include "mcp/auth/jwt/jwks_cache.hpp"
#include "mcp/auth/jwt/jwks_cache_options.hpp"
#include "mcp/auth/jwt/key_resolution.hpp"
#include "mcp/auth/jwt/key_resolution_status.hpp"
#include "mcp/auth/jwt/key_set.hpp"
#include "mcp/detail/ascii.hpp"
#include "mcp/detail/cancel_source.hpp"
#include "mcp/detail/completion.hpp"
#include "mcp/detail/url.hpp"
#include "mcp/runtime/runtime.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace)

namespace mcp::auth::jwt
{
namespace
{

constexpr std::uint16_t kHttpStatusOk = 200;
/// Waiter storage grows by at least this many places, ahead of the waiter that needs it, so
/// that storing a waiter never fails.
constexpr std::size_t kWaiterCapacityStep = 4U;

using SteadyTime = std::chrono::steady_clock::time_point;
using LookupCompletion = mcp::detail::Completion<KeyResolution>;
using TaskExecutor = std::function<void(std::function<void()>)>;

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

/// The real time at which a retrieval begun at @p startedAt gives up its lookups. None when
/// @p timeout is too large for the clock, which means no limit (and no overflow).
[[nodiscard]] auto deadlineAfter(SteadyTime startedAt, std::chrono::milliseconds timeout) noexcept -> std::optional<SteadyTime>
{
  const std::chrono::steady_clock::duration maxRemaining =
    startedAt.time_since_epoch() >= std::chrono::steady_clock::duration::zero() ? (SteadyTime::max() - startedAt) : std::chrono::steady_clock::duration::max();
  if (timeout < std::chrono::duration_cast<std::chrono::milliseconds>(maxRemaining))
  {
    return startedAt + timeout;
  }

  return std::nullopt;
}

[[nodiscard]] auto unavailable() noexcept -> KeyResolution
{
  return KeyResolution {KeyResolutionStatus::kUnavailable, {}};
}

/// The answer a lookup completion carries. A lookup the cache dropped is unavailable.
[[nodiscard]] auto resolutionOf(LookupCompletion::Result result) -> KeyResolution
{
  if (KeyResolution *answered = std::get_if<KeyResolution>(&result))
  {
    return std::move(*answered);
  }

  return unavailable();
}

/// The wait of one resolve() call, shared with the completion that answers it: that completion
/// may run after the call gave up at its deadline.
struct BlockingLookup
{
  std::mutex mutex;
  std::condition_variable answered;
  std::optional<KeyResolution> answer;
};

/// The completion that answers the resolve() call waiting on @p lookup.
[[nodiscard]] auto completionOf(const std::shared_ptr<BlockingLookup> &lookup) -> LookupCompletion
{
  return LookupCompletion(
    [lookup](LookupCompletion::Result result) -> void
    {
      {
        const std::scoped_lock lock(lookup->mutex);
        lookup->answer = resolutionOf(std::move(result));
      }
      lookup->answered.notify_all();
    });
}

}  // namespace

struct JwksCache::Impl
{
  using TimePoint = std::chrono::steady_clock::time_point;

  /// Who waits: a resolve() call blocked on its own thread, or a resolveAsync() callback.
  enum class WaiterKind : std::uint8_t
  {
    kBlockingCall,
    kCallback,
  };

  /// A lookup waiting for a retrieval. Its completion delivers exactly once, also when the
  /// waiter is destroyed unanswered.
  struct Waiter
  {
    WaiterKind kind;
    jose::JwsAlgorithm algorithm;
    std::optional<std::string> keyId;
    std::size_t maxCandidates;
    LookupCompletion completion;
  };

  /// One retrieval and the lookups waiting for it, guarded by Impl::mutex (except `claimed`).
  /// The waiters are answered once: when the retrieval ends or at its deadline, whichever comes
  /// first; a blocked resolve() call also when the cache stops.
  struct Retrieval
  {
    explicit Retrieval(std::optional<SteadyTime> giveUpAt)
      : deadline(giveUpAt)
    {
    }

    /// Whether a lookup arriving now may still wait for this retrieval.
    [[nodiscard]] auto acceptsWaiters() const -> bool { return accepting && (!deadline.has_value() || std::chrono::steady_clock::now() < *deadline); }

    /// Takes the right to run and end this retrieval: true for exactly one caller. Its task
    /// takes it when it runs, is destroyed unrun or is refused; a resolve() call takes it to run
    /// the retrieval on its own thread when it has not started.
    [[nodiscard]] auto claim() noexcept -> bool { return !claimed.exchange(true, std::memory_order_acq_rel); }

    /// Makes room for one more waiter, so that storing it cannot fail.
    auto reserveWaiter() -> void
    {
      if (waiters.size() == waiters.capacity())
      {
        waiters.reserve(waiters.capacity() + std::max(kWaiterCapacityStep, waiters.capacity()));
      }
    }

    /// Real time at which the waiters are answered without the retrieval; none for no limit.
    std::optional<SteadyTime> deadline;
    bool accepting = true;
    std::vector<Waiter> waiters;
    /// The deadline timer, owned by the handler of its wait: it never outlives the I/O context
    /// that runs it, and work queued on the runtime never keeps the runtime alive through it.
    /// Touched only to cancel the wait once the retrieval has ended.
    std::weak_ptr<boost::asio::steady_timer> timer;
    /// The runtime of the timer, held while the timer is touched: it keeps the timer's I/O
    /// context alive.
    std::weak_ptr<runtime::Runtime> runtime;
    /// Set by claim().
    std::atomic<bool> claimed {false};
  };

  /// The task of one retrieval. Run, it runs and ends the retrieval; destroyed unrun or refused,
  /// it ends it as failed. Neither when a resolve() call has claimed the retrieval first.
  class Attempt
  {
  public:
    Attempt(std::shared_ptr<Impl> state, std::shared_ptr<Retrieval> retrieval)
      : state_(std::move(state))
      , retrieval_(std::move(retrieval))
    {
    }

    Attempt(const Attempt &) = delete;
    Attempt(Attempt &&) = delete;
    auto operator=(const Attempt &) -> Attempt & = delete;
    auto operator=(Attempt &&) -> Attempt & = delete;

    ~Attempt() { abandon(); }

    auto run() -> void
    {
      if (retrieval_->claim())
      {
        state_->finish(retrieval_, state_->retrieve());
      }
    }

    /// Ends the retrieval as failed unless it has been claimed already.
    auto abandon() noexcept -> void
    {
      if (retrieval_->claim())
      {
        state_->finish(retrieval_, std::nullopt);
      }
    }

  private:
    std::shared_ptr<Impl> state_;
    std::shared_ptr<Retrieval> retrieval_;
  };

  /// What a lookup does after it looked at the cache: wait for `awaited` (none: the cached
  /// answer stands), and hand `begun` over once its own waiter, if any, is in place.
  struct Plan
  {
    std::shared_ptr<Retrieval> awaited;
    std::shared_ptr<Retrieval> begun;
  };

  explicit Impl(JwksCacheOptions cacheOptions)
    : options(std::move(cacheOptions))
    , policy(retrievalPolicy(options))
  {
  }

  /// The configured clock. User code: never called with the lock held.
  [[nodiscard]] auto now() const -> TimePoint { return options.clock ? options.clock() : std::chrono::steady_clock::now(); }

  /// now() for a path that must not fail; none when the clock throws.
  [[nodiscard]] auto nowIfAvailable() const noexcept -> std::optional<TimePoint>
  {
    try
    {
      return now();
    }
    catch (...)
    {
      return std::nullopt;
    }
  }

  /// One retrieval through the discovery fetcher and policy, without the lock held. The cache's
  /// stop ends it early: the built-in fetcher and the system name resolution give up, a custom
  /// fetcher or resolver runs on, and no further redirect is followed. Any failure yields
  /// std::nullopt.
  [[nodiscard]] auto retrieve() const -> std::optional<KeySet>
  {
    try
    {
      const DiscoveryHttpResponse response =
        mcp::auth::detail::fetchDiscoveryResource(options.jwksUri, options.httpFetcher, options.dnsResolver, policy, options.maxDocumentBytes, stopSource.token());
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

  [[nodiscard]] auto mayAttempt(TimePoint instant) const -> bool { return !lastAttempt.has_value() || elapsedAtLeast(*lastAttempt, instant, options.minimumFetchInterval); }

  [[nodiscard]] auto stale(TimePoint instant) const -> bool { return !keys.has_value() || !fetchedAt.has_value() || elapsedAtLeast(*fetchedAt, instant, options.refreshInterval); }

  /// Answers from the cache as it is now. Caller holds the lock.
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

  /// Decides for a lookup at @p instant whose cached answer has @p cached status, and begins a
  /// retrieval that is due. Caller holds the lock.
  ///
  /// A set past the refresh interval is refreshed, and an unfamiliar "kid" sends the verifier
  /// back to jwks_uri (OIDC Core section 10.1.1), at most once per minimum fetch interval. Only
  /// one retrieval runs at a time. A lookup whose key is cached does not wait for one, except
  /// for the refresh of a stale set without a refresh executor, which happens before use.
  [[nodiscard]] auto planLocked(TimePoint instant, KeyResolutionStatus cached, bool refreshInBackground) -> Plan
  {
    if (stopped)
    {
      return {};
    }

    if (current != nullptr)
    {
      // Past its deadline a retrieval in flight is an outage: the cache answers as it is.
      if (cached == KeyResolutionStatus::kFound || !current->acceptsWaiters())
      {
        return {};
      }

      return Plan {current, nullptr};
    }

    const bool retrievalDue = stale(instant) || cached == KeyResolutionStatus::kUnknownKey;
    if (!retrievalDue || !mayAttempt(instant))
    {
      return {};
    }

    const auto begun = std::make_shared<Retrieval>(deadlineAfter(std::chrono::steady_clock::now(), options.fetchTimeout));
    current = begun;
    lastAttempt = instant;
    const bool waits = cached != KeyResolutionStatus::kFound || !refreshInBackground;
    return Plan {waits ? begun : nullptr, begun};
  }

  /// The cache's answers to @p waiting at @p instant. Missing answers (no instant, a failed
  /// allocation) are delivered as unavailable. Caller holds the lock.
  [[nodiscard]] auto answersLocked(const std::optional<TimePoint> &instant, const std::vector<Waiter> &waiting) const noexcept -> std::vector<KeyResolution>
  {
    std::vector<KeyResolution> answers;
    if (!instant.has_value())
    {
      return answers;
    }

    try
    {
      answers.reserve(waiting.size());
      for (const Waiter &waiter : waiting)
      {
        answers.push_back(answer(*instant, waiter.algorithm, waiter.keyId, waiter.maxCandidates));
      }
    }
    catch (...)
    {
      answers.clear();
    }

    return answers;
  }

  /// Completes @p answered with @p answers, outside the lock.
  static auto deliver(std::vector<Waiter> &answered, std::vector<KeyResolution> &answers) noexcept -> void
  {
    for (std::size_t index = 0; index < answered.size(); ++index)
    {
      answered[index].completion.complete(index < answers.size() ? std::move(answers[index]) : unavailable());
    }
  }

  /// Publishes a finished retrieval and answers the lookups still waiting for it with what the
  /// cache answers after it. A failing clock keeps the previous set, as any failed retrieval does.
  auto finish(const std::shared_ptr<Retrieval> &retrieval, std::optional<KeySet> retrieved) noexcept -> void
  {
    const std::optional<TimePoint> instant = nowIfAvailable();
    std::vector<Waiter> answered;
    std::vector<KeyResolution> answers;
    std::weak_ptr<boost::asio::steady_timer> timer;
    std::weak_ptr<runtime::Runtime> timerRuntime;
    {
      const std::scoped_lock lock(mutex);
      if (retrieved.has_value() && instant.has_value())
      {
        keys = std::move(retrieved);
        fetchedAt = instant;
      }

      if (current == retrieval)
      {
        current.reset();
      }

      retrieval->accepting = false;
      timer.swap(retrieval->timer);
      timerRuntime.swap(retrieval->runtime);
      answered.swap(retrieval->waiters);
      answers = answersLocked(instant, answered);
    }

    cancelDeadline(timerRuntime, timer);
    deliver(answered, answers);
  }

  /// Ends the deadline wait of a retrieval that has ended, so that its timer and handler are
  /// released now rather than at the deadline. Called without the lock, since it may release
  /// the runtime's last owner. A timer whose runtime is gone is left to its I/O context, which
  /// releases it with the wait.
  static auto cancelDeadline(const std::weak_ptr<runtime::Runtime> &timerRuntime, const std::weak_ptr<boost::asio::steady_timer> &deadline) noexcept -> void
  {
    const std::shared_ptr<runtime::Runtime> executors = timerRuntime.lock();
    if (executors == nullptr)
    {
      return;
    }

    // Released before the runtime: this may be the timer's last owner.
    const std::shared_ptr<boost::asio::steady_timer> timer = deadline.lock();
    if (timer == nullptr)
    {
      return;
    }

    try
    {
      timer->cancel();
    }
    catch (...)
    {
      // The wait then ends at the deadline, which finds the retrieval ended.
    }
  }

  /// The deadline of @p retrieval has passed while it still runs: its lookups get what the
  /// cache answers during an outage. The retrieval stays the one in flight until it ends.
  auto expire(const std::shared_ptr<Retrieval> &retrieval) noexcept -> void
  {
    const std::optional<TimePoint> instant = nowIfAvailable();
    std::vector<Waiter> answered;
    std::vector<KeyResolution> answers;
    {
      const std::scoped_lock lock(mutex);
      if (!retrieval->accepting)
      {
        return;
      }

      retrieval->accepting = false;
      answered.swap(retrieval->waiters);
      answers = answersLocked(instant, answered);
    }

    deliver(answered, answers);
  }

  /// Starts no further retrieval, stops the retrieval in flight (see retrieve()) and wakes the
  /// resolve() calls still blocked, as unavailable. Callbacks still waiting stay with that
  /// retrieval, which answers them when it ends or at its deadline; nothing waits for it here.
  auto stop() noexcept -> void
  {
    std::vector<Waiter> answered;
    {
      const std::scoped_lock lock(mutex);
      stopped = true;
      if (current != nullptr)
      {
        std::vector<Waiter> &waiting = current->waiters;
        const auto blocked = std::partition(waiting.begin(), waiting.end(), [](const Waiter &waiter) -> bool { return waiter.kind == WaiterKind::kCallback; });
        try
        {
          answered.reserve(static_cast<std::size_t>(waiting.end() - blocked));
          std::move(blocked, waiting.end(), std::back_inserter(answered));
          waiting.erase(blocked, waiting.end());
        }
        catch (...)
        {
          // No room to take them out: the blocked calls are woken by the retrieval's end or deadline.
          answered.clear();
        }
      }
    }

    stopSource.cancel();
    std::vector<KeyResolution> none;
    deliver(answered, none);
  }

  /// Arms the deadline of @p retrieval on the runtime's I/O executor; the expiry runs on its
  /// handler executor. The handler of the wait owns the timer and holds the cache and the
  /// retrieval weakly. Called before the retrieval is handed over or run. A resolve() call may
  /// run a retrieval that resolveAsync() has begun before that lookup hands it over: when it
  /// has ended by then, its timer is cancelled here rather than published. Without a timer the
  /// retrieval's end answers the lookups (and the cache's stop the blocked resolve() calls).
  static auto armDeadline(const std::shared_ptr<Impl> &self, const std::shared_ptr<Retrieval> &retrieval, const std::shared_ptr<runtime::Runtime> &executors) noexcept -> void
  {
    if (!retrieval->deadline.has_value())
    {
      return;
    }

    std::shared_ptr<boost::asio::steady_timer> timer;
    try
    {
      timer = std::make_shared<boost::asio::steady_timer>(executors->ioExecutor(), *retrieval->deadline);
      timer->async_wait(boost::asio::bind_executor(
        executors->handlerExecutor(),
        [timer, weakSelf = std::weak_ptr<Impl>(self), weakRetrieval = std::weak_ptr<Retrieval>(retrieval)](const boost::system::error_code &error) -> void
        {
          if (error)
          {
            return;
          }

          const std::shared_ptr<Impl> state = weakSelf.lock();
          const std::shared_ptr<Retrieval> expired = weakRetrieval.lock();
          if (state != nullptr && expired != nullptr)
          {
            state->expire(expired);
          }
        }));
    }
    catch (...)
    {
      // No wait was armed: there is no deadline to publish.
      return;
    }

    {
      const std::scoped_lock lock(self->mutex);
      if (retrieval->accepting)
      {
        retrieval->timer = timer;
        retrieval->runtime = executors;
        return;
      }
    }

    // Ended (or already expired): nothing else cancels the wait.
    cancelDeadline(executors, timer);
  }

  /// The runtime of the deadlines, and without a refresh executor of the retrievals handed
  /// over: @p configured, else runtime::Runtime::shared(). None when the shared runtime has
  /// ended with the process or cannot be created.
  [[nodiscard]] static auto executorsOf(const std::shared_ptr<runtime::Runtime> &configured) noexcept -> std::shared_ptr<runtime::Runtime>
  {
    if (configured != nullptr)
    {
      return configured;
    }

    try
    {
      return runtime::Runtime::shared();
    }
    catch (...)
    {
      // Not created: the caller goes without, as after the process has ended.
      return nullptr;
    }
  }

  /// Hands @p retrieval to @p refreshExecutor, or without one to the blocking executor of
  /// @p configured (the fetcher and the DNS resolver are synchronous user hooks), and arms its
  /// deadline on @p configured; runtime::Runtime::shared() when it is unset. Never runs the
  /// retrieval itself. Called without the lock, by the lookup that began the retrieval.
  static auto launch(const std::shared_ptr<Impl> &self,
                     const std::shared_ptr<Retrieval> &retrieval,
                     const TaskExecutor &refreshExecutor,
                     const std::shared_ptr<runtime::Runtime> &configured) noexcept -> void
  {
    std::shared_ptr<Attempt> attempt;
    try
    {
      attempt = std::make_shared<Attempt>(self, retrieval);
    }
    catch (...)
    {
      // No task to end it: it fails here, unless a resolve() call runs it.
      if (retrieval->claim())
      {
        self->finish(retrieval, std::nullopt);
      }

      return;
    }

    const std::shared_ptr<runtime::Runtime> executors = executorsOf(configured);
    if (executors == nullptr)
    {
      // The shared runtime has ended with the process: fail like a refused task.
      attempt->abandon();
      return;
    }

    armDeadline(self, retrieval, executors);
    try
    {
      if (refreshExecutor)
      {
        refreshExecutor([attempt]() -> void { attempt->run(); });
      }
      else
      {
        boost::asio::post(executors->blockingExecutor(), [attempt]() -> void { attempt->run(); });
      }
    }
    catch (...)
    {
      // Refused: no task runs it.
      attempt->abandon();
    }
  }

  /// Without `refreshExecutor` and `runtime`, which the cache keeps (see JwksCache::Handle).
  JwksCacheOptions options;
  DiscoverySecurityPolicy policy;
  /// Cancelled when the cache stops: ends the retrieval in flight early.
  mcp::detail::CancelSource stopSource;
  /// A leaf: held for bookkeeping only, never across user code, a retrieval or a wait.
  std::mutex mutex;
  std::optional<KeySet> keys;
  std::optional<TimePoint> fetchedAt;
  std::optional<TimePoint> lastAttempt;
  /// The retrieval in flight, also past its deadline; none between retrievals.
  std::shared_ptr<Retrieval> current;
  /// Set by the cache's destructor.
  bool stopped = false;
};

struct JwksCache::Handle
{
  std::shared_ptr<Impl> impl;
  /// Kept out of Impl, like `runtime`.
  TaskExecutor refreshExecutor;
  /// The options' runtime; empty for runtime::Runtime::shared().
  std::shared_ptr<runtime::Runtime> runtime;
};

JwksCache::JwksCache(JwksCacheOptions options)
{
  validateOptions(options);
  auto handle = std::make_shared<Handle>();
  handle->refreshExecutor = std::move(options.refreshExecutor);
  options.refreshExecutor = nullptr;
  handle->runtime = std::move(options.runtime);
  handle->impl = std::make_shared<Impl>(std::move(options));
  handle_ = std::move(handle);
}

JwksCache::~JwksCache()
{
  handle_->impl->stop();
}

auto JwksCache::resolveAsync(jose::JwsAlgorithm algorithm,
                             const std::optional<std::string> &keyId,
                             std::size_t maxCandidates,
                             const std::function<KeyResolutionCallback()> &onWait) const -> std::optional<KeyResolution>
{
  // From here on the call uses only what it holds: the destructor may run meanwhile.
  const std::shared_ptr<const Handle> handle = handle_;
  const std::shared_ptr<Impl> &state = handle->impl;
  const Impl::TimePoint instant = state->now();
  KeyResolution cached;
  Impl::Plan plan;
  {
    const std::scoped_lock lock(state->mutex);
    cached = state->answer(instant, algorithm, keyId, maxCandidates);
    plan = state->planLocked(instant, cached.status, static_cast<bool>(handle->refreshExecutor));
  }

  if (plan.awaited == nullptr)
  {
    if (plan.begun != nullptr)
    {
      Impl::launch(state, plan.begun, handle->refreshExecutor, handle->runtime);
    }

    return cached;
  }

  // onWait is user code: called without the lock. A retrieval this lookup has begun is handed
  // over whatever happens here, since other lookups may be waiting for it by now.
  std::optional<Impl::Waiter> waiter;
  try
  {
    KeyResolutionCallback callback = onWait();
    waiter.emplace(Impl::Waiter {
      Impl::WaiterKind::kCallback,
      algorithm,
      keyId,
      maxCandidates,
      LookupCompletion([callback = std::move(callback)](LookupCompletion::Result result) -> void { callback(resolutionOf(std::move(result))); }),
    });
  }
  catch (...)
  {
    if (plan.begun != nullptr)
    {
      Impl::launch(state, plan.begun, handle->refreshExecutor, handle->runtime);
    }

    throw;
  }

  std::optional<KeyResolution> answerNow;
  try
  {
    const std::scoped_lock lock(state->mutex);
    // The retrieval this lookup began is not handed over yet, so no deadline has answered its
    // waiters, but a resolve() call may have run it to its end meanwhile. One it joined may have
    // ended or passed its deadline while onWait ran. Either way the lookup has seen it and is
    // answered now.
    if (plan.awaited->accepting && (plan.awaited == plan.begun || (!state->stopped && plan.awaited->acceptsWaiters())))
    {
      plan.awaited->reserveWaiter();
      plan.awaited->waiters.push_back(std::move(*waiter));
      waiter.reset();
    }
    else
    {
      answerNow = state->answer(instant, algorithm, keyId, maxCandidates);
    }
  }
  catch (...)
  {
    // The waiter could not be stored: it is answered as unavailable below.
    answerNow.reset();
  }

  if (plan.begun != nullptr)
  {
    Impl::launch(state, plan.begun, handle->refreshExecutor, handle->runtime);
  }

  if (waiter.has_value())
  {
    waiter->completion.complete(answerNow.has_value() ? std::move(*answerNow) : unavailable());
  }

  return std::nullopt;
}

auto JwksCache::resolve(jose::JwsAlgorithm algorithm, const std::optional<std::string> &keyId, std::size_t maxCandidates) const -> KeyResolution
{
  // From here on the call uses only what it holds: the destructor may run meanwhile.
  std::shared_ptr<const Handle> handle = handle_;
  const std::shared_ptr<Impl> state = handle->impl;
  const Impl::TimePoint instant = state->now();
  std::shared_ptr<BlockingLookup> lookup;
  KeyResolution cached;
  Impl::Plan plan;
  std::optional<SteadyTime> deadline;
  bool runsHere = false;
  try
  {
    const std::scoped_lock lock(state->mutex);
    cached = state->answer(instant, algorithm, keyId, maxCandidates);
    plan = state->planLocked(instant, cached.status, static_cast<bool>(handle->refreshExecutor));
    // Without a refresh executor the call runs the retrieval it needs on its own thread unless
    // it has started already (one the call has just begun has not): a call on a thread of the
    // blocking executor never waits for a task queued there behind itself.
    runsHere = plan.awaited != nullptr && !handle->refreshExecutor && plan.awaited->claim();
    if (plan.awaited != nullptr && !runsHere)
    {
      // A lookup sees at most one completed retrieval: the one it waits for answers it.
      lookup = std::make_shared<BlockingLookup>();
      plan.awaited->reserveWaiter();
      plan.awaited->waiters.push_back(Impl::Waiter {Impl::WaiterKind::kBlockingCall, algorithm, keyId, maxCandidates, completionOf(lookup)});
      deadline = plan.awaited->deadline;
    }
  }
  catch (...)
  {
    // Other lookups may wait for a retrieval this one has begun: it is handed over regardless.
    if (plan.begun != nullptr)
    {
      Impl::launch(state, plan.begun, handle->refreshExecutor, handle->runtime);
    }

    throw;
  }

  if (runsHere)
  {
    // Should the retrieval this call has begun overrun, its deadline still answers the callbacks
    // that wait for it. One begun by resolveAsync() gets its deadline from that lookup.
    if (plan.begun != nullptr)
    {
      if (const std::shared_ptr<runtime::Runtime> executors = Impl::executorsOf(handle->runtime); executors != nullptr)
      {
        Impl::armDeadline(state, plan.begun, executors);
      }
    }

    // Like a task, the retrieval run here keeps neither `refreshExecutor` nor the runtime.
    handle.reset();
    state->finish(plan.awaited, state->retrieve());
  }
  else
  {
    if (plan.begun != nullptr)
    {
      Impl::launch(state, plan.begun, handle->refreshExecutor, handle->runtime);
    }

    // A call that waits keeps neither `refreshExecutor` nor the runtime: the destructor, which
    // wakes it, then lets go of them itself.
    handle.reset();

    if (plan.awaited == nullptr)
    {
      // Answered from the cache; a stale set whose key is cached is refreshed in the background.
      return cached;
    }

    std::unique_lock<std::mutex> wait(lookup->mutex);
    const auto settled = [&lookup]() -> bool { return lookup->answer.has_value(); };
    if (deadline.has_value())
    {
      static_cast<void>(lookup->answered.wait_until(wait, *deadline, settled));
    }
    else
    {
      lookup->answered.wait(wait, settled);
    }

    if (lookup->answer.has_value())
    {
      return std::move(*lookup->answer);
    }
  }

  // The retrieval this call ran has ended, or the one it waits for still runs at its deadline
  // (the outage rule then answers): the cache answers as it is now.
  const Impl::TimePoint later = state->now();
  const std::scoped_lock lock(state->mutex);
  return state->answer(later, algorithm, keyId, maxCandidates);
}

}  // namespace mcp::auth::jwt

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)
