#pragma once

#include <functional>
#include <memory>

#include <mcp/detail/completion.hpp>
#include <mcp/export.hpp>
#include <mcp/transport/http/http_client_options.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>

namespace mcp::transport::http
{

using HttpRequestHandler = std::function<ServerResponse(const ServerRequest &)>;

namespace detail
{
struct HttpClientRuntimeAccess;
}  // namespace detail

class MCP_SDK_EXPORT HttpClientRuntime
{
public:
  explicit HttpClientRuntime(HttpClientOptions options);
  ~HttpClientRuntime();

  HttpClientRuntime(const HttpClientRuntime &) = delete;
  auto operator=(const HttpClientRuntime &) -> HttpClientRuntime & = delete;
  HttpClientRuntime(HttpClientRuntime &&other) noexcept;
  auto operator=(HttpClientRuntime &&other) noexcept -> HttpClientRuntime &;

  /// Runs one exchange and blocks the calling thread until it has ended.
  ///
  /// A response that is read whole is exchanged by the calling thread alone: no runtime takes
  /// part, so the call can be made on any thread and at any time. With
  /// `ServerRequest::streamResponse` the exchange runs on the I/O executor of
  /// `HttpClientOptions::runtime` (the shared runtime when unset), which goes on reading the
  /// live stream after the call has returned; such a call is not for a thread of that
  /// executor and not for the thread that drives a manual runtime. It throws
  /// `std::runtime_error` at once when that runtime is shut down, also when the shutdown comes
  /// while the call waits for the head of the response.
  [[nodiscard]] auto execute(const http::ServerRequest &request) const -> http::ServerResponse;

  /// Starts one exchange and returns at once. @p completion gets the response, or the failure
  /// with the exception execute() would have thrown, on a thread of the runtime's I/O executor;
  /// it must not block. The application's `dnsResolver` and `addressFilter` run on the
  /// runtime's blocking executor. `request.cancellation` ends the exchange from any thread; an
  /// exchange that was cancelled (also by cancelInFlight()) calls neither of the two again.
  ///
  /// The shutdown of the runtime does not end an exchange in flight, as it runs no completion,
  /// and nothing ends it afterwards: it stays in the runtime's stopped I/O executor until the
  /// runtime is destroyed. @p completion then gets `dropped` (on the thread that destroys the
  /// runtime, unless @p completion has an executor of its own). The shared runtime is never
  /// destroyed, nor is a runtime that @p completion itself keeps alive.
  auto asyncExecute(http::ServerRequest request, ::mcp::detail::Completion<http::ServerResponse> completion) const -> void;

  /// Aborts every exchange currently in flight on this runtime (resolve,
  /// connect, TLS handshake, request write, header read, or whole-body read).
  /// Safe to call from any thread; does not affect later execute() calls.
  auto cancelInFlight() const noexcept -> void;

private:
  friend struct detail::HttpClientRuntimeAccess;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mcp::transport::http