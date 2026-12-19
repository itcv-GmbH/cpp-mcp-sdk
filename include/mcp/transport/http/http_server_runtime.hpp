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

using HttpRequestHandler = std::function<ServerResponse(const ServerRequest &)>;
/// A runner-injected guarded hop for the deferred second pass: the runner supplies it and it
/// runs @p body on the handler executor under the runner's transport guard, the guard frame
/// acquired inside the posted task. An empty hop (no runner installed one) makes the transport
/// run a deferred continuation inline, exactly as before.
using GuardedSecondPassHop = std::function<void(std::function<void()>)>;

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

  /// Installs a handler that answers every request before it returns; it runs on a runtime
  /// I/O thread. Replaces a handler set with setDeferrableRequestHandler().
  auto setRequestHandler(HttpRequestHandler handler) -> void;
  /// Installs a handler that may answer a request later without holding an I/O worker.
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
  /// once that timeout answered the request. A request whose first handler call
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
  auto start() -> void;
  /// Stops the server: no connection is accepted any more, idle connections are
  /// ended, and stop() waits for the request handlers that run - a stop() called
  /// from inside a handler does not wait for that handler - so no handler starts
  /// once it returned. That guarantee holds for the call that ends the run: a
  /// stop() that comes while another one is under way returns at once, waits for
  /// nothing and gives no such guarantee. Callers that need it serialise their
  /// stop() calls or rely on the return of the call that ended the run. A request
  /// a setDeferrableRequestHandler() handler deferred is closed without an
  /// answer; one deferred under setFrameHoldingDeferrableRequestHandler() is
  /// waited for as described there. Blocks only the calling thread.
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
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace mcp::transport::http