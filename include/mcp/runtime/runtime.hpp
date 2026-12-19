#pragma once

#include <cstddef>
#include <memory>
#include <string_view>

#include <boost/asio/any_io_executor.hpp>
#include <mcp/export.hpp>
#include <mcp/runtime/runtime_options.hpp>

namespace mcp::runtime
{

/**
 * @brief Owns or adopts the execution contexts used by MCP clients, servers, and transports.
 *
 * A `Runtime` exposes three executors:
 * - `ioExecutor()`: protocol strands, timers, and non-blocking transport I/O.
 * - `handlerExecutor()`: user request handlers, callback strands, and task work.
 * - `blockingExecutor()`: synchronous user hooks that may block a thread.
 *
 * On a manual runtime (`Runtime::manual()`), no worker threads exist; nothing executes until the
 * caller drives it via `poll()` or `runOne()`. Blocking public methods (such as `future.get()` or
 * synchronous typed client calls) must not be called from the driving thread of a manual runtime.
 */
class MCP_SDK_EXPORT Runtime
{
public:
  /// Implementation state (pimpl) - incomplete in this header. The name is public so
  /// src/runtime/runtime.cpp can name the executors nested in it: Asio turns its
  /// deduced executor traits off on MSVC/C++17, and there the boost::asio::traits
  /// specializations at the end of that file need the type names (pipelines
  /// 32671/32677/32683). Incomplete here, so nothing outside can use it.
  struct State;

  /// Creates a private multi-threaded runtime configured by @p options.
  ///
  /// A runtime that a static object constructed before the first runtime holds is joined after the
  /// schema library's statics are destroyed: its workers still validate during exit against schemas
  /// compiled before while the bounded compiled-schema cache still holds them, but a schema compile
  /// they start then (also for a schema the cache has evicted) is refused with a diagnostic.
  [[nodiscard]] static auto create(RuntimeOptions options = {}) -> std::shared_ptr<Runtime>;

  /// Returns the process-wide default runtime, created lazily on first use and shut down at exit.
  [[nodiscard]] static auto shared() -> std::shared_ptr<Runtime>;

  /// Creates a deterministic single-threaded runtime with no background threads.
  [[nodiscard]] static auto manual() -> std::shared_ptr<Runtime>;

  /// Wraps caller-supplied executors without taking ownership of their threads.
  [[nodiscard]] static auto adopt(boost::asio::any_io_executor ioExec, boost::asio::any_io_executor handlerExec, boost::asio::any_io_executor blockingExec)
    -> std::shared_ptr<Runtime>;

  ~Runtime() noexcept;

  Runtime(const Runtime &) = delete;
  auto operator=(const Runtime &) -> Runtime & = delete;
  Runtime(Runtime &&) = delete;
  auto operator=(Runtime &&) -> Runtime & = delete;

  /// Executor for protocol strands, timers, and socket I/O.
  [[nodiscard]] auto ioExecutor() const -> boost::asio::any_io_executor;

  /// Executor for user handlers, callback strands, and task work.
  [[nodiscard]] auto handlerExecutor() const -> boost::asio::any_io_executor;

  /// Executor for synchronous user-supplied hooks that may block.
  [[nodiscard]] auto blockingExecutor() const -> boost::asio::any_io_executor;

  /// True if this runtime was created with `Runtime::manual()`.
  [[nodiscard]] auto isManual() const noexcept -> bool;

  /// True once `shutdown()` has been requested on this runtime.
  [[nodiscard]] auto isShutdown() const noexcept -> bool;

  /// Manual runtime only: executes all currently ready handlers without blocking.
  /// @throws std::logic_error if called on a non-manual runtime.
  auto poll() -> std::size_t;

  /// Manual runtime only: executes at most one currently ready handler without blocking.
  /// @throws std::logic_error if called on a non-manual runtime.
  auto runOne() -> std::size_t;

  /// Stops owned execution contexts, joins owned threads (when called from outside),
  /// and drains operations submitted directly to `ioExecutor()`, `handlerExecutor()`, or
  /// `blockingExecutor()` so unexecuted and subsequently posted work is destroyed without running.
  /// A thread that is inside a handler or a hook of the application, or inside a send of the
  /// legacy HTTP+SSE fallback that waits for its peer, is joined when that has returned: stop
  /// the clients and servers that use the runtime before the runtime. A host name lookup of an
  /// authorization or discovery request that is already inside the system resolver is joined
  /// when the resolver returns (at most four at a time); lookups still queued are dropped.
  ///
  /// Boost.Asio's `execution_context::shutdown()` runs only when the runtime and all live
  /// executors/strands/timers referencing it are destroyed, so concurrent `strand` and
  /// `steady_timer` operations never race `shutdown()`. Callers must cancel timers and avoid
  /// self-referential `strand` capture cycles before `shutdown()`.
  auto shutdown() noexcept -> void;

  /// Reports a background failure through the configured ErrorReporter, if any.
  auto reportError(std::string_view component, std::string_view detail) const noexcept -> void;

private:
  friend struct RuntimeIoAccess;

  struct WorkerGroup;
  Runtime(std::shared_ptr<State> state, std::unique_ptr<WorkerGroup> workers) noexcept;

  std::shared_ptr<State> state_;
  std::unique_ptr<WorkerGroup> workers_;
};

}  // namespace mcp::runtime
