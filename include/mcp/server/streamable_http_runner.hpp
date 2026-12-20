#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include <mcp/export.hpp>
#include <mcp/server/server_factory.hpp>
#include <mcp/server/streamable_http_server_runner_options.hpp>

namespace mcp::server
{

/**
 * @brief Serves the servers a ServerFactory builds over Streamable HTTP.
 *
 * @section Thread Safety
 *
 * @par Thread-Safety Classification: Thread-safe
 *
 * start(), stop(), isRunning(), localPort(), streamCount() and pendingSessionCount() may be
 * called from any thread, also from a handler or the task work of the runner's servers; what
 * start() does while a stop() is in progress is described at start(). The
 * runner creates no thread: its transport runs on `options.runtime` (see
 * StreamableHttpServerRunnerOptions::runtime), and each server runs its handlers and task
 * work on the runtime its own configuration names, side by side by default. A closed or
 * evicted session's server is stopped without a wait on the thread that closed it. What
 * stop() and the destructor guarantee is described at stop().
 *
 * The stateless server, which serves the requests and notifications of the stateless protocol
 * revision, is built by the factory on the thread of the first stateless message; no other
 * thread waits for it. The messages that arrive meanwhile wait, at most 1024 notifications among
 * them (the next one is refused with HTTP 400), and are handed to the server in the order they
 * arrived, after the first: a request is dispatched at once, a notification is posted to the
 * handler executor, where its handler runs. With more than one handler thread their handlers then
 * run side by side; with jsonrpc::HandlerConcurrency::kSerial the request handlers run one at a
 * time in the order the requests were handed on, and a notification's handler is not ordered
 * with them. A build that fails calls the factory once: the first message fails with it (a
 * request is answered with an error, a notification refused with HTTP 400), each waiting request
 * is answered with an error, each waiting notification is reported to the error reporter and
 * dropped, and the next message that arrives starts a new build. Once stop() has begun no waiting
 * message reaches the server.
 */
class MCP_SDK_EXPORT StreamableHttpServerRunner final
{
public:
  explicit StreamableHttpServerRunner(ServerFactory serverFactory);
  StreamableHttpServerRunner(ServerFactory serverFactory, StreamableHttpServerRunnerOptions options);

  ~StreamableHttpServerRunner();

  StreamableHttpServerRunner(const StreamableHttpServerRunner &) = delete;
  auto operator=(const StreamableHttpServerRunner &) -> StreamableHttpServerRunner & = delete;
  /// The moved-to runner carries on with the other runner's state, running
  /// or not. The moved-from runner is left empty: isRunning() is false,
  /// localPort(), streamCount() and pendingSessionCount() return 0, stop()
  /// and its destructor do nothing, start() and options() throw
  /// std::logic_error. Move assignment first shuts down the assigned-to
  /// runner as its destructor would.
  StreamableHttpServerRunner(StreamableHttpServerRunner &&other) noexcept;
  auto operator=(StreamableHttpServerRunner &&other) noexcept -> StreamableHttpServerRunner &;

  /// Builds one server from the factory and runs its start validators
  /// (Server::validateStart) before accepting connections: a refusal is
  /// reported to `transportOptions.http.errorReporter` and rethrown, and the
  /// runner stays stopped. The validated server serves the first session or
  /// the stateless requests. A start() that comes while a stop() is in
  /// progress waits until that stop() has returned, and then starts the
  /// runner; one made from inside the runner's work (as listed at stop())
  /// while a stop() is in progress throws std::logic_error instead, because
  /// that stop() waits for the work it is made from. One made on any other
  /// thread of the runtime, or inside the runtime's shutdown() (in code the
  /// shutdown runs or in an object it destroys), throws std::runtime_error once
  /// the runtime is shut down, because that stop() then waits until the
  /// runtime's threads are joined or for that shutdown(). A start() while the
  /// runner runs does nothing.
  auto start() -> void;
  /// Stops the runner: its transport accepts no connection any more, the tasks
  /// of its servers are cancelled and their outbound requests end, a request
  /// whose handler does not run (one that has not started, or a legacy handler
  /// whose future is still pending) is answered with an error, and stop()
  /// waits for the request handlers, the work of its servers and its own tasks
  /// that run - not for the work it is called from, so the runner's handlers and
  /// task work may call it - so no handler starts once it returned. A stop()
  /// that comes while another one is in progress waits until that one has ended
  /// the run and returns with the same guarantees; the destructor does the same.
  /// A stop() or a destruction made from inside the runner's work (the handling
  /// of a request, the server factory, a route handler and the report of what
  /// it threw included; a handler, task work or callback of any of its servers;
  /// an I/O thread of its runtime) returns at once instead while another stop()
  /// is in progress, because that one waits for the work it is made from.
  /// isRunning() is false from the moment a stop() begins; it does not tell
  /// that the stop has finished. A stop() that ends the run from inside the
  /// work that is to answer a request returns only once
  /// `transportOptions.http.deferredRequestTimeout` answered that request (see
  /// transport::http::HttpServerRuntime::setFrameHoldingDeferrableRequestHandler()).
  /// On a runtime that is shut down, stop() and the destructor do not wait for
  /// answers that nothing delivers any more (see
  /// transport::http::HttpServerRuntime::stop()), and one made on a thread of
  /// the runtime while another stop() is in progress returns once the runtime
  /// is shut down, because that one then waits for its thread; so does one made
  /// inside the runtime's shutdown() (in code the shutdown runs or in an object
  /// it destroys), because that one then waits for that shutdown().
  auto stop() noexcept -> void;
  [[nodiscard]] auto isRunning() const noexcept -> bool;
  [[nodiscard]] auto localPort() const noexcept -> std::uint16_t;
  [[nodiscard]] auto options() const -> const StreamableHttpServerRunnerOptions &;

  /// Number of stream records the runner's transport holds
  /// (transport::http::StreamableHttpServer::streamCount()).
  [[nodiscard]] auto streamCount() const -> std::size_t;

  /// Number of sessions for which the runner's transport has queued server
  /// messages without a stream (transport::http::StreamableHttpServer::pendingSessionCount()).
  [[nodiscard]] auto pendingSessionCount() const -> std::size_t;

private:
  struct Impl;
  /// Shared with the request frames that run on it, so the runner's last handle may be
  /// released inside one of its own callbacks (a token verifier, a handler).
  std::shared_ptr<Impl> impl_;
};

}  // namespace mcp::server
