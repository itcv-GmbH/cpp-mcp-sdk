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
  /// teardown. Bounded by the deferral's own completion and by
  /// HttpServerOptions::deferredRequestTimeout. Replaces a handler set with
  /// setDeferrableRequestHandler(). The runner's request path installs this form.
  auto setFrameHoldingDeferrableRequestHandler(HttpDeferrableRequestHandler handler) -> void;
  auto start() -> void;
  auto stop() noexcept -> void;
  [[nodiscard]] auto isRunning() const noexcept -> bool;
  [[nodiscard]] auto localPort() const noexcept -> std::uint16_t;

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace mcp::transport::http