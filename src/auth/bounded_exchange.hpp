#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <mcp/auth/authorization_discovery_request.hpp>
#include <mcp/auth/authorization_discovery_result.hpp>
#include <mcp/auth/discovery_http_response.hpp>
#include <mcp/auth/discovery_http_types.hpp>
#include <mcp/auth/discovery_security_policy.hpp>
#include <mcp/detail/async_scope.hpp>
#include <mcp/detail/cancel_source.hpp>
#include <mcp/export.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/transport/http/http_client_options.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>

// Private to the library's authorization and discovery sources: the name resolution and the
// HTTP exchange of a metadata, token or registration request, each ended by its deadline
// whatever the resolver or the peer do, or earlier by a stop once it is delivered, and neither
// waiting for a thread of a pool that its caller may hold to get its result. Exported only so
// that the test binary links in a shared build.

namespace mcp::auth::detail
{

/// How a bounded operation ended without its result.
enum class BoundedFailure : std::uint8_t
{
  /// The operation failed by itself (the resolver's error, for instance).
  kFailed,
  /// Its deadline passed first.
  kTimedOut,
  /// The caller's stop came first.
  kStopped,
};

/// Thrown by resolveHost() and exchangeHttp() when they end without a result of their own.
class MCP_SDK_EXPORT BoundedOperationError : public std::runtime_error
{
public:
  BoundedOperationError(BoundedFailure failure, const std::string &message);

  [[nodiscard]] auto failure() const noexcept -> BoundedFailure;

private:
  BoundedFailure failure_;
};

/// Now plus @p timeout; none when @p timeout is not positive or the deadline does not fit the
/// clock (a huge timeout must not wrap into one that already passed).
[[nodiscard]] MCP_SDK_EXPORT auto deadlineAfter(std::chrono::milliseconds timeout) -> std::optional<std::chrono::steady_clock::time_point>;

/// The one answer that blocked callers wait for. Any party offers one, from any thread and
/// without blocking; the first offer is the answer and later offers are dropped. A waiting
/// thread is woken by the answer or by its own deadline, and blocks no other thread.
template<typename T>
class Answer
{
public:
  using Outcome = std::variant<T, std::exception_ptr>;

  Answer()
  {
    // A scope that was just made is open: the hold is always taken.
    static_cast<void>(scope_.tryAcquireRaw());
  }

  Answer(const Answer &) = delete;
  auto operator=(const Answer &) -> Answer & = delete;
  Answer(Answer &&) = delete;
  auto operator=(Answer &&) -> Answer & = delete;

  ~Answer()
  {
    if (!answered_.load(std::memory_order_acquire))
    {
      scope_.releaseRaw();
    }
  }

  /// Makes @p outcome the answer unless there is one already; returns whether it did.
  auto offer(Outcome outcome) noexcept -> bool
  {
    if (answered_.exchange(true, std::memory_order_acq_rel))
    {
      return false;
    }

    try
    {
      outcome_ = std::move(outcome);
    }
    catch (...)
    {
      outcome_.template emplace<1>(std::current_exception());
    }
    // Releasing the hold publishes the outcome to every waiting thread.
    scope_.releaseRaw();
    return true;
  }

  /// Waits for the answer until @p deadline (unset: as long as it takes). Null when the deadline
  /// passed first; any number of threads may wait.
  [[nodiscard]] auto waitUntil(const std::optional<std::chrono::steady_clock::time_point> &deadline) -> const Outcome *
  {
    if (!scope_.joinUntil(deadline))
    {
      return nullptr;
    }
    return &outcome_;
  }

  /// Whether there is an answer already: work whose result nobody waits for any more can be
  /// skipped.
  [[nodiscard]] auto answered() const noexcept -> bool { return answered_.load(std::memory_order_acquire); }

  /// For the one thread that waits: the answer, or @p onDeadline when @p deadline passed first.
  [[nodiscard]] auto take(const std::optional<std::chrono::steady_clock::time_point> &deadline, Outcome onDeadline) -> Outcome
  {
    if (!scope_.joinUntil(deadline))
    {
      static_cast<void>(offer(std::move(onDeadline)));
      // The party whose offer won releases the hold right after it stored the outcome.
      scope_.join();
    }
    return std::move(outcome_);
  }

private:
  /// Has one hold until the answer is stored; the waiting threads join it for that.
  mcp::detail::AsyncScope scope_;
  std::atomic<bool> answered_ {false};
  /// Written once, by the first offer, before the hold is released.
  Outcome outcome_ {};
};

/// Looks up the addresses of a host, as numeric literals, blocking the calling thread as the
/// system resolver does; throws when the lookup fails.
using HostLookup = std::function<std::vector<std::string>(const std::string &host)>;

/// What bounds one resolveHost() call and where it runs.
struct HostResolution
{
  /// Deadline of the resolution, from the call on. Not positive: none.
  std::chrono::milliseconds timeout {0};
  /// Whose lookup threads make the lookup and whose I/O executor delivers the stop. Unset:
  /// runtime::Runtime::shared().
  std::shared_ptr<runtime::Runtime> runtime;
  /// Ends the resolution early when it is cancelled, once a thread of the runtime's I/O executor
  /// delivers it (see resolveHost()).
  mcp::detail::CancelToken stop;
  /// Unset: the system resolver.
  HostLookup lookup;
};

/// The addresses of @p host as numeric literals, in the resolver's order without duplicates;
/// empty when the lookup found none.
///
/// The lookup runs on an idle one of the runtime's lookup threads, which make host lookups alone
/// (runtime::RuntimeIoAccess::postLookup()); the calling thread only waits for its answer, at
/// most until the deadline or the stop, also when the lookup itself does not end (a stalled
/// system resolver). Such a lookup holds its lookup thread until the resolver gives up; a
/// lookup whose caller has gone before it started is not made. The runtime's transports resolve
/// on its I/O context, which no lookup holds. The call needs no other thread of the runtime, so
/// it may be made from any thread, a thread of a runtime included. A shutdown of the runtime
/// answers the call: a lookup not started yet is dropped ("dropped" kFailed) before the lookup
/// threads are joined, one in progress answers when the resolver returns.
///
/// When no lookup thread is idle (every one makes a lookup, a stalled one included), on a
/// runtime without lookup threads (manual, adopted, or one whose lookup threads could not be
/// started), on one that is shut down, and at the end of the shared runtime at process exit, the
/// calling thread makes the lookup itself: then the system resolver alone bounds it, and the
/// deadline and the stop are looked at only before it.
///
/// The stop reaches a call that waits for a lookup thread through a thread of the runtime's I/O
/// executor, as soon as one is free to run it: not while the application holds all of them, and
/// never once the runtime is shut down or on a manual runtime that nobody drives meanwhile (the
/// thread that drives it may be the one waiting here). The deadline then ends the call.
/// @throws BoundedOperationError kTimedOut, kStopped, or kFailed with the resolver's error.
[[nodiscard]] MCP_SDK_EXPORT auto resolveHost(std::string_view host, const HostResolution &how) -> std::vector<std::string>;

/// One HTTP exchange of HttpClientRuntime::execute() whose response is read whole: the calling
/// thread runs it alone, on a context of its own, the application's `dnsResolver` and
/// `addressFilter` included, and it needs no thread of any runtime. It may therefore be made
/// from any thread, a thread of a runtime or the one that drives a manual runtime included,
/// and while the process exits.
///
/// `options.requestTimeout` bounds it from the call on. Without `options.dnsResolver` the host
/// is looked up by resolveHost() on `options.runtime` (the shared runtime when unset) with the
/// time left and @p stop, so the deadline and the stop also end a stalled system resolver; only
/// where resolveHost() itself runs the lookup on the calling thread does the resolver alone
/// bound it. @p stop ends the exchange from any thread, and the call sets `request.cancellation`
/// itself. A thread of the I/O executor of `options.runtime` (the shared runtime when unset)
/// delivers the stop, as soon as one is free to run it: not while the application holds all of
/// them, and never once the runtime is shut down or on a manual runtime that nobody drives
/// meanwhile (the thread that drives it may be the one exchanging here); the deadline then ends
/// the exchange. The application's resolver and address policy are not interrupted.
/// @throws what HttpClientRuntime::execute() throws for the exchange (HttpClientAddressBlockedError
/// when the address policy refuses every candidate); BoundedOperationError kTimedOut when the
/// deadline ended it (also after a stop that had not been delivered), kStopped when the stop
/// did, kFailed when the name resolution failed.
[[nodiscard]] MCP_SDK_EXPORT auto exchangeHttp(transport::http::HttpClientOptions options, transport::http::ServerRequest request, const mcp::detail::CancelToken &stop = {})
  -> transport::http::ServerResponse;

/// fetchDiscoveryResource() whose DNS check and built-in HTTP exchange also end when @p stop is
/// cancelled and delivered (see exchangeHttp()); a custom fetcher is not interrupted, but no hop
/// is sent after the stop.
[[nodiscard]] auto fetchDiscoveryResource(const std::string &url,
                                          const DiscoveryHttpFetcher &fetcher,
                                          const DiscoveryDnsResolver &resolver,
                                          const DiscoverySecurityPolicy &policy,
                                          std::size_t maxResponseBytes,
                                          const mcp::detail::CancelToken &stop) -> DiscoveryHttpResponse;

/// discoverAuthorizationMetadata() whose retrievals also end when @p stop is cancelled (see the
/// fetchDiscoveryResource() overload above).
[[nodiscard]] auto discoverAuthorizationMetadata(const AuthorizationDiscoveryRequest &request, const mcp::detail::CancelToken &stop) -> AuthorizationDiscoveryResult;

}  // namespace mcp::auth::detail
