#pragma once

#include <chrono>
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

namespace detail
{
struct RouterAccess;
}  // namespace detail

/**
 * @brief JSON-RPC message routing and dispatch over a `mcp::runtime::Runtime`.
 *
 * @section Thread Safety
 *
 * @par Thread-Safety Classification: Thread-safe
 *
 * `Router` is a handle over a shared protocol core:
 * - Routing tables and request correlation are guarded by one internal lock. The lock is never
 *   held while user code runs, so every method may be called from any thread, including from a
 *   handler or callback of the same router.
 * - Outbound request timeouts run on `Runtime::ioExecutor()`.
 * - `dispatchInbound()` invokes request handlers on `Runtime::handlerExecutor()`: side by side,
 *   or with `RouterOptions::handlerConcurrency = HandlerConcurrency::kSerial` one at a time in the
 *   ordered queue of the callbacks below. A pending legacy `std::future` is awaited on
 *   `Runtime::blockingExecutor()`. On `Runtime::manual()` that is the
 *   thread that polls: `Runtime::poll()` waits there until the future is ready, so a handler that
 *   answers later should be an `AsyncRequestHandler`. Synchronous `dispatchRequest()` invokes the
 *   handler inline on the calling thread on threaded runtimes and on `Runtime::handlerExecutor()`
 *   on `Runtime::manual()`.
 * - Progress callbacks and asynchronous response callbacks execute one at a time, in order, on
 *   `Runtime::handlerExecutor()`; `dispatchNotification()` runs notification method handlers
 *   inline on the calling thread on threaded runtimes and in that same order on
 *   `Runtime::manual()`.
 * - Once the handler executor no longer runs (after `Runtime::shutdown()`), callbacks that are
 *   still queued run on the next thread that queues a callback or waits for them: inside
 *   `stop()`, `stopOutboundRequests()`, `waitForActiveCallbacks()`, the destructor, or the call
 *   that produced the callback, such as `dispatchResponse()`. Completions then run on the calling
 *   thread too, whatever executor they are bound to.
 * - `Runtime::shutdown()` ends every outbound request in flight, with or without a timeout,
 *   with the error response "Runtime shut down before response was received.". Its future is
 *   ready, and a `detail::Completion` of it has run, when `Runtime::shutdown()` returns; both
 *   happen on the thread inside it. The shutdown does not run its response callback: it queues
 *   it, and the callback runs once on the next thread named above; at the latest the destructor
 *   runs it. When the shutdown lets go of the router's last reference (a function posted to the
 *   runtime that never ran holds it, for example), the destructor, and with it the callback,
 *   runs on the thread inside `Runtime::shutdown()`: keep a reference to the router past the
 *   shutdown, or stop it first, to keep the callback off that thread. A request whose send was
 *   still queued is not sent.
 * - A handler that runs on a handler thread or on a manual runtime and calls `stop()`,
 *   `stopOutboundRequests()` or `waitForActiveCallbacks()` runs the queued callbacks itself,
 *   nested in the handler.
 * - On `Runtime::manual()` nothing runs until the runtime is polled. `stop()`,
 *   `stopOutboundRequests()` and `waitForActiveCallbacks()` do not poll it: they run the queued
 *   callbacks on the calling thread, and work that is posted and not yet polled does nothing once
 *   the router has stopped.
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
  // NOLINTNEXTLINE(readability-convert-member-functions-to-static,performance-unnecessary-value-param)
  auto applySharedPools(std::shared_ptr<boost::asio::thread_pool> completionPool, std::shared_ptr<boost::asio::thread_pool> timeoutPool) -> void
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
  /// Dispatches @p request to its handler on the handler executor. A request that is refused
  /// completes @p completion before this call returns.
  auto dispatchInbound(const RequestContext &context, const Request &request, ::mcp::detail::Completion<Response> completion) -> void;
  auto dispatchNotification(const RequestContext &context, const Notification &notification) -> void;
  /// Dispatches @p notification like `dispatchNotification()`, but runs its method handler in the
  /// ordered callback queue too (see `queueCallback()`), on every runtime. For callers that must
  /// not run user code on the calling thread, such as the thread a transport reads on.
  auto queueNotification(const RequestContext &context, const Notification &notification) -> void;

  auto sendRequest(const RequestContext &context, Request request, OutboundRequestOptions options = {}) -> std::future<Response>;
  auto sendRequest(const RequestContext &context, Request request, OutboundRequestOptions options, ResponseCallback callback) -> void;
  /// Sends @p request through the outbound sender on the handler executor. A request that is
  /// refused completes @p completion before this call returns. When the runtime shuts down while
  /// the request is in flight, @p completion runs on the thread inside `Runtime::shutdown()`,
  /// whatever executor it is bound to: it must not block and must not call application code; a
  /// completion that hands its result to application code queues it (see `queueCallback()`).
  auto asyncSendRequest(const RequestContext &context, Request request, OutboundRequestOptions options, ::mcp::detail::Completion<Response> completion) -> void;
  /// Sends @p request like the future-returning `sendRequest()`: the outbound sender runs on the
  /// calling thread, inside this call (on `Runtime::manual()`: when the runtime is polled).
  /// @p completion receives the response; a request that is refused completes it before this call
  /// returns. At a shutdown of the runtime @p completion runs as `asyncSendRequest()` says.
  auto sendRequestInline(const RequestContext &context, Request request, OutboundRequestOptions options, ::mcp::detail::Completion<Response> completion) -> void;

  auto sendNotification(const RequestContext &context, Notification notification) const -> void;
  auto dispatchResponse(const RequestContext &context, const Response &response) -> bool;

  /// Closes the router, completes all pending outbound requests with @p reason, waits for active
  /// handlers, senders, callbacks and completions that are being delivered to finish, and then
  /// fails the inbound requests that are still unanswered. Frames on the calling stack, and
  /// callbacks queued behind a callback on the calling stack, are not waited for. Two threads that
  /// call this from inside a handler or callback do not wait for each other. The call returns once
  /// no other thread is inside a call to this router, so threads that keep calling the router keep
  /// it waiting.
  auto stop(std::string_view reason = "Router stopped before response was received.") noexcept -> void;

  /// Aborts all currently in-flight outbound requests with an internal error carrying @p reason,
  /// rejects subsequent outbound requests with the same error, and waits like
  /// `waitForActiveCallbacks()`, so no outbound sender call is still running when it returns.
  auto stopOutboundRequests(std::string_view reason = "Router stopped before response was received.") -> void;

  /// Aborts one in-flight outbound request immediately, cancelling its timeout timer and completing
  /// its future/callback with an internal error response.
  auto abortInFlightRequest(const RequestId &requestId, std::string_view reason) -> bool;

  /// For an outbound sender that returned and learns afterwards that @p requestId was not sent:
  /// completes the request like a sender that threw, with @p detail as the error data. Returns
  /// false when the request is no longer in flight.
  auto failOutboundRequest(const RequestId &requestId, std::string_view detail) -> bool;

  /// Aborts every currently in-flight outbound request immediately, cancelling all timeout timers
  /// and completing their futures/callbacks with an internal error.
  auto abortAllInFlightRequests(std::string_view reason) -> std::size_t;

  /// Completes every pending inbound request whose handler is not running with an internal error
  /// carrying @p reason, without permanently closing the router to future dispatches. Handlers
  /// of these requests that have not started yet do not run. A request whose handler is running
  /// is left to that handler, which answers it itself; `dispatchRequest()` on a threaded runtime
  /// starts its handler when it admits the request.
  auto abortAllInboundRequests(std::string_view reason = "Router stopped before request handler completed.") -> std::size_t;

  /// Refuses every inbound request from now on, for good, with an internal error carrying
  /// @p reason, whatever else is wrong with the request, and completes the pending ones whose
  /// handler has not started yet with the same error: those handlers do not run. A handler that
  /// has started goes on, and its request stays pending; a request that `dispatchRequest()`
  /// admitted on a threaded runtime counts as started. It does not wait: it completes the
  /// requests it fails before it returns, on the calling thread unless the completion is bound
  /// to an executor, where it then runs. It leaves outbound requests and notifications alone.
  auto stopInboundRequests(std::string_view reason = "Router stopped before request handler started.") -> std::size_t;

  /// Waits until all currently active router handlers, senders and callbacks finish and the queued
  /// callbacks have run, without permanently closing the router. The exceptions listed for
  /// `stop()` apply.
  auto waitForActiveCallbacks() noexcept -> void;

  /// `waitForActiveCallbacks()` that gives up after @p timeout. Returns false when a handler,
  /// sender or callback was still running then. Queued callbacks that this call runs itself
  /// (see the class comment) are not bounded by @p timeout.
  [[nodiscard]] auto waitForActiveCallbacks(std::chrono::milliseconds timeout) noexcept -> bool;

  /// Runs @p callback in the ordered callback queue of this router: one at a time, behind the
  /// response and progress callbacks queued before it, on `Runtime::handlerExecutor()`, under the
  /// rules the class comment gives for those callbacks. `stop()`, `stopOutboundRequests()` and
  /// `waitForActiveCallbacks()` wait for it. A callback queued after `stop()` still runs. What it
  /// throws goes to the error reporter.
  auto queueCallback(std::function<void()> callback) -> void;

  auto emitProgress(
    const RequestContext &context, const Request &request, double progress, std::optional<double> total = std::nullopt, std::optional<std::string> message = std::nullopt) -> bool;

  auto emitProgress(const RequestContext &context,
                    const RequestId &progressToken,
                    double progress,
                    std::optional<double> total = std::nullopt,
                    std::optional<std::string> message = std::nullopt) -> bool;

private:
  friend struct detail::RouterAccess;

  class Core;
  std::shared_ptr<Core> core_;
};

}  // namespace mcp::jsonrpc
