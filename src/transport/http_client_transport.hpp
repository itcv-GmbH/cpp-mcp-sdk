#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

#include "mcp/auth/access_token_provider.hpp"
#include "mcp/detail/completion.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/runtime/runtime.hpp"
#include "mcp/transport/http/streamable_http_client.hpp"
#include "mcp/transport/http/streamable_http_client_options.hpp"
#include "mcp/transport/transport.hpp"
#include "transport/http/streamable_http_client_access.hpp"

// Private to the SDK: its Streamable HTTP client transport, as mcp::client::Client uses it.

namespace mcp::transport::detail
{

/// The SDK's Streamable HTTP client transport. Its asyncSend() returns once the request is
/// built: the exchange runs on the runtime's I/O executor, and the application's hooks (token
/// provider, waitBeforeReconnect, a RequestExecutor that blocks) on its blocking executor.
/// The GET listen stream is read the same way, without a thread of its own.
class HttpClientTransport : public Transport
{
public:
  using Transport::asyncSend;

  /// asyncSend() with the token provider to use for this message; the one of the options when null.
  virtual auto asyncSend(jsonrpc::Message message, std::shared_ptr<auth::AccessTokenProvider> tokenProvider, ::mcp::detail::Completion<void> completion) -> void = 0;

  /// Cancels request @p requestId the Streamable HTTP way (2026-07-28 cancellation.md: "Closing
  /// the SSE response stream is the cancellation signal"): ends the response stream of that
  /// request, also one whose response has not arrived yet. Returns false, and ends nothing,
  /// when the negotiated revision does not cancel that way: the caller then sends
  /// `notifications/cancelled`.
  [[nodiscard]] virtual auto closeRequestStream(const jsonrpc::RequestId &requestId) noexcept -> bool = 0;

  /// True when the calling thread is inside a call this transport made: a hook of the
  /// application (token provider, waitBeforeReconnect, a RequestExecutor that blocks), a call
  /// that the executor of the exchanges made into the application
  /// (HttpClientTransportConfig::isInExecutorCall) or the inbound handler. stop() waits for
  /// such a call, unless it is itself called from inside it.
  [[nodiscard]] virtual auto isCallingThreadInside() const noexcept -> bool = 0;

  /// stop() that at @p deadline stops waiting for the calls this transport made into the
  /// application (the inbound handler, the hooks, the error reporter, what the executor of the
  /// exchanges calls); empty: never. False when such a call was still running then. The
  /// transport has stopped all the same: nothing is in flight and no further call starts, but
  /// the session DELETE has not been sent. The next stopUntil() or stop() that is not itself
  /// made from inside such a call waits for the call and sends the DELETE.
  [[nodiscard]] virtual auto stopUntil(const std::optional<std::chrono::steady_clock::time_point> &deadline) noexcept -> bool = 0;
};

struct HttpClientTransportConfig
{
  http::StreamableHttpClientOptions options;
  /// The executor of the HTTP exchanges: the application's `requestExecutor`, or the SDK's own
  /// `asyncRequestExecutor`. With the latter, `requestExecutor` may name the same executor as
  /// a call that blocks (see StreamableHttpClientAccess::make()).
  http::StreamableHttpClient::RequestExecutor requestExecutor;
  http::detail::StreamableHttpClientAccess::AsyncRequestExecutor asyncRequestExecutor;
  /// Where the transport's operations and timers run; null: the shared runtime.
  std::shared_ptr<runtime::Runtime> runtime;
  /// Gets every message of the server.
  std::function<void(const jsonrpc::Message &)> inboundMessageHandler;
  /// False: the handler is called on the thread that has the message (an I/O thread of the
  /// runtime, or the caller of send()) and must not block. True: from the runtime's threads it
  /// is called on the handler executor instead, one message at a time.
  bool inboundMessageHandlerMayBlock = false;
  /// For an `asyncRequestExecutor` that itself calls into the application (the SDK's own
  /// executor calls `dnsResolver` and `addressFilter`): returns once no such call is in
  /// progress, or at the deadline when one is given (false then). An exchange that was
  /// cancelled before must make no such call afterwards. stop() waits with it once it has
  /// cancelled the operations. May be empty.
  std::function<bool(const std::optional<std::chrono::steady_clock::time_point> &)> waitForExecutorCalls;
  /// True when the calling thread is inside such a call. May be empty.
  std::function<bool()> isInExecutorCall;
};

auto makeHttpClientTransport(HttpClientTransportConfig config) -> std::shared_ptr<HttpClientTransport>;

}  // namespace mcp::transport::detail
