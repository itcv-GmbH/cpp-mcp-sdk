#pragma once

#include <cstddef>
#include <functional>

#include <mcp/detail/cancel_source.hpp>
#include <mcp/runtime/runtime.hpp>

namespace mcp::runtime
{

/// What the SDK's transports and helpers need to know about a runtime beyond its public
/// interface.
struct RuntimeIoAccess
{
  /// Threads of a runtime's host name lookups (postLookup()).
  static constexpr std::size_t kLookupThreads = 4;

  [[nodiscard]] static auto isIoStopped(const Runtime &runtime) noexcept -> bool;
  [[nodiscard]] static auto runningInHandlerThread(const Runtime &runtime) noexcept -> bool;
  /// True when the calling thread is running a handler of the runtime's I/O context -
  /// the executor the accept chains and the session strands hang off. A caller inside
  /// such a handler is the thread a handler queued on that context has to wait for.
  [[nodiscard]] static auto runningInIoThread(const Runtime &runtime) noexcept -> bool;
  [[nodiscard]] static auto isHandlerStopped(const Runtime &runtime) noexcept -> bool;
  /// True when the calling thread runs a handler of one of the runtime's own contexts: one of
  /// its worker threads, or the thread that drives a manual runtime. Never for an adopted
  /// runtime, which has no context of its own. A shutdown() called on any other thread waits
  /// until the runtime's worker threads are joined.
  [[nodiscard]] static auto runningInOwnThread(const Runtime &runtime) noexcept -> bool;
  /// True for a runtime made by Runtime::adopt(): its executors and the threads that run them
  /// are the application's, and its shutdown stops none of them.
  [[nodiscard]] static auto isAdopted(const Runtime &runtime) noexcept -> bool;

  /// Cancelled by the runtime's shutdown() on the thread that calls it (also one of the runtime's
  /// own threads), once the runtime's own contexts are stopped (an adopted runtime has none) and
  /// before its threads are joined; a registration made after that runs at once. For what waits
  /// for work that the runtime's threads will no longer do.
  [[nodiscard]] static auto shutdownToken(const Runtime &runtime) noexcept -> ::mcp::detail::CancelToken;

  /// True while the calling thread is inside the runtime's shutdown(), the destructor's
  /// included, or drains the work a shutdown left queued (on a manual runtime: in poll() or
  /// runOne() once it is shut down). What a shutdown ends is completed on that thread: it
  /// completes futures and the SDK's own completions there, and leaves callbacks of the
  /// application queued for the next thread that drains them.
  [[nodiscard]] static auto runningInShutdown(const Runtime &runtime) noexcept -> bool;

  /// Hands @p lookup, a system resolver call that blocks its thread until the query ends, to an
  /// idle one of the runtime's kLookupThreads lookup threads, which run nothing else and start
  /// with the first call. False when no lookup thread is idle, when the runtime has none
  /// (manual, adopted, or they could not be started) and when it is shut down: @p lookup is
  /// then destroyed without running, and the caller makes the lookup itself. A lookup thus
  /// never waits behind another, and one that stalls holds its thread alone: neither the I/O
  /// executor, on whose context the runtime's transports resolve their hosts, nor any other
  /// pool waits for it. The lookup threads are started once; a thread that cannot be started
  /// is reported to the runtime's ErrorReporter, and those that did start serve the lookups. At
  /// a shutdown the lookup threads destroy the lookups not started yet without running them;
  /// the shutdown joins the threads after the lookups they are making.
  [[nodiscard]] static auto postLookup(const Runtime &runtime, std::function<void()> lookup) -> bool;
};

}  // namespace mcp::runtime
