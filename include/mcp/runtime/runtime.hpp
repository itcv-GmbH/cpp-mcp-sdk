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
 * - `ioExecutor()`: socket I/O, connection strands and timers.
 * - `handlerExecutor()`: request and notification handlers, ordered callback queues and task work.
 * - `blockingExecutor()`: work that may block a thread, such as synchronous hooks of the
 *   application.
 *
 * On a manual runtime (`Runtime::manual()`), no worker threads exist; nothing executes until the
 * caller drives it via `poll()` or `runOne()`. Blocking public methods (such as `future.get()` or
 * synchronous typed client calls) must not be called from the driving thread of a manual runtime.
 *
 * @section Thread Safety
 *
 * @par Thread-Safety Classification: Thread-safe
 *
 * Every method may be called from any thread; poll() and runOne() are for the thread that
 * drives a manual runtime. An adopted runtime (`adopt()`) owns no thread. shutdown() and the
 * destructor of a runtime that owns threads join them when called from outside them; called on
 * one of the runtime's own threads they return without joining, and the threads end on their
 * own.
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
  ///
  /// The first call registers the runtimes' exit handler with `std::atexit`; see `shared()`.
  [[nodiscard]] static auto create(RuntimeOptions options = {}) -> std::shared_ptr<Runtime>;

  /// Returns the process-wide default runtime, created lazily on first use. Never null.
  ///
  /// The shared runtime is never destroyed. The exit handler that the first `create()` (or
  /// `shared()`) registers with `std::atexit` shuts it down while the process exits, before the
  /// schema library's statics are destroyed: exit handlers registered after it run, and static
  /// objects constructed after it are destroyed, while the shared runtime still runs. From then
  /// on `shared()` returns it shut down: in the destructor of a static object constructed before
  /// the first runtime, in an exit handler registered before, and on a thread still running.
  /// Work posted to it is destroyed unrun, and a call of the SDK that needs it fails at once. A
  /// call already in flight when it shut down is not ended by the shutdown (see `shutdown()`): an
  /// application thread still blocked in one stays blocked until the process ends. A shared
  /// runtime first asked for after that handler ran, or when `std::atexit` refused the handler,
  /// is returned shut down as well; so is one whose `shutdown()` anybody called: it is not
  /// created again.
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

  /// Executor for socket I/O, connection strands and timers.
  [[nodiscard]] auto ioExecutor() const -> boost::asio::any_io_executor;

  /// Executor for handlers, ordered callback queues and task work.
  [[nodiscard]] auto handlerExecutor() const -> boost::asio::any_io_executor;

  /// Executor for work that may block a thread.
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
  /// legacy HTTP+SSE fallback that waits for its peer, is joined when that has returned. A host
  /// name lookup of an authorization or discovery request that is already inside the system
  /// resolver is joined when the resolver returns (at most four at a time); lookups still queued
  /// are dropped.
  ///
  /// A call of the SDK that needs the runtime fails at once after its shutdown. A call already in
  /// flight is not ended by the shutdown (its timeout timer no longer runs), except
  /// `transport::http::HttpClientRuntime::execute()` of a response that stays open, which
  /// throws: stop the clients, servers and runners that use the runtime before the runtime.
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
