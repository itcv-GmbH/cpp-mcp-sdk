#pragma once

#include <cstdint>
#include <functional>
#include <memory>

#include <mcp/export.hpp>
#include <mcp/transport/http/deferrable_request_handler.hpp>
#include <mcp/transport/http/http_server_options.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>

namespace mcp::transport::http
{

struct HttpServerRuntimeAccess;

using HttpRequestHandler = std::function<ServerResponse(const ServerRequest &)>;
/// A runner-injected guarded hop for the deferred second pass: the runner supplies it and it
/// runs @p body on the handler executor under the runner's transport guard, the guard frame
/// acquired inside the posted task. Without a hop the runtime runs a deferred continuation
/// inline on the strand of the request's connection.
using GuardedSecondPassHop = std::function<void(std::function<void()>)>;

/**
 * @brief An HTTP/1.1 server, plain or over TLS, on a runtime::Runtime (HttpServerOptions::runtime).
 *
 * @section Thread Safety
 *
 * @par Thread-Safety Classification: Thread-safe
 *
 * start(), stop(), isRunning(), localPort() and effectiveRuntime() may be called from any
 * thread, also from inside a request handler; what start() does while a stop() is under way
 * is described at start(). Install the handlers before start().
 * Connections are accepted and read on the runtime's I/O executor. Request handlers run on
 * its handler executor, several at a time, never under a lock of the server; the server
 * creates no thread of its own. What stop() guarantees is described at stop(); the destructor
 * and move assignment stop a running server first.
 */
class MCP_SDK_EXPORT HttpServerRuntime
{
public:
  explicit HttpServerRuntime(HttpServerOptions options = {});
  ~HttpServerRuntime();

  HttpServerRuntime(const HttpServerRuntime &) = delete;
  auto operator=(const HttpServerRuntime &) -> HttpServerRuntime & = delete;
  /// Takes over `other`'s server, running or not, and leaves `other` empty. An empty runtime may be
  /// destroyed, assigned to, stopped (nothing happens) and queried (not running, port 0); setting a
  /// handler on it or starting it throws std::logic_error.
  HttpServerRuntime(HttpServerRuntime &&other) noexcept;
  /// Stops this runtime first, as stop() does, then takes over `other`'s server and leaves `other`
  /// empty.
  auto operator=(HttpServerRuntime &&other) noexcept -> HttpServerRuntime &;

  /// Installs a handler that answers every request before it returns; it runs on the handler
  /// executor of the runtime and holds that thread until it returns. Replaces a handler set
  /// with setDeferrableRequestHandler().
  auto setRequestHandler(HttpRequestHandler handler) -> void;
  /// Installs a handler that may answer a request later without holding a thread.
  /// Replaces a handler set with setRequestHandler().
  auto setDeferrableRequestHandler(HttpDeferrableRequestHandler handler) -> void;
  /// Installs a deferrable handler whose deferred request holds its handler-scope
  /// frame across the deferral: while the answer of a deferred request has not
  /// been delivered, stop() waits for that delivery instead of settling the wait
  /// (cancel skips), so an answer an in-flight handler produces is never lost to
  /// teardown. That holds for a handler call that was still running when stop()
  /// came and deferred afterwards, and for a handler entered on a later pass,
  /// after StreamableHttpServer::handleRequestDeferrable() parked the request for
  /// its bearer-token verification. The wait ends with the answer, or with
  /// HttpServerOptions::deferredRequestTimeout, which answers 503 (no bound when
  /// that timeout is not positive); a stop() that ends the run and is called by
  /// the work that is to give a deferred request's answer therefore returns only
  /// once that timeout answered the request. So does a stop() that comes while
  /// another one is under way and is called, outside a handler of this runtime,
  /// by the thread that is to call the deferred request's resume function: it
  /// waits for the stop() under way, which waits for that answer. A request whose first handler call
  /// stopped the runtime itself and then deferred is closed without an answer.
  /// The one request stop() answers itself is one still parked for its
  /// verification, before any handler was entered: 503 "Server is shutting
  /// down." at once, without waiting for the verifier.
  /// Replaces a handler set with setDeferrableRequestHandler(). The runner's
  /// request path installs this form.
  auto setFrameHoldingDeferrableRequestHandler(HttpDeferrableRequestHandler handler) -> void;
  /// Installs the runner-injected guarded hop the delivery path uses for a deferred second
  /// pass (see GuardedSecondPassHop). Setup-time injection; the runner owns the hook.
  auto setGuardedSecondPassHop(GuardedSecondPassHop hop) -> void;
  /// Starts the server. A start() that comes while a stop() is under way waits
  /// until that stop() has returned, and then starts the server; one called from
  /// inside a handler of this runtime, or on an I/O thread of its runtime, while a
  /// stop() is under way throws std::logic_error instead, because that stop()
  /// waits for the handler or may need the thread. One called on any other thread
  /// of the runtime, or inside the runtime's shutdown(), throws
  /// std::runtime_error once the runtime is shut down
  /// (runtime::Runtime::shutdown()), because that stop() then waits until the
  /// runtime's threads are joined and the shutdown has ended its requests. A
  /// start() while the server runs does nothing.
  auto start() -> void;
  /// Stops the server: no connection is accepted any more, idle connections are
  /// ended, and stop() waits for the request handlers that run - a stop() called
  /// from inside a handler does not wait for that handler - so no handler starts
  /// once it returned. A stop() that comes while another one is under way waits
  /// until that one has ended the run and returns with the same guarantee; the
  /// destructor does the same. A stop() called from inside a handler of this
  /// runtime, or on an I/O thread of its runtime, returns at once instead while
  /// another one is under way, because that one waits for the handler or may
  /// need the thread. isRunning() is false from the moment a stop() begins; it
  /// does not tell that the stop has finished. A request a
  /// setDeferrableRequestHandler() handler deferred is closed without an
  /// answer; one deferred under setFrameHoldingDeferrableRequestHandler() is
  /// waited for as described there. On a runtime that is shut down
  /// (runtime::Runtime::shutdown()) nothing delivers a deferred answer any more:
  /// stop() and the destructor then wait until that shutdown has joined the
  /// runtime's threads - none when called on one of them - and for the handler
  /// calls that still run on other threads, and the requests that wait for an
  /// answer get none. Their connections are shut down where no other thread can
  /// still run them: after the shutdown has joined the threads of a runtime that
  /// has threads, and from inside the poll() of a manual runtime. Otherwise - an
  /// adopted runtime, whose shutdown joins none of the application's threads, a
  /// stop() on a thread of the runtime, or outside the poll() of a manual one - a
  /// connection is left to the thread that may still be inside one of its
  /// handlers, which may still answer its request. A connection is released once
  /// the context it runs on goes: the runtime, or the application's context of an
  /// adopted runtime. Work handed to a connection that the shut-down runtime runs
  /// no more (the continuation passed to a resume function, a handler's answer) is
  /// destroyed unrun: on the thread that shuts the runtime down, or, handed over
  /// after that, on the thread that hands it over. On an adopted runtime, work
  /// handed over before the shutdown stays with the application's context, which
  /// still runs it or destroys it with itself; work that waits there behind other
  /// work of the same connection goes with the context unrun, because the
  /// connection goes on to it through the shut-down runtime's executor. A stop()
  /// that comes while another one is under way and is called on any other thread
  /// of the runtime, or inside the runtime's shutdown() (the destructor of a
  /// server whose last reference the shutdown lets go of), returns once the
  /// runtime is shut down, because the other one then waits for that thread or
  /// that shutdown. Blocks only the calling thread.
  auto stop() noexcept -> void;
  [[nodiscard]] auto isRunning() const noexcept -> bool;
  [[nodiscard]] auto localPort() const noexcept -> std::uint16_t;
  /// The runtime the running server's Asio operations hang off: the application's
  /// (HttpServerOptions::runtime), else the process-shared default, resolved at
  /// start(). The runner posts notification handler execution to its
  /// handlerExecutor() - the same executor its sessions' deferred second passes
  /// run on - keeping a posted handler on the transport guard's and the
  /// per-producer FIFO's executor. Empty before start().
  [[nodiscard]] auto effectiveRuntime() const -> std::shared_ptr<runtime::Runtime>;

private:
  friend struct HttpServerRuntimeAccess;

  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace mcp::transport::http