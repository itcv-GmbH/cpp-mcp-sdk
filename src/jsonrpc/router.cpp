#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/jsonrpc/router.hpp"

#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/thread_pool.hpp>

#include "mcp/detail/thread_boundary.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/handler_types.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/outbound_request_options.hpp"
#include "mcp/jsonrpc/progress_update.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/router_enums.hpp"
#include "mcp/jsonrpc/router_options.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/util/cancellation.hpp"
#include "mcp/util/cancellation/cancelled_notification.hpp"
#include "mcp/util/progress.hpp"
#include "mcp/util/progress/progress_notification.hpp"

namespace mcp::jsonrpc
{
namespace detail
{

static constexpr const char *kDefaultSender = "__default_sender__";
// Session ids are visible ASCII only (0x21-0x7E), so a leading space keeps
// per-stream sender keys disjoint from session-keyed ones.
static constexpr std::string_view kStreamSenderPrefix = " stream:";
static constexpr std::size_t kIntegralRequestIdHashSeed = 0x9e3779b97f4a7c15ULL;
static constexpr std::size_t kStringRequestIdHashSeed = 0x85ebca6bULL;
static constexpr std::size_t kInboundCompletionWorkerCount = 4;

// Noexcept custom deleter for thread_pool that spawns a detached thread to perform deletion.
// This ensures:
// 1) The deleter itself is noexcept - no exceptions can escape shared_ptr destruction.
// 2) Each deletion is isolated in its own thread - no starvation from blocking deletes.
// 3) On thread creation failure, we leak the pool (acceptable tradeoff vs terminating).
// 4) Uses threadBoundary for exception safety and error reporting.
// 5) The deletion thread is detached so destructor returns immediately.
static void deleteThreadPoolWithReporter(boost::asio::thread_pool *pool, const ErrorReporter &errorReporter) noexcept
{
  try
  {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    std::thread deletionThread(::mcp::detail::threadBoundary(
      [pool]() noexcept -> void
      {
        try
        {
          // Stop the pool first to prevent new work, but don't join workers
          pool->stop();
          // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
          delete pool;
        }
        catch (...)
        {
          // Suppress exceptions during deletion
        }
      },
      errorReporter,
      "RouterDeletion"));
    deletionThread.detach();
  }
  // NOLINTNEXTLINE(bugprone-empty-catch)
  catch (...)
  {
    // Thread creation failed - leak the pool to avoid std::terminate.
    // This only happens under extreme memory pressure.
  }
}

// ~thread_pool() joins its workers, so it must never run on one of them: on
// POSIX the self-join fails and the pool is freed under the running worker, on
// Windows it waits for itself forever. The pools are handed to a helper thread,
// whose join returns once the worker has left its handler.
static void destroyThreadPoolsOffThread(std::vector<std::shared_ptr<boost::asio::thread_pool>> pools, const ErrorReporter &errorReporter)
{
  if (pools.empty())
  {
    return;
  }

  // A raw pointer, so that a failed thread start leaks the pools instead of
  // destroying them here.
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  const auto *handedOver = new std::vector<std::shared_ptr<boost::asio::thread_pool>>(std::move(pools));
  try
  {
    std::thread deletionThread(::mcp::detail::threadBoundary(
      [handedOver]() noexcept -> void
      {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        delete handedOver;
      },
      errorReporter,
      "RouterTimeoutPoolDeletion"));
    deletionThread.detach();
  }
  // NOLINTNEXTLINE(bugprone-empty-catch)
  catch (...)
  {
    // Thread creation failed: leak the pools.
  }
}

static auto senderKey(const RequestContext &context) -> std::string
{
  if (context.sessionId.has_value())
  {
    return *context.sessionId;
  }

  // Stateless Streamable HTTP: every request travels on its own
  // request-scoped response stream, so concurrent clients of one shared
  // stateless server never share a request-id scope.
  if (context.streamId.has_value())
  {
    return std::string(kStreamSenderPrefix) + *context.streamId;
  }

  return kDefaultSender;
}

/// True for requests dispatched under a stateless (2026-07-28+) revision.
/// Revisions are YYYY-MM-DD strings, so the comparison is chronological.
static auto isStatelessRequestContext(const RequestContext &context) -> bool
{
  return context.protocolVersion.size() == sdk::kProtocolVersion20260728.size() && context.protocolVersion >= sdk::kProtocolVersion20260728;
}

static auto requestIdToString(const RequestId &requestId) -> std::string
{
  if (std::holds_alternative<std::int64_t>(requestId))
  {
    return std::to_string(std::get<std::int64_t>(requestId));
  }

  return std::get<std::string>(requestId);
}

template<typename T>
static auto makeReadyFuture(T value) -> std::future<T>
{
  std::promise<T> promise;
  promise.set_value(std::move(value));
  return promise.get_future();
}

static auto parseProgressNotification(const Notification &notification) -> std::optional<ProgressUpdate>
{
  const std::optional<util::progress::ProgressNotification> parsed = util::progress::parseProgressNotification(notification);
  if (!parsed.has_value())
  {
    return std::nullopt;
  }

  ProgressUpdate update;
  update.progressToken = parsed->progressToken;
  update.progress = parsed->progress;
  update.total = parsed->total;
  update.message = parsed->message;
  update.additionalProperties = parsed->additionalProperties;
  return update;
}

static auto responseId(const Response &response) -> std::optional<RequestId>
{
  return std::visit(
    [](const auto &typedResponse) -> std::optional<RequestId>
    {
      using ResponseType = std::decay_t<decltype(typedResponse)>;
      if constexpr (std::is_same_v<ResponseType, SuccessResponse>)
      {
        return typedResponse.id;
      }

      return typedResponse.id;
    },
    response);
}

static auto makeInternalErrorResponse(const RequestId &requestId, std::string message, std::optional<std::string> data) -> Response
{
  std::optional<JsonValue> jsonData = std::nullopt;
  if (data.has_value())
  {
    jsonData = jsoncons::json(data->c_str());
  }
  return Response {makeErrorResponse(makeInternalError(jsonData, std::move(message)), requestId)};
}

static auto setPromiseValueNoThrow(std::promise<Response> &promise, Response response) noexcept -> void
{
  try
  {
    promise.set_value(std::move(response));
  }
  catch (...)
  {
    // Promise was already satisfied or has no shared state.
  }
}

static auto setPromiseCurrentExceptionNoThrow(std::promise<Response> &promise) noexcept -> void
{
  try
  {
    promise.set_exception(std::current_exception());
  }
  catch (...)
  {
    // Promise was already satisfied or has no shared state.
  }
}

static auto invokeProgressCallback(const ProgressCallback &progressCallback,
                                   const RequestContext &context,
                                   const std::optional<ProgressUpdate> &progressUpdate,
                                   const ErrorReporter &errorReporter) -> void
{
  if (!progressCallback || !progressUpdate.has_value())
  {
    return;
  }

  try
  {
    progressCallback(context, *progressUpdate);
  }
  catch (...)
  {
    reportCurrentException(errorReporter, "Router::dispatchNotification(progress)");
  }
}

static auto invokeNotificationHandler(const NotificationHandler &methodHandler, const RequestContext &context, const Notification &notification, const ErrorReporter &errorReporter)
  -> void
{
  if (!methodHandler)
  {
    return;
  }

  try
  {
    methodHandler(context, notification);
  }
  catch (...)
  {
    reportCurrentException(errorReporter, "Router::dispatchNotification(handler)");
  }
}

struct RouterTimeoutThreadFrame
{
  const Router *router = nullptr;
  RouterTimeoutThreadFrame *previous = nullptr;
};

static auto currentTimeoutThreadFrame() noexcept -> RouterTimeoutThreadFrame *&
{
  thread_local RouterTimeoutThreadFrame *head = nullptr;
  return head;
}

class RouterTimeoutThreadGuard
{
public:
  explicit RouterTimeoutThreadGuard(const Router &router) noexcept
    : frame_ {&router, currentTimeoutThreadFrame()}
  {
    currentTimeoutThreadFrame() = &frame_;
  }

  ~RouterTimeoutThreadGuard() noexcept { currentTimeoutThreadFrame() = frame_.previous; }

  RouterTimeoutThreadGuard(const RouterTimeoutThreadGuard &) = delete;
  auto operator=(const RouterTimeoutThreadGuard &) -> RouterTimeoutThreadGuard & = delete;
  RouterTimeoutThreadGuard(RouterTimeoutThreadGuard &&) = delete;
  auto operator=(RouterTimeoutThreadGuard &&) -> RouterTimeoutThreadGuard & = delete;

private:
  RouterTimeoutThreadFrame frame_;
};

}  // namespace detail

struct Router::TimeoutHandlerGate
{
  /// False once the router is being destroyed: the handler must not touch it.
  [[nodiscard]] auto enter() -> bool
  {
    const std::scoped_lock lock(mutex);
    if (closed)
    {
      return false;
    }
    ++active;
    return true;
  }

  auto leave() -> void
  {
    {
      const std::scoped_lock lock(mutex);
      --active;
    }
    condition.notify_all();
  }

  /// Refuses further handlers and waits until at most @p remaining still run.
  auto close(std::size_t remaining) -> void
  {
    std::unique_lock<std::mutex> lock(mutex);
    closed = true;
    condition.wait(lock, [this, remaining]() -> bool { return active <= remaining; });
  }

  std::mutex mutex;
  std::condition_variable condition;
  std::size_t active = 0;
  bool closed = false;
};

auto Router::RequestIdHash::operator()(const RequestId &requestId) const noexcept -> std::size_t
{
  if (std::holds_alternative<std::int64_t>(requestId))
  {
    return std::hash<std::int64_t> {}(std::get<std::int64_t>(requestId)) ^ detail::kIntegralRequestIdHashSeed;
  }

  return std::hash<std::string> {}(std::get<std::string>(requestId)) ^ detail::kStringRequestIdHashSeed;
}

auto Router::RequestIdEqual::operator()(const RequestId &left, const RequestId &right) const noexcept -> bool
{
  return left == right;
}

Router::Router(RouterOptions options)
  : inboundState_(std::make_shared<Router::InboundState>())
  , options_(std::move(options))
  , timeoutHandlerGate_(std::make_shared<Router::TimeoutHandlerGate>())
{
  // Prefer externally-provided shared pools. Dedicated pools are allocated lazily
  // on first use so applySharedPools() can inject shared pools after construction
  // without creating and immediately destroying temporary worker threads.
  if (options_.timeoutPool)
  {
    timeoutPool_ = options_.timeoutPool;
  }

  if (options_.completionPool)
  {
    inboundState_->completionPool = options_.completionPool;
  }
}

Router::~Router() noexcept
{
  try
  {
    std::vector<std::pair<RequestId, std::shared_ptr<std::promise<Response>>>> pendingInboundPromises;

    {
      const std::scoped_lock lock(inboundState_->mutex);
      inboundState_->shuttingDown = true;

      for (auto &entry : inboundState_->inboundResponsePromisesBySender)
      {
        for (auto &promiseEntry : entry.second)
        {
          pendingInboundPromises.emplace_back(promiseEntry.first, std::move(promiseEntry.second));
        }
      }

      inboundState_->inboundResponsePromisesBySender.clear();
      inboundState_->inboundRequestsBySender.clear();
      inboundState_->inboundRequestIdsByProgressTokenBySender.clear();
    }

    std::vector<std::shared_ptr<InFlightRequestState>> inFlightRequests;
    {
      const std::scoped_lock lock(mutex_);
      outboundStopped_ = true;
      inFlightRequests.reserve(inFlightRequests_.size());
      for (const auto &entry : inFlightRequests_)
      {
        inFlightRequests.push_back(entry.second);
      }

      inFlightRequests_.clear();
      requestIdsByProgressToken_.clear();
      pendingTaskCancellationByRequestId_.clear();
    }

    for (const auto &requestState : inFlightRequests)
    {
      if (requestState->timeoutTimer)
      {
        requestState->timeoutTimer->cancel();
        requestState->timeoutTimer.reset();
      }

      detail::setPromiseValueNoThrow(requestState->promise,
                                     detail::makeInternalErrorResponse(requestState->request.id, "Router shutdown before response was received.", std::nullopt));
    }

    inFlightRequests.clear();

    for (const auto &promiseEntry : pendingInboundPromises)
    {
      if (!promiseEntry.second)
      {
        continue;
      }

      detail::setPromiseValueNoThrow(*promiseEntry.second,
                                     detail::makeInternalErrorResponse(promiseEntry.first, "Router shutdown before request handler completed.", std::nullopt));
    }

    // Clear completion pool from inboundState to allow handler lambdas to finish
    // without keeping the pool alive. The pool itself will be leaked if handlers
    // don't complete, but this allows the destructor to return immediately.
    {
      const std::scoped_lock lock(inboundState_->mutex);
      inboundState_->completionPool = nullptr;
    }

    // Stop and join dedicated timeoutPool_ (if owned), and wait for the handlers
    // that run on a shared one, so no timeout handler can touch Router state
    // after destruction begins. A handler that destroys its own router is the
    // one handler that cannot be waited for.
    timeoutHandlerGate_->close(isCurrentThreadTimeoutWorker() ? 1U : 0U);
    stopTimeoutWorker();
    if (isCurrentThreadTimeoutWorker())
    {
      // This thread belongs to one of the pools below (stopTimeoutWorker() only
      // retired it), so their destructors must run elsewhere.
      std::vector<std::shared_ptr<boost::asio::thread_pool>> ownThreadPools;
      {
        const std::scoped_lock lock(mutex_);
        ownThreadPools.swap(retiredTimeoutPools_);
        if (timeoutPool_)
        {
          ownThreadPools.push_back(std::move(timeoutPool_));
        }
      }
      detail::destroyThreadPoolsOffThread(std::move(ownThreadPools), options_.errorReporter);
    }
    {
      const std::scoped_lock lock(mutex_);
      timeoutPool_.reset();
    }
    // The pool is kept alive by inboundState_ which handlers capture,
    // and will be cleaned up when handlers eventually complete.
    // This means the pool may be leaked if handlers never complete,
    // but the router destructor returns promptly as required.
  }
  catch (const std::exception &error)
  {
    static_cast<void>(error);
  }
}

auto Router::setOutboundMessageSender(OutboundMessageSender sender) -> void
{
  const std::scoped_lock lock(mutex_);
  outboundMessageSender_ = std::move(sender);
}

auto Router::applySharedPools(std::shared_ptr<boost::asio::thread_pool> completionPool, std::shared_ptr<boost::asio::thread_pool> timeoutPool) -> void
{
  // Both pools should be provided together. Partial replacement leaves asymmetric
  // ownership and is rejected to avoid mixing shared/dedicated lifetimes.
  if (static_cast<bool>(completionPool) != static_cast<bool>(timeoutPool))
  {
    throw std::invalid_argument("applySharedPools requires both completionPool and timeoutPool, or neither");
  }

  if (!timeoutPool)
  {
    return;
  }

  {
    const std::scoped_lock lock(mutex_);
    // Mark both as externally owned so ~Router / stopTimeoutWorker do not stop() them.
    options_.timeoutPool = timeoutPool;
    options_.completionPool = completionPool;
    timeoutPool_ = std::move(timeoutPool);
  }

  {
    const std::scoped_lock lock(inboundState_->mutex);
    inboundState_->completionPool = std::move(completionPool);
  }
}

auto Router::ensureTimeoutPoolLocked() -> void
{
  if (timeoutPool_)
  {
    return;
  }

  // Dedicated 1-thread timeout pool (created only when no shared pool was injected).
  timeoutPool_ = std::make_shared<boost::asio::thread_pool>(1);
}
auto Router::ensureCompletionPool() -> void
{
  {
    const std::scoped_lock lock(inboundState_->mutex);
    if (inboundState_->completionPool || inboundState_->shuttingDown)
    {
      return;
    }
  }

  // Dedicated 4-thread completion pool with custom deleter that destroys the pool
  // on a non-pool thread (avoids deadlock if ~thread_pool runs on a worker).
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  auto *rawPool = new boost::asio::thread_pool(detail::kInboundCompletionWorkerCount);
  const ErrorReporter errorReporter = options_.errorReporter;
  auto dedicatedPool = std::shared_ptr<boost::asio::thread_pool>(
    rawPool, [errorReporter](boost::asio::thread_pool *pool) noexcept -> void { detail::deleteThreadPoolWithReporter(pool, errorReporter); });

  {
    const std::scoped_lock lock(inboundState_->mutex);
    if (!inboundState_->completionPool && !inboundState_->shuttingDown)
    {
      inboundState_->completionPool = std::move(dedicatedPool);
    }
  }
}

auto Router::registerRequestHandler(std::string method, RequestHandler handler) -> void
{
  RequestHandler previous;
  {
    const std::scoped_lock lock(mutex_);
    auto &slot = requestHandlers_[std::move(method)];
    previous = std::move(slot);
    slot = std::move(handler);
  }
}

auto Router::registerNotificationHandler(std::string method, NotificationHandler handler) -> void
{
  NotificationHandler previous;
  {
    const std::scoped_lock lock(mutex_);
    auto &slot = notificationHandlers_[std::move(method)];
    previous = std::move(slot);
    slot = std::move(handler);
  }
}

auto Router::unregisterHandler(const std::string &method) -> bool
{
  RequestHandler removedRequest;
  NotificationHandler removedNotification;
  bool removedRequestHandler = false;
  bool removedNotificationHandler = false;
  {
    const std::scoped_lock lock(mutex_);
    if (const auto requestIt = requestHandlers_.find(method); requestIt != requestHandlers_.end())
    {
      removedRequest = std::move(requestIt->second);
      requestHandlers_.erase(requestIt);
      removedRequestHandler = true;
    }
    if (const auto notificationIt = notificationHandlers_.find(method); notificationIt != notificationHandlers_.end())
    {
      removedNotification = std::move(notificationIt->second);
      notificationHandlers_.erase(notificationIt);
      removedNotificationHandler = true;
    }
  }

  return removedRequestHandler || removedNotificationHandler;
}

auto Router::dispatchRequest(const RequestContext &context, const Request &request) -> std::future<Response>
{
  RequestHandler handler;
  const std::string sender = detail::senderKey(context);
  const auto responsePromise = std::make_shared<std::promise<Response>>();
  std::future<Response> responseFuture = responsePromise->get_future();

  {
    const std::scoped_lock lock(mutex_);

    // Legacy revisions: an id MUST NOT have been used before within the
    // session, so seen ids are kept for the session's lifetime. 2026-07-28
    // only forbids ids still awaiting a response (basic/index "Requests");
    // stateless requests are checked against in-flight ids below and leave
    // nothing behind once answered.
    if (!detail::isStatelessRequestContext(context))
    {
      auto &senderIds = seenRequestIdsBySender_[sender];
      const bool isNewId = senderIds.insert(request.id).second;
      if (!isNewId)
      {
        return detail::makeReadyFuture(Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate request id for sender within session."), request.id)});
      }
    }

    const auto requestHandlerIt = requestHandlers_.find(request.method);
    if (requestHandlerIt == requestHandlers_.end())
    {
      return detail::makeReadyFuture(Response {makeErrorResponse(makeMethodNotFoundError(), request.id)});
    }

    handler = requestHandlerIt->second;
  }

  const InboundRequestActivationResult inboundActivation = markInboundRequestActive(context, request, responsePromise);
  if (inboundActivation != InboundRequestActivationResult::kAccepted)
  {
    if (inboundActivation == InboundRequestActivationResult::kShuttingDown)
    {
      return detail::makeReadyFuture(Response {makeErrorResponse(makeInternalError(std::nullopt, "Router is shutting down."), request.id)});
    }

    if (inboundActivation == InboundRequestActivationResult::kDuplicateProgressToken)
    {
      return detail::makeReadyFuture(Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate progress token for active inbound request."), request.id)});
    }

    if (inboundActivation == InboundRequestActivationResult::kDuplicateRequestId)
    {
      return detail::makeReadyFuture(
        Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate request id for an in-flight request of this sender."), request.id)});
    }

    return detail::makeReadyFuture(
      Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Exceeded configured max concurrent in-flight inbound requests."), request.id)});
  }

  try
  {
    std::future<Response> handlerFuture = handler(context, request);

    ensureCompletionPool();

    // Check if we have a completion pool
    std::shared_ptr<boost::asio::thread_pool> completionPool;
    {
      const std::scoped_lock lock(inboundState_->mutex);
      completionPool = inboundState_->completionPool;
    }

    if (!completionPool)
    {
      completeInboundRequest(context, request.id);
      detail::setPromiseValueNoThrow(*responsePromise, Response {makeErrorResponse(makeInternalError(std::nullopt, "Router is shutting down."), request.id)});
      return responseFuture;
    }

    const std::shared_ptr<Router::InboundState> inboundState = inboundState_;

    // Wrap the post in try/catch because copying the lambda captures (e.g., context)
    // can throw std::bad_alloc, and we must not let exceptions escape.
    const RequestId localRequestId = request.id;
    try
    {
      // Create shared_ptr to context BEFORE the lambda to avoid copying context (which can throw).
      // Capturing shared_ptr by value is noexcept, and we mark the handler noexcept.
      const std::shared_ptr<RequestContext> contextPtr = std::make_shared<RequestContext>(context);
      // Construct lambda separately to ensure exception is caught by outer try/catch
      // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines) - Intentional capture of error reporter
      auto completionHandler =
        [inboundState, contextPtr, requestId = localRequestId, responsePromise = responsePromise, handlerFuture = std::move(handlerFuture), errorReporter = options_.errorReporter]() mutable noexcept
        -> void
      {
        // Wrap entire handler in try/catch to prevent any exceptions from escaping.
        // The noexcept specifier ensures no exceptions escape to the caller.
        try
        {
          try
          {
            Response response = handlerFuture.get();
#ifdef _MSC_VER
#  pragma warning(push)
#  pragma warning(disable : 4573)  // MSVC false positive: static method doesn't need 'this'
#endif
            Router::completeInboundRequest(inboundState, *contextPtr, requestId);
#ifdef _MSC_VER
#  pragma warning(pop)
#endif
            detail::setPromiseValueNoThrow(*responsePromise, std::move(response));
          }
          catch (...)
          {
#ifdef _MSC_VER
#  pragma warning(push)
#  pragma warning(disable : 4573)  // MSVC false positive: static method doesn't need 'this'
#endif
            Router::completeInboundRequest(inboundState, *contextPtr, requestId);
#ifdef _MSC_VER
#  pragma warning(pop)
#endif
            detail::setPromiseValueNoThrow(*responsePromise, Response {makeErrorResponse(makeInternalError(std::nullopt, "Request handler threw an exception."), requestId)});
            reportCurrentException(errorReporter, "Router::dispatchRequest");
          }
        }
        // NOLINTNEXTLINE(bugprone-empty-catch, bugprone-exception-escape)
        catch (...)
        {
          // Suppress any exceptions - must not escape the handler
        }
      };
      boost::asio::post(*completionPool, std::move(completionHandler));
    }
    catch (...)
    {
      // If posting fails (e.g., lambda construction throws), complete the request
      // with an error rather than letting the exception escape.
      try
      {
        Router::completeInboundRequest(inboundState, context, localRequestId);
      }
      catch (...)
      {
        // senderKey allocation failed under sustained OOM; erase by requestId across senders.
        const std::scoped_lock lock(inboundState->mutex);
        for (auto it = inboundState->inboundResponsePromisesBySender.begin(); it != inboundState->inboundResponsePromisesBySender.end();)
        {
          it->second.erase(localRequestId);
          it = it->second.empty() ? inboundState->inboundResponsePromisesBySender.erase(it) : std::next(it);
        }
        for (auto it = inboundState->inboundRequestsBySender.begin(); it != inboundState->inboundRequestsBySender.end();)
        {
          it->second.erase(localRequestId);
          it = it->second.empty() ? inboundState->inboundRequestsBySender.erase(it) : std::next(it);
        }
      }
      try
      {
        detail::setPromiseValueNoThrow(*responsePromise, Response {makeErrorResponse(makeInternalError(std::nullopt, "Failed to post completion handler."), localRequestId)});
      }
      catch (...)
      {
        detail::setPromiseCurrentExceptionNoThrow(*responsePromise);
      }
    }

    return responseFuture;
  }
  catch (...)
  {
    try
    {
      completeInboundRequest(context, request.id);
    }
    catch (...)
    {
      const std::scoped_lock lock(inboundState_->mutex);
      for (auto it = inboundState_->inboundResponsePromisesBySender.begin(); it != inboundState_->inboundResponsePromisesBySender.end();)
      {
        it->second.erase(request.id);
        it = it->second.empty() ? inboundState_->inboundResponsePromisesBySender.erase(it) : std::next(it);
      }
      for (auto it = inboundState_->inboundRequestsBySender.begin(); it != inboundState_->inboundRequestsBySender.end();)
      {
        it->second.erase(request.id);
        it = it->second.empty() ? inboundState_->inboundRequestsBySender.erase(it) : std::next(it);
      }
    }
    try
    {
      detail::setPromiseValueNoThrow(*responsePromise, Response {makeErrorResponse(makeInternalError(std::nullopt, "Request handler threw an exception."), request.id)});
    }
    catch (...)
    {
      detail::setPromiseCurrentExceptionNoThrow(*responsePromise);
    }
    reportCurrentException(options_.errorReporter, "Router::dispatchRequest(sync handler)");
    return responseFuture;
  }
}

auto Router::dispatchNotification(const RequestContext &context, const Notification &notification) -> void
{
  const std::optional<ProgressUpdate> progressUpdate = detail::parseProgressNotification(notification);
  const std::optional<util::cancellation::CancelledNotification> cancelledNotification = util::cancellation::parseCancelledNotification(notification);

  ProgressCallback progressCallback;
  if (progressUpdate.has_value())
  {
    const std::scoped_lock lock(mutex_);

    const auto requestIdByTokenIt = requestIdsByProgressToken_.find(progressUpdate->progressToken);
    if (requestIdByTokenIt != requestIdsByProgressToken_.end())
    {
      const auto inFlightRequestIt = inFlightRequests_.find(requestIdByTokenIt->second);
      if (inFlightRequestIt != inFlightRequests_.end())
      {
        const std::shared_ptr<InFlightRequestState> requestState = inFlightRequestIt->second;
        const bool monotonic = !requestState->lastObservedProgress.has_value() || progressUpdate->progress > *requestState->lastObservedProgress;
        if (monotonic)
        {
          requestState->lastObservedProgress = progressUpdate->progress;
          progressCallback = requestState->progressCallback;
        }
      }
    }
  }

  if (cancelledNotification.has_value())
  {
    const std::scoped_lock lock(inboundState_->mutex);
    const std::string sender = detail::senderKey(context);
    const auto senderRequestsIt = inboundState_->inboundRequestsBySender.find(sender);
    if (senderRequestsIt != inboundState_->inboundRequestsBySender.end())
    {
      const auto inboundRequestIt = senderRequestsIt->second.find(cancelledNotification->requestId);
      if (inboundRequestIt != senderRequestsIt->second.end() && inboundRequestIt->second.method != "initialize" && !inboundRequestIt->second.taskAugmented)
      {
        inboundRequestIt->second.cancelled = true;
      }
    }
  }

  NotificationHandler methodHandler;
  {
    const std::scoped_lock lock(mutex_);
    const auto notificationHandlerIt = notificationHandlers_.find(notification.method);
    if (notificationHandlerIt != notificationHandlers_.end())
    {
      methodHandler = notificationHandlerIt->second;
    }
  }

  detail::invokeProgressCallback(progressCallback, context, progressUpdate, options_.errorReporter);
  detail::invokeNotificationHandler(methodHandler, context, notification, options_.errorReporter);
}

auto Router::addInFlightRequest(const std::shared_ptr<InFlightRequestState> &inFlightRequest) -> std::optional<Response>
{
  const std::scoped_lock lock(mutex_);

  if (outboundStopped_)
  {
    return detail::makeInternalErrorResponse(inFlightRequest->request.id, outboundStopReason_, std::nullopt);
  }

  if (inFlightRequests_.size() >= options_.maxConcurrentInFlightRequests)
  {
    return Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Exceeded configured max concurrent in-flight outbound requests."), inFlightRequest->request.id)};
  }

  if (seenOutboundRequestIds_.find(inFlightRequest->request.id) != seenOutboundRequestIds_.end())
  {
    return Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate outbound request id within session."), inFlightRequest->request.id)};
  }

  if (inFlightRequest->progressToken.has_value() && requestIdsByProgressToken_.find(*inFlightRequest->progressToken) != requestIdsByProgressToken_.end())
  {
    return Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate progress token for active outbound request."), inFlightRequest->request.id)};
  }

  seenOutboundRequestIds_.insert(inFlightRequest->request.id);
  inFlightRequests_[inFlightRequest->request.id] = inFlightRequest;
  if (inFlightRequest->progressToken.has_value())
  {
    requestIdsByProgressToken_[*inFlightRequest->progressToken] = inFlightRequest->request.id;
  }

  return std::nullopt;
}

auto Router::popInFlightRequest(const RequestId &requestId, MarkIgnoredResponseId markIgnoredResponseId) -> std::shared_ptr<InFlightRequestState>
{
  const std::scoped_lock lock(mutex_);

  const auto inFlightIt = inFlightRequests_.find(requestId);
  if (inFlightIt == inFlightRequests_.end())
  {
    return nullptr;
  }

  std::shared_ptr<InFlightRequestState> inFlightRequest = inFlightIt->second;
  inFlightRequests_.erase(inFlightIt);

  if (markIgnoredResponseId == MarkIgnoredResponseId::kYes)
  {
    ignoredResponseIds_.insert(requestId);
  }

  if (inFlightRequest->progressToken.has_value())
  {
    requestIdsByProgressToken_.erase(*inFlightRequest->progressToken);
  }

  return inFlightRequest;
}

auto Router::armRequestTimeout(const std::shared_ptr<InFlightRequestState> &inFlightRequest, std::chrono::milliseconds timeout) -> void
{
  if (timeout.count() <= 0)
  {
    return;
  }

  const std::scoped_lock lock(mutex_);
  if (outboundStopped_)
  {
    return;
  }
  ensureTimeoutPoolLocked();
  if (timeoutPool_ == nullptr)
  {
    return;
  }

  const auto inFlightIt = inFlightRequests_.find(inFlightRequest->request.id);
  if (inFlightIt == inFlightRequests_.end())
  {
    return;
  }

  const auto timeoutTimer = std::make_shared<boost::asio::steady_timer>(timeoutPool_->get_executor());
  timeoutTimer->expires_after(timeout);
  inFlightIt->second->timeoutTimer = timeoutTimer;

  timeoutTimer->async_wait(
    [this, gate = timeoutHandlerGate_, requestId = inFlightRequest->request.id, errorReporter = options_.errorReporter](const auto &errorCode) -> void
    {
      // A wait that the destructor cancelled can be delivered after the router
      // is gone; the gate, not `this`, says whether it still exists.
      if (!gate->enter())
      {
        return;
      }

      {
        const detail::RouterTimeoutThreadGuard timeoutGuard(*this);
        try
        {
          if (!errorCode)
          {
            handleRequestTimeout(requestId);
          }
        }
        catch (...)
        {
          reportCurrentException(errorReporter, "Router::timeout callback");
        }
      }

      gate->leave();
    });
}

auto Router::handleRequestTimeout(const RequestId &requestId) -> void
{
  const std::shared_ptr<InFlightRequestState> timedOutRequest = popInFlightRequest(requestId, MarkIgnoredResponseId::kYes);
  if (timedOutRequest == nullptr)
  {
    return;
  }

  timedOutRequest->timeoutTimer.reset();

  if (timedOutRequest->cancelOnTimeout && timedOutRequest->request.method != "initialize" && timedOutRequest->taskAugmented && !timedOutRequest->taskId.has_value())
  {
    // Publish the pending task-cancellation context BEFORE completing the
    // response promise: a peer that races a late CreateTaskResult against
    // the timeout must find the entry as soon as the future is observable.
    const std::scoped_lock lock(mutex_);
    pendingTaskCancellationByRequestId_[requestId] = timedOutRequest->context;
  }

  detail::setPromiseValueNoThrow(timedOutRequest->promise, detail::makeInternalErrorResponse(requestId, "Request timed out.", std::nullopt));

  if (!timedOutRequest->cancelOnTimeout || timedOutRequest->request.method == "initialize")
  {
    return;
  }

  if (timedOutRequest->taskAugmented)
  {
    if (timedOutRequest->taskId.has_value())
    {
      Request cancelRequest = util::cancellation::makeTasksCancelRequest(RequestId {std::string("cancel:") + detail::requestIdToString(requestId)}, *timedOutRequest->taskId);
      auto cancelError = dispatchOutboundMessage(timedOutRequest->context, Message {std::move(cancelRequest)});
      if (cancelError.has_value())
      {
        reportError(options_.errorReporter, "Router::handleRequestTimeout", "Failed to send task cancellation: " + *cancelError);
      }
    }

    return;
  }

  Notification cancelNotification = util::cancellation::makeCancelledNotification(requestId, std::string("Request timed out."));
  auto cancelError = dispatchOutboundMessage(timedOutRequest->context, Message {std::move(cancelNotification)});
  if (cancelError.has_value())
  {
    reportError(options_.errorReporter, "Router::handleRequestTimeout", "Failed to send cancellation notification: " + *cancelError);
  }
}

auto Router::sendRequest(const RequestContext &context, Request request, OutboundRequestOptions options) -> std::future<Response>
{
  const auto inFlightRequest = std::make_shared<InFlightRequestState>();
  inFlightRequest->context = context;
  inFlightRequest->request = std::move(request);
  inFlightRequest->cancelOnTimeout = options.cancelOnTimeout;
  inFlightRequest->progressCallback = std::move(options.onProgress);
  inFlightRequest->progressToken = util::progress::extractProgressToken(inFlightRequest->request);
  inFlightRequest->taskAugmented = util::cancellation::isTaskAugmentedRequest(inFlightRequest->request);

  std::future<Response> responseFuture = inFlightRequest->promise.get_future();

  const std::optional<Response> addResult = addInFlightRequest(inFlightRequest);
  if (addResult.has_value())
  {
    detail::setPromiseValueNoThrow(inFlightRequest->promise, *addResult);
    return responseFuture;
  }

  // Arming the timeout can throw, for example when the timeout pool's first
  // timer cannot create the pool's reactor for lack of a file descriptor.
  // Such a request is not sent. Like a request whose send fails, it is
  // reported through the returned future instead of an exception, and its
  // registration (in-flight entry, progress token) is removed so that it stops
  // counting against maxConcurrentInFlightRequests.
  try
  {
    armRequestTimeout(inFlightRequest, options.timeout);
  }
  catch (const std::exception &error)
  {
    failUnsentRequest(inFlightRequest->request.id, "Failed to arm outbound request timeout.", std::string(error.what()));
    return responseFuture;
  }

  auto sendError = dispatchOutboundMessage(context, Message {inFlightRequest->request});
  if (sendError.has_value())
  {
    failUnsentRequest(inFlightRequest->request.id, "Failed to send outbound request.", std::move(sendError));
  }

  return responseFuture;
}

auto Router::failUnsentRequest(const RequestId &requestId, std::string message, std::optional<std::string> data) -> void
{
  const std::shared_ptr<InFlightRequestState> failedRequest = popInFlightRequest(requestId, MarkIgnoredResponseId::kNo);
  if (failedRequest == nullptr)
  {
    return;
  }

  if (failedRequest->timeoutTimer)
  {
    failedRequest->timeoutTimer->cancel();
    failedRequest->timeoutTimer.reset();
  }

  detail::setPromiseValueNoThrow(failedRequest->promise, detail::makeInternalErrorResponse(requestId, std::move(message), std::move(data)));
}

auto Router::sendNotification(const RequestContext &context, Notification notification) const -> void
{
  static_cast<void>(dispatchOutboundMessage(context, Message {std::move(notification)}));
}

auto Router::stopOutboundRequests(std::string_view reason) -> void
{
  const std::string effectiveReason = reason.empty() ? std::string("Router stopped before response was received.") : std::string(reason);
  std::vector<std::shared_ptr<InFlightRequestState>> inFlightRequests;
  {
    const std::scoped_lock lock(mutex_);
    outboundStopped_ = true;
    outboundStopReason_ = effectiveReason;
    inFlightRequests.reserve(inFlightRequests_.size());
    for (const auto &entry : inFlightRequests_)
    {
      inFlightRequests.push_back(entry.second);
    }

    inFlightRequests_.clear();
    requestIdsByProgressToken_.clear();
    pendingTaskCancellationByRequestId_.clear();
  }

  for (const auto &requestState : inFlightRequests)
  {
    if (requestState->timeoutTimer)
    {
      requestState->timeoutTimer->cancel();
      requestState->timeoutTimer.reset();
    }

    detail::setPromiseValueNoThrow(requestState->promise, detail::makeInternalErrorResponse(requestState->request.id, effectiveReason, std::nullopt));
  }
}

auto Router::dispatchResponse(const RequestContext &context, const Response &response) -> bool
{
  static_cast<void>(context);

  const std::optional<RequestId> responseId = detail::responseId(response);
  if (!responseId.has_value())
  {
    return false;
  }

  const std::shared_ptr<InFlightRequestState> inFlightRequest = popInFlightRequest(*responseId, MarkIgnoredResponseId::kNo);
  if (inFlightRequest == nullptr)
  {
    std::optional<RequestContext> pendingTaskCancellationContext;
    {
      const std::scoped_lock lock(mutex_);
      if (ignoredResponseIds_.erase(*responseId) > 0)
      {
        const auto pendingTaskCancellationIt = pendingTaskCancellationByRequestId_.find(*responseId);
        if (pendingTaskCancellationIt != pendingTaskCancellationByRequestId_.end())
        {
          pendingTaskCancellationContext = pendingTaskCancellationIt->second;
          pendingTaskCancellationByRequestId_.erase(pendingTaskCancellationIt);
        }
      }
    }

    if (pendingTaskCancellationContext.has_value())
    {
      const std::optional<std::string> taskId = util::cancellation::extractCreateTaskResultTaskId(response);
      if (taskId.has_value())
      {
        Request cancelRequest = util::cancellation::makeTasksCancelRequest(RequestId {std::string("cancel:") + detail::requestIdToString(*responseId)}, *taskId);
        auto cancelError = dispatchOutboundMessage(*pendingTaskCancellationContext, Message {std::move(cancelRequest)});
        if (cancelError.has_value())
        {
          reportError(options_.errorReporter, "Router::dispatchResponse", "Failed to send late task cancellation: " + *cancelError);
        }
      }
    }

    return false;
  }

  if (inFlightRequest->timeoutTimer)
  {
    inFlightRequest->timeoutTimer->cancel();
    inFlightRequest->timeoutTimer.reset();
  }

  detail::setPromiseValueNoThrow(inFlightRequest->promise, response);
  return true;
}

auto Router::abortInFlightRequest(const RequestId &requestId, std::string_view reason) -> bool
{
  const std::shared_ptr<InFlightRequestState> inFlightRequest = popInFlightRequest(requestId, MarkIgnoredResponseId::kNo);
  if (inFlightRequest == nullptr)
  {
    return false;
  }

  if (inFlightRequest->timeoutTimer)
  {
    inFlightRequest->timeoutTimer->cancel();
    inFlightRequest->timeoutTimer.reset();
  }

  detail::setPromiseValueNoThrow(inFlightRequest->promise, detail::makeInternalErrorResponse(requestId, std::string(reason), std::nullopt));
  return true;
}

auto Router::abortAllInFlightRequests(std::string_view reason) -> std::size_t
{
  std::vector<std::shared_ptr<InFlightRequestState>> aborted;
  {
    const std::scoped_lock lock(mutex_);
    aborted.reserve(inFlightRequests_.size());
    for (auto &entry : inFlightRequests_)
    {
      aborted.push_back(std::move(entry.second));
    }
    inFlightRequests_.clear();
    requestIdsByProgressToken_.clear();
  }

  for (const auto &requestState : aborted)
  {
    if (requestState->timeoutTimer)
    {
      requestState->timeoutTimer->cancel();
      requestState->timeoutTimer.reset();
    }

    detail::setPromiseValueNoThrow(requestState->promise, detail::makeInternalErrorResponse(requestState->request.id, std::string(reason), std::nullopt));
  }

  return aborted.size();
}

auto Router::stopTimeoutWorker() noexcept -> void
{
  if (isCurrentThreadTimeoutWorker())
  {
    try
    {
      const std::scoped_lock lock(mutex_);
      if (timeoutPool_ && !options_.timeoutPool)
      {
        timeoutPool_->stop();
        retiredTimeoutPools_.push_back(std::move(timeoutPool_));
      }
    }
    catch (...)
    {
      // noexcept guarantee
    }
    return;
  }

  try
  {
    const std::scoped_lock stopLock(timeoutStopMutex_);
    std::vector<std::shared_ptr<boost::asio::thread_pool>> poolsToStop;
    {
      const std::scoped_lock lock(mutex_);
      poolsToStop.swap(retiredTimeoutPools_);
      if (timeoutPool_ && !options_.timeoutPool)
      {
        poolsToStop.push_back(std::move(timeoutPool_));
      }
    }

    for (const auto &pool : poolsToStop)
    {
      if (pool != nullptr)
      {
        pool->stop();
        pool->join();
      }
    }
  }
  catch (...)
  {
    // noexcept guarantee
  }
}

auto Router::isCurrentThreadTimeoutWorker() const noexcept -> bool
{
  for (const detail::RouterTimeoutThreadFrame *frame = detail::currentTimeoutThreadFrame(); frame != nullptr; frame = frame->previous)
  {
    if (frame->router == this)
    {
      return true;
    }
  }
  return false;
}

auto Router::isCurrentThreadAnyTimeoutWorker() noexcept -> bool
{
  return detail::currentTimeoutThreadFrame() != nullptr;
}
auto Router::emitProgress(const RequestContext &context, const Request &request, double progress, std::optional<double> total, std::optional<std::string> message) -> bool
{
  const std::optional<RequestId> progressToken = util::progress::extractProgressToken(request);
  if (!progressToken.has_value())
  {
    return false;
  }

  return emitProgress(context, *progressToken, progress, total, std::move(message));
}

auto Router::emitProgress(const RequestContext &context, const RequestId &progressToken, double progress, std::optional<double> total, std::optional<std::string> message) -> bool
{
  {
    const std::scoped_lock lock(inboundState_->mutex);
    const std::string sender = detail::senderKey(context);
    const auto senderProgressIt = inboundState_->inboundRequestIdsByProgressTokenBySender.find(sender);
    if (senderProgressIt == inboundState_->inboundRequestIdsByProgressTokenBySender.end())
    {
      return false;
    }

    const auto requestByTokenIt = senderProgressIt->second.find(progressToken);
    if (requestByTokenIt == senderProgressIt->second.end())
    {
      return false;
    }

    const auto senderRequestsIt = inboundState_->inboundRequestsBySender.find(sender);
    if (senderRequestsIt == inboundState_->inboundRequestsBySender.end())
    {
      return false;
    }

    const auto requestIt = senderRequestsIt->second.find(requestByTokenIt->second);
    if (requestIt == senderRequestsIt->second.end())
    {
      return false;
    }

    if (requestIt->second.cancelled)
    {
      return false;
    }

    if (requestIt->second.lastEmittedProgress.has_value() && progress <= *requestIt->second.lastEmittedProgress)
    {
      return false;
    }

    requestIt->second.lastEmittedProgress = progress;
  }

  Notification progressNotification = util::progress::makeProgressNotification(progressToken, progress, total, std::move(message));
  const auto progressError = dispatchOutboundMessage(context, Message {std::move(progressNotification)});
  return !progressError.has_value();
}

auto Router::markInboundRequestActive(const RequestContext &context, const Request &request, const std::shared_ptr<std::promise<Response>> &responsePromise)
  -> InboundRequestActivationResult
{
  ensureCompletionPool();

  const std::scoped_lock lock(inboundState_->mutex);
  if (inboundState_->shuttingDown || inboundState_->completionPool == nullptr)
  {
    return InboundRequestActivationResult::kShuttingDown;
  }

  const std::string sender = detail::senderKey(context);

  std::size_t activeInboundRequests = 0;
  for (const auto &entry : inboundState_->inboundRequestsBySender)
  {
    activeInboundRequests += entry.second.size();
  }

  if (activeInboundRequests >= options_.maxConcurrentInFlightRequests)
  {
    return InboundRequestActivationResult::kLimitExceeded;
  }

  InboundRequestState requestState;
  requestState.method = request.method;
  requestState.taskAugmented = util::cancellation::isTaskAugmentedRequest(request);
  requestState.progressToken = util::progress::extractProgressToken(request);

  auto &senderRequests = inboundState_->inboundRequestsBySender[sender];
  if (senderRequests.find(request.id) != senderRequests.end())
  {
    return InboundRequestActivationResult::kDuplicateRequestId;
  }

  senderRequests[request.id] = requestState;

  if (requestState.progressToken.has_value())
  {
    auto &requestIdsByToken = inboundState_->inboundRequestIdsByProgressTokenBySender[sender];
    if (requestIdsByToken.find(*requestState.progressToken) != requestIdsByToken.end())
    {
      senderRequests.erase(request.id);
      return InboundRequestActivationResult::kDuplicateProgressToken;
    }

    requestIdsByToken[*requestState.progressToken] = request.id;
  }

  inboundState_->inboundResponsePromisesBySender[sender][request.id] = responsePromise;

  return InboundRequestActivationResult::kAccepted;
}

auto Router::completeInboundRequest(const RequestContext &context, const RequestId &requestId) -> void
{
  completeInboundRequest(inboundState_, context, requestId);
}

auto Router::completeInboundRequest(const std::shared_ptr<InboundState> &inboundState, const RequestContext &context, const RequestId &requestId) -> void
{
  const std::scoped_lock lock(inboundState->mutex);
  const std::string sender = detail::senderKey(context);

  const auto senderPromisesIt = inboundState->inboundResponsePromisesBySender.find(sender);
  if (senderPromisesIt != inboundState->inboundResponsePromisesBySender.end())
  {
    senderPromisesIt->second.erase(requestId);
    if (senderPromisesIt->second.empty())
    {
      inboundState->inboundResponsePromisesBySender.erase(senderPromisesIt);
    }
  }

  const auto senderRequestsIt = inboundState->inboundRequestsBySender.find(sender);
  if (senderRequestsIt == inboundState->inboundRequestsBySender.end())
  {
    return;
  }

  const auto requestIt = senderRequestsIt->second.find(requestId);
  if (requestIt == senderRequestsIt->second.end())
  {
    return;
  }

  if (requestIt->second.progressToken.has_value())
  {
    const auto senderTokensIt = inboundState->inboundRequestIdsByProgressTokenBySender.find(sender);
    if (senderTokensIt != inboundState->inboundRequestIdsByProgressTokenBySender.end())
    {
      senderTokensIt->second.erase(*requestIt->second.progressToken);
      if (senderTokensIt->second.empty())
      {
        inboundState->inboundRequestIdsByProgressTokenBySender.erase(senderTokensIt);
      }
    }
  }

  senderRequestsIt->second.erase(requestIt);
  if (senderRequestsIt->second.empty())
  {
    inboundState->inboundRequestsBySender.erase(senderRequestsIt);
  }
}

auto Router::dispatchOutboundMessage(const RequestContext &context, Message message) const -> std::optional<std::string>
{
  OutboundMessageSender sender;
  {
    const std::scoped_lock lock(mutex_);
    sender = outboundMessageSender_;
  }

  if (!sender)
  {
    return "no outbound message sender configured";
  }

  try
  {
    sender(context, std::move(message));
    return std::nullopt;
  }
  catch (const std::exception &ex)
  {
    return ex.what();
  }
  catch (...)
  {
    return "unknown exception";
  }
}

}  // namespace mcp::jsonrpc
