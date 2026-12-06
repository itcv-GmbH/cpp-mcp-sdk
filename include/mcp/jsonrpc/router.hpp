#pragma once

#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <boost/asio/thread_pool.hpp>
#include <mcp/detail/completion.hpp>
#include <mcp/export.hpp>
#include <mcp/jsonrpc/async_request_handler.hpp>
#include <mcp/jsonrpc/handler_types.hpp>
#include <mcp/jsonrpc/message_functions.hpp>
#include <mcp/jsonrpc/outbound_request_options.hpp>
#include <mcp/jsonrpc/request.hpp>
#include <mcp/jsonrpc/request_context.hpp>
#include <mcp/jsonrpc/responder.hpp>
#include <mcp/jsonrpc/router_enums.hpp>
#include <mcp/jsonrpc/router_options.hpp>

namespace mcp::jsonrpc
{

/**
 * @brief JSON-RPC message routing and dispatch over a `mcp::runtime::Runtime`.
 *
 * @section Thread Safety
 *
 * @par Thread-Safety Classification: Thread-safe
 *
 * `Router` is a handle over a shared strand-confined protocol core:
 * - Routing tables, request correlation, outbound timers, and promise fulfilment execute on a
 *   protocol strand over `Runtime::ioExecutor()`.
 * - `dispatchInbound()` invokes request handlers on `Runtime::handlerExecutor()` (pending legacy
 *   `std::future` handlers are awaited on `Runtime::blockingExecutor()`); synchronous
 *   `dispatchRequest()` invokes the handler inline on the calling thread on threaded runtimes and
 *   on `Runtime::handlerExecutor()` on `Runtime::manual()`.
 * - Asynchronous response callbacks execute in order on a callback strand over
 *   `Runtime::handlerExecutor()`; `dispatchNotification()` runs inline on the calling thread on
 *   threaded runtimes and on the callback strand on `Runtime::manual()`.
 * - `stop()` and `~Router()` are safe to call from any thread, including inside a router callback.
 */
class MCP_SDK_EXPORT Router
{
public:
  using ResponseCallback = std::function<void(Response)>;

  explicit Router(RouterOptions options = {});
  ~Router() noexcept;

  Router(const Router &) = delete;
  Router(Router &&) = delete;
  auto operator=(const Router &) -> Router & = delete;
  auto operator=(Router &&) -> Router & = delete;

  auto setOutboundMessageSender(OutboundMessageSender sender) -> void;

  [[deprecated("Ignored; configure RouterOptions::runtime instead")]]
  // NOLINTNEXTLINE(readability-convert-member-functions-to-static)
  auto applySharedPools(const std::shared_ptr<boost::asio::thread_pool> &completionPool, const std::shared_ptr<boost::asio::thread_pool> &timeoutPool) -> void
  {
    if (static_cast<bool>(completionPool) != static_cast<bool>(timeoutPool))
    {
      throw std::invalid_argument("applySharedPools requires both completionPool and timeoutPool, or neither");
    }
  }

  auto registerRequestHandler(std::string method, RequestHandler handler) -> void;
  auto registerRequestHandler(std::string method, AsyncRequestHandler handler) -> void;
  auto registerAsyncRequestHandler(std::string method, AsyncRequestHandler handler) -> void;
  [[nodiscard]] auto adaptRequestHandler(RequestHandler handler) const -> AsyncRequestHandler;
  auto registerNotificationHandler(std::string method, NotificationHandler handler) -> void;
  auto unregisterHandler(const std::string &method) -> bool;

  auto dispatchRequest(const RequestContext &context, const Request &request) -> std::future<Response>;
  auto dispatchInbound(const RequestContext &context, const Request &request, ::mcp::detail::Completion<Response> completion) -> void;
  auto dispatchNotification(const RequestContext &context, const Notification &notification) -> void;

  auto sendRequest(const RequestContext &context, Request request, OutboundRequestOptions options = {}) -> std::future<Response>;
  auto sendRequest(const RequestContext &context, Request request, OutboundRequestOptions options, ResponseCallback callback) -> void;
  auto asyncSendRequest(const RequestContext &context, Request request, OutboundRequestOptions options, ::mcp::detail::Completion<Response> completion) -> void;

  auto sendNotification(const RequestContext &context, Notification notification) const -> void;
  auto dispatchResponse(const RequestContext &context, const Response &response) -> bool;

  /// Closes the router, completes all pending outbound and inbound requests with @p reason,
  /// and waits for active callbacks (except frames on the calling stack) to finish.
  auto stop(std::string_view reason = "Router stopped before response was received.") noexcept -> void;

  /// Aborts all currently in-flight outbound requests with an internal error carrying @p reason
  /// and rejects subsequent outbound requests with the same error.
  auto stopOutboundRequests(std::string_view reason = "Router stopped before response was received.") -> void;

  /// Aborts one in-flight outbound request immediately, cancelling its timeout timer and completing
  /// its future/callback with an internal error response.
  auto abortInFlightRequest(const RequestId &requestId, std::string_view reason) -> bool;

  /// Aborts every currently in-flight outbound request immediately, cancelling all timeout timers
  /// and completing their futures/callbacks with an internal error.
  auto abortAllInFlightRequests(std::string_view reason) -> std::size_t;

  /// Completes every currently pending inbound request immediately with an internal error carrying
  /// @p reason without permanently closing the router to future dispatches.
  auto abortAllInboundRequests(std::string_view reason = "Router stopped before request handler completed.") -> std::size_t;

  /// Waits until all currently active router callbacks (except frames on the calling stack) finish,
  /// without permanently closing the router.
  auto waitForActiveCallbacks() noexcept -> void;

  auto emitProgress(
    const RequestContext &context, const Request &request, double progress, std::optional<double> total = std::nullopt, std::optional<std::string> message = std::nullopt) -> bool;

  auto emitProgress(const RequestContext &context,
                    const RequestId &progressToken,
                    double progress,
                    std::optional<double> total = std::nullopt,
                    std::optional<std::string> message = std::nullopt) -> bool;

private:
  class Core;
  std::shared_ptr<Core> core_;
};

}  // namespace mcp::jsonrpc
