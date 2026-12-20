#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/jsonrpc/router.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/system/error_code.hpp>
#include <jsoncons/json.hpp>

#include "jsonrpc/router_access.hpp"
#include "mcp/detail/async_scope.hpp"
#include "mcp/detail/cancel_source.hpp"
#include "mcp/detail/completion.hpp"
#include "mcp/jsonrpc/detail/router_sync_hook.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/runtime/runtime.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/util/cancellation.hpp"
#include "mcp/util/progress.hpp"
#include "runtime/runtime_io_access.hpp"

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
static constexpr std::size_t kMaxRememberedIds = 65536;
static constexpr std::size_t kMaxRememberedSenders = 4096;

struct RequestIdHash
{
  auto operator()(const RequestId &requestId) const noexcept -> std::size_t
  {
    if (std::holds_alternative<std::int64_t>(requestId))
    {
      return std::hash<std::int64_t> {}(std::get<std::int64_t>(requestId)) ^ kIntegralRequestIdHashSeed;
    }
    return std::hash<std::string> {}(std::get<std::string>(requestId)) ^ kStringRequestIdHashSeed;
  }
};

struct RequestIdEqual
{
  auto operator()(const RequestId &left, const RequestId &right) const noexcept -> bool { return left == right; }
};

class BoundedRequestIdSet
{
public:
  explicit BoundedRequestIdSet(std::size_t capacity = kMaxRememberedIds) noexcept
    : capacity_(capacity)
  {
  }

  [[nodiscard]] auto contains(const RequestId &id) const -> bool { return entries_.find(id) != entries_.end(); }

  auto insert(const RequestId &id) -> bool
  {
    if (entries_.find(id) != entries_.end())
    {
      return false;
    }
    while (entries_.size() >= capacity_ && !order_.empty())
    {
      entries_.erase(order_.front());
      order_.pop_front();
    }
    order_.push_back(id);
    try
    {
      entries_.emplace(id, std::prev(order_.end()));
    }
    catch (...)
    {
      order_.pop_back();
      throw;
    }
    return true;
  }

  auto erase(const RequestId &id) -> bool
  {
    const auto it = entries_.find(id);
    if (it == entries_.end())
    {
      return false;
    }
    order_.erase(it->second);
    entries_.erase(it);
    return true;
  }

  auto clear() noexcept -> void
  {
    entries_.clear();
    order_.clear();
  }

private:
  std::size_t capacity_;
  std::list<RequestId> order_;
  std::unordered_map<RequestId, std::list<RequestId>::iterator, RequestIdHash, RequestIdEqual> entries_;
};

template<typename Value>
class BoundedRequestIdMap
{
public:
  explicit BoundedRequestIdMap(std::size_t capacity = kMaxRememberedIds) noexcept
    : capacity_(capacity)
  {
  }

  auto insert(const RequestId &id, Value value) -> void
  {
    if (entries_.find(id) != entries_.end())
    {
      return;
    }
    while (entries_.size() >= capacity_ && !order_.empty())
    {
      entries_.erase(order_.front());
      order_.pop_front();
    }
    order_.push_back(id);
    try
    {
      entries_.emplace(id, Entry {std::move(value), std::prev(order_.end())});
    }
    catch (...)
    {
      order_.pop_back();
      throw;
    }
  }

  auto pop(const RequestId &id) -> std::optional<Value>
  {
    const auto it = entries_.find(id);
    if (it == entries_.end())
    {
      return std::nullopt;
    }
    std::optional<Value> extracted(std::move(it->second.value));
    order_.erase(it->second.orderIt);
    entries_.erase(it);
    return extracted;
  }

private:
  struct Entry
  {
    Value value;
    std::list<RequestId>::iterator orderIt;
  };

  std::size_t capacity_;
  std::list<RequestId> order_;
  std::unordered_map<RequestId, Entry, RequestIdHash, RequestIdEqual> entries_;
};

class BoundedSenderRequestIdMap
{
public:
  auto insert(const std::string &sender, const RequestId &id) -> bool
  {
    auto it = bySender_.find(sender);
    if (it == bySender_.end())
    {
      while (bySender_.size() >= kMaxRememberedSenders && !senderOrder_.empty())
      {
        bySender_.erase(senderOrder_.front());
        senderOrder_.pop_front();
      }
      senderOrder_.push_back(sender);
      try
      {
        it = bySender_.emplace(sender, SenderEntry {BoundedRequestIdSet {}, std::prev(senderOrder_.end())}).first;
      }
      catch (...)
      {
        senderOrder_.pop_back();
        throw;
      }
    }
    return it->second.ids.insert(id);
  }

private:
  struct SenderEntry
  {
    BoundedRequestIdSet ids;
    std::list<std::string>::iterator orderIt;
  };

  std::list<std::string> senderOrder_;
  std::unordered_map<std::string, SenderEntry> bySender_;
};
static auto senderKey(const RequestContext &context) -> std::string
{
  if (context.sessionId.has_value())
  {
    return *context.sessionId;
  }
  if (context.streamId.has_value())
  {
    return std::string(kStreamSenderPrefix) + *context.streamId;
  }
  return kDefaultSender;
}

static auto isStatelessRequestContext(const RequestContext &context) noexcept -> bool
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

static auto extractResponseId(const Response &response) -> std::optional<RequestId>
{
  if (std::holds_alternative<SuccessResponse>(response))
  {
    return std::get<SuccessResponse>(response).id;
  }
  return std::get<ErrorResponse>(response).id;
}

static auto makeInternalErrorResponse(const RequestId &requestId, std::string message, const std::optional<std::string> &data = std::nullopt) -> Response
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
    // Promise already satisfied or no shared state.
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
    // Promise already satisfied or no shared state.
  }
}

static auto outOfMemoryExceptionPtr() noexcept -> const std::exception_ptr &
{
  static const std::exception_ptr instance = std::make_exception_ptr(std::bad_alloc {});
  return instance;
}

static auto invokeSenderSafely(const std::shared_ptr<const OutboundMessageSender> &sender, const RequestContext &context, Message message) -> std::optional<std::string>
{
  if (sender == nullptr || !*sender)
  {
    return std::string("no outbound message sender configured");
  }
  try
  {
    (*sender)(context, std::move(message));
    return std::nullopt;
  }
  catch (const std::exception &ex)
  {
    return std::string(ex.what());
  }
  catch (...)
  {
    return std::string("unknown exception");
  }
}

/// The hook setRouterSyncHook() installed. Never destroyed: a router may run while the process
/// exits.
struct RouterSyncHookSlot
{
  std::atomic<bool> installed {false};
  /// Read and written with std::atomic_load() and std::atomic_store().
  std::shared_ptr<const std::function<void(RouterSyncPoint, const Request &)>> hook;
};

static auto routerSyncHookSlot() -> RouterSyncHookSlot &
{
  static RouterSyncHookSlot *const slot = std::make_unique<RouterSyncHookSlot>().release();
  return *slot;
}

/// Runs the hook setRouterSyncHook() installed, if any; what it throws goes to @p errorReporter.
static auto runRouterSyncHook(RouterSyncPoint point, const Request &request, const ErrorReporter &errorReporter) noexcept -> void
{
  const RouterSyncHookSlot &slot = routerSyncHookSlot();
  if (!slot.installed.load(std::memory_order_acquire))
  {
    return;
  }
  try
  {
    const std::shared_ptr<const std::function<void(RouterSyncPoint, const Request &)>> hook = std::atomic_load(&slot.hook);
    if (hook != nullptr && *hook)
    {
      (*hook)(point, request);
    }
  }
  catch (...)
  {
    reportCurrentException(errorReporter, "Router (sync hook)");
  }
}

}  // namespace detail

/// Protocol core shared by a `Router` handle and the work it has scheduled.
///
/// - `mutex_` guards all protocol state. While it is held the core runs no user code, delivers no
///   completion and waits for nothing; the only calls made under it are `activity_`'s own lock and
///   arming or cancelling a timeout timer. User-supplied objects are held through shared pointers
///   whose last reference is dropped after the lock is released.
/// - `activity_` is the only thing the core waits on. A thread holds a frame in it while it runs
///   user code or delivers a completion; a queued run of `callbacks_` holds a lease. Work enters
///   its frame first and reads the stop flags under `mutex_` second; `stop()` sets the flags first
///   and waits second. Work that starts after the wait began therefore sees the flags. A call that
///   is refused still holds its frame for a moment, so threads that keep calling the router keep
///   quiesce() waiting.
/// - `callbacks_` holds the user callbacks that run in order (response and progress callbacks).
///   One thread drains it at a time. It lives here rather than in the executor, so when no thread
///   of the handler executor will come (it has stopped, or the runtime is manual), the thread that
///   waits in quiesce() drains it; once the executor has stopped, so does the thread that queues
///   the next callback.
/// - A request that is refused completes inside the call that made it.
/// - A shutdown of the runtime ends every outbound request in flight (failOnRuntimeShutdown()),
///   on the thread inside Runtime::shutdown(). Nothing else would: no response, timeout or send
///   runs any more. That thread completes futures and the completions of the SDK, but runs no user
///   callback: enqueueCallback() leaves the queue to the next thread that drains it (stop(),
///   waitForActiveCallbacks(), whenIdle(), the destructor, the next caller that queues a callback).
///   Nor does it run what waits for the core to go idle (whenIdle()): it hands its hold of
///   `activity_` to that same next thread (leaveToNextDrain()).
/// - Work posted to an executor owns no user object: it carries weak references and reads its
///   state under `mutex_`, so work that never runs holds nothing back. A `Responder` refers to the
///   core weakly too. The one exception is the work that parks a blocking thread on a legacy
///   handler's pending future (DEV-2): it owns that future and holds the core, so the runtime
///   outlives the parked thread instead of waiting for it in its destructor.
class Router::Core : public std::enable_shared_from_this<Router::Core>
{
private:
  using ResponseCompletion = ::mcp::detail::Completion<Response>;
  using Activity = ::mcp::detail::AsyncScope;
  using SharedSender = std::shared_ptr<const OutboundMessageSender>;
  using SharedRequestHandler = std::shared_ptr<const AsyncRequestHandler>;
  using SharedNotificationHandler = std::shared_ptr<const NotificationHandler>;
  using SharedProgressCallback = std::shared_ptr<const ProgressCallback>;
  using QueuedCallback = std::function<void(Core &)>;

  enum class CloseRouter : std::uint8_t
  {
    kNo,
    kYes,
  };

  /// An outbound request awaiting its response. Whoever removes it from `inFlightRequests_` owns
  /// its completion. `lastObservedProgress` and `timeoutTimer` are guarded by `mutex_`; the other
  /// fields do not change after admission.
  struct OutboundState
  {
    RequestContext context;
    Request request;
    bool cancelOnTimeout = true;
    bool taskAugmented = false;
    SharedProgressCallback progressCallback;
    std::optional<RequestId> progressToken;
    std::optional<double> lastObservedProgress;
    SharedSender sender;
    ::mcp::detail::CancelSource cancelSource;
    std::unique_ptr<boost::asio::steady_timer> timeoutTimer;
    ResponseCompletion completion;
  };

  /// What a handler queued on the handler executor needs to start.
  struct InboundStart
  {
    SharedRequestHandler handler;
    RequestContext context;
    Request request;
  };

  /// An inbound request awaiting its response. `completion` is set once at admission and completes
  /// at most once from any thread; the fields after it are guarded by `mutex_`.
  struct InboundEntry
  {
    InboundEntry(std::string senderIn, RequestId idIn)
      : sender(std::move(senderIn))
      , id(std::move(idIn))
    {
    }

    std::string sender;
    RequestId id;
    ResponseCompletion completion;

    std::string method;
    bool taskAugmented = false;
    bool cancelled = false;
    bool removed = false;
    /// True from the step in which a thread takes the request to run its handler (the start
    /// taken in startInbound(), or the admission of the inline path) until the handler returned,
    /// on either dispatch path. sweepInbound() leaves such an entry alone: the handler answers it.
    bool handlerRunning = false;
    std::optional<RequestId> progressToken;
    std::optional<double> lastEmittedProgress;
    std::optional<InboundStart> start;
  };

  struct InboundAdmission
  {
    std::shared_ptr<InboundEntry> entry;
    SharedRequestHandler handler;
    std::optional<Response> rejection;
  };

  struct OutboundAdmission
  {
    std::shared_ptr<OutboundState> state;
    std::optional<Response> rejection;
  };

  struct NotificationPlan
  {
    SharedProgressCallback progressCallback;
    SharedNotificationHandler methodHandler;
  };

  using RequestMap = std::unordered_map<RequestId, std::shared_ptr<OutboundState>, detail::RequestIdHash, detail::RequestIdEqual>;
  using ProgressTokenMap = std::unordered_map<RequestId, RequestId, detail::RequestIdHash, detail::RequestIdEqual>;
  using PendingTaskCancellationMap = detail::BoundedRequestIdMap<RequestContext>;
  using InboundRequestMap = std::unordered_map<RequestId, std::shared_ptr<InboundEntry>, detail::RequestIdHash, detail::RequestIdEqual>;
  using InboundSenderMap = std::unordered_map<std::string, InboundRequestMap>;

  static constexpr std::chrono::milliseconds kQuiesceSlice {1};
  static constexpr const char *kDefaultOutboundStopReason = "Router stopped before response was received.";
  static constexpr const char *kRuntimeShutdownReason = "Runtime shut down before response was received.";
  static constexpr const char *kDefaultInboundStopReason = "Router stopped before request handler started.";
  static constexpr const char *kInboundShutdownReason = "Router shutdown before request handler completed.";

public:
  /// Where the user code of a notification runs.
  enum class NotificationDelivery : std::uint8_t
  {
    /// The method handler on the calling thread (on a manual runtime: when it is polled).
    kCallingThread,
    /// Everything in the ordered callback queue.
    kOrderedQueue,
  };

  explicit Core(RouterOptions options)
    : runtime_(options.runtime != nullptr ? std::move(options.runtime) : runtime::Runtime::shared())
    , maxConcurrentInFlightRequests_(options.maxConcurrentInFlightRequests)
    , handlerConcurrency_(options.handlerConcurrency)
    , errorReporter_(std::move(options.errorReporter))
  {
    static_cast<void>(detail::outOfMemoryExceptionPtr());
  }
  ~Core() = default;

  Core(const Core &) = delete;
  auto operator=(const Core &) -> Core & = delete;
  Core(Core &&) = delete;
  auto operator=(Core &&) -> Core & = delete;

  auto setOutboundMessageSender(OutboundMessageSender sender) -> void
  {
    SharedSender replacement = sender ? std::make_shared<const OutboundMessageSender>(std::move(sender)) : nullptr;
    const std::scoped_lock lock(mutex_);
    outboundMessageSender_.swap(replacement);
  }

  auto adaptLegacyHandler(RequestHandler legacyHandler) -> AsyncRequestHandler
  {
    if (legacyHandler == nullptr)
    {
      return nullptr;
    }

    const std::weak_ptr<Core> weakSelf = weak_from_this();
    return [weakSelf, handler = std::move(legacyHandler)](const RequestContext &context, const Request &request, Responder responder) -> void
    {
      const std::shared_ptr<Core> self = weakSelf.lock();
      const ErrorReporter reporter = self != nullptr ? self->errorReporter_ : ErrorReporter {};
      const RequestId requestId = request.id;

      std::future<Response> handlerFuture;
      try
      {
        handlerFuture = handler(context, request);
      }
      catch (...)
      {
        static_cast<void>(responder.respond(detail::makeInternalErrorResponse(requestId, "Request handler threw an exception.")));
        reportCurrentException(reporter, "Router::dispatchRequest(sync handler)");
        return;
      }

      if (!handlerFuture.valid())
      {
        static_cast<void>(responder.respond(detail::makeInternalErrorResponse(requestId, "Request handler returned an invalid future.")));
        return;
      }

      if (handlerFuture.wait_for(std::chrono::seconds {0}) == std::future_status::ready)
      {
        consumeLegacyFutureIntoResponder(std::move(handlerFuture), requestId, reporter, std::move(responder));
        return;
      }

      if (self == nullptr || self->runtime_->isShutdown())
      {
        static_cast<void>(responder.respond(detail::makeInternalErrorResponse(requestId, "Router is shutting down.")));
        return;
      }

      // DEV-2: a pending std::future is awaited on the blocking executor, outside any activity
      // frame, so Router::stop() answers the request without waiting for the user's future.
      // - Threaded runtime: the task parks a blocking thread. It holds the core: a runtime
      //   destroyed meanwhile would wait for the user's future in its destructor.
      // - Manual runtime: the task runs in the caller's poll(), which waits for the future there.
      //   It holds nothing, so a task that is never polled keeps nothing alive, and it lets go of
      //   a future whose request the router has answered by closing.
      try
      {
        const std::shared_ptr<Core> keepAlive = self->runtime_->isManual() ? nullptr : self;
        boost::asio::post(self->runtime_->blockingExecutor(),
                          [weakSelf, keepAlive, futureIn = std::move(handlerFuture), requestId, reporter, resp = std::move(responder)]() mutable noexcept -> void
                          {
                            if (keepAlive == nullptr)
                            {
                              const auto locked = weakSelf.lock();
                              if (locked == nullptr || locked->isClosed())
                              {
                                return;
                              }
                            }
                            consumeLegacyFutureIntoResponder(std::move(futureIn), requestId, reporter, std::move(resp));
                          });
      }
      catch (...)
      {
        // A responder that has moved on answers through its new owner or its destructor.
        static_cast<void>(responder.respond(detail::makeInternalErrorResponse(requestId, "Failed to post completion handler.")));
      }
    };
  }

  static auto consumeLegacyFutureIntoResponder(std::future<Response> handlerFuture, const RequestId &requestId, const ErrorReporter &reporter, Responder responder) noexcept -> void
  {
    try
    {
      Response response = handlerFuture.get();
      static_cast<void>(responder.respond(std::move(response)));
    }
    catch (...)
    {
      try
      {
        static_cast<void>(responder.respond(detail::makeInternalErrorResponse(requestId, "Request handler threw an exception.")));
      }
      catch (...)
      {
        // Suppress OOM in fallback error synthesis; ~Responder handles drop fallback.
      }
      reportCurrentException(reporter, "Router::dispatchRequest");
    }
  }

  auto registerAsyncHandler(std::string method, AsyncRequestHandler handler) -> void
  {
    SharedRequestHandler replacement = handler ? std::make_shared<const AsyncRequestHandler>(std::move(handler)) : nullptr;
    const std::scoped_lock lock(mutex_);
    requestHandlers_[std::move(method)].swap(replacement);
  }

  auto registerNotificationHandler(std::string method, NotificationHandler handler) -> void
  {
    SharedNotificationHandler replacement = handler ? std::make_shared<const NotificationHandler>(std::move(handler)) : nullptr;
    const std::scoped_lock lock(mutex_);
    notificationHandlers_[std::move(method)].swap(replacement);
  }

  auto unregisterHandler(const std::string &method) -> bool
  {
    SharedRequestHandler removedRequest;
    SharedNotificationHandler removedNotification;
    bool anyRemoved = false;
    const std::scoped_lock lock(mutex_);
    if (const auto reqIt = requestHandlers_.find(method); reqIt != requestHandlers_.end())
    {
      removedRequest = std::move(reqIt->second);
      requestHandlers_.erase(reqIt);
      anyRemoved = true;
    }
    if (const auto notifIt = notificationHandlers_.find(method); notifIt != notificationHandlers_.end())
    {
      removedNotification = std::move(notifIt->second);
      notificationHandlers_.erase(notifIt);
      anyRemoved = true;
    }
    return anyRemoved;
  }

  static auto makePromiseCompletion(const std::shared_ptr<std::promise<Response>> &promise, const RequestId &requestId, std::string dropMessage) -> ResponseCompletion
  {
    return ResponseCompletion(
      [promise, requestId, dropMsg = std::move(dropMessage)](ResponseCompletion::Result result) mutable -> void
      {
        if (std::holds_alternative<Response>(result))
        {
          detail::setPromiseValueNoThrow(*promise, std::move(std::get<Response>(result)));
          return;
        }
        const auto &errorInfo = std::get<ResponseCompletion::Error>(result);
        if (errorInfo.exception != nullptr)
        {
          try
          {
            promise->set_exception(errorInfo.exception);
          }
          catch (...)
          {
            // Promise already satisfied.
          }
          return;
        }
        const std::string &msg = !errorInfo.message.empty() && errorInfo.message != "dropped" ? errorInfo.message : dropMsg;
        try
        {
          detail::setPromiseValueNoThrow(*promise, detail::makeInternalErrorResponse(requestId, msg));
        }
        catch (...)
        {
          try
          {
            promise->set_exception(detail::outOfMemoryExceptionPtr());
          }
          catch (...)
          {
            // Promise already satisfied.
          }
        }
      });
  }

  auto dispatchRequest(const RequestContext &context, const Request &request) -> std::future<Response>
  {
    const auto responsePromise = std::make_shared<std::promise<Response>>();
    std::future<Response> responseFuture = responsePromise->get_future();

    try
    {
      ResponseCompletion completion = makePromiseCompletion(responsePromise, request.id, kInboundShutdownReason);

      if (runtime_->isManual())
      {
        dispatchInbound(context, request, std::move(completion));
        return responseFuture;
      }
      if (isRuntimeGone())
      {
        // The dropped completion answers with kInboundShutdownReason.
        return responseFuture;
      }

      const auto frame = activity_.tryEnter();
      InboundAdmission admission = admitInbound(context, request, completion, std::nullopt);
      if (admission.rejection.has_value())
      {
        static_cast<void>(completeWith(completion, std::move(*admission.rejection)));
        return responseFuture;
      }
      runInboundHandler(admission.entry, *admission.handler, context, request);
    }
    catch (...)
    {
      try
      {
        detail::setPromiseValueNoThrow(*responsePromise, detail::makeInternalErrorResponse(request.id, "Failed to dispatch inbound request."));
      }
      catch (...)
      {
        detail::setPromiseCurrentExceptionNoThrow(*responsePromise);
      }
    }

    return responseFuture;
  }

  auto dispatchInbound(const RequestContext &context, const Request &request, ResponseCompletion completion) -> void
  {
    InboundAdmission admission;
    try
    {
      if (isRuntimeGone())
      {
        admission.rejection = detail::makeInternalErrorResponse(request.id, kInboundShutdownReason);
      }
      else
      {
        admission = admitInbound(context, request, completion, InboundStart {nullptr, context, request});
      }
    }
    catch (...)
    {
      static_cast<void>(completeWith(completion, detail::makeInternalErrorResponse(request.id, "Failed to dispatch inbound request.")));
      return;
    }
    if (admission.rejection.has_value())
    {
      static_cast<void>(completeWith(completion, std::move(*admission.rejection)));
      return;
    }

    if (handlerConcurrency_ == HandlerConcurrency::kSerial)
    {
      // The handler starts in the ordered callback queue, behind what is queued already.
      enqueueCallback(
        [weakEntry = std::weak_ptr<InboundEntry>(admission.entry)](Core &core) -> void
        {
          if (const auto entry = weakEntry.lock())
          {
            core.startInbound(entry);
          }
        });
      return;
    }

    try
    {
      boost::asio::post(runtime_->handlerExecutor(),
                        [weakSelf = weak_from_this(), weakEntry = std::weak_ptr<InboundEntry>(admission.entry)]() -> void
                        {
                          const auto self = weakSelf.lock();
                          const auto entry = weakEntry.lock();
                          if (self != nullptr && entry != nullptr)
                          {
                            self->startInbound(entry);
                          }
                        });
    }
    catch (...)
    {
      rejectInbound(admission.entry, "Failed to post request handler.");
    }
  }

  auto dispatchNotification(const RequestContext &context, const Notification &notification, NotificationDelivery delivery) -> void
  {
    const std::optional<ProgressUpdate> progressUpdate = detail::parseProgressNotification(notification);
    const std::optional<util::cancellation::CancelledNotification> cancelledNotification = util::cancellation::parseCancelledNotification(notification);
    const std::string sender = cancelledNotification.has_value() ? detail::senderKey(context) : std::string {};

    const auto frame = activity_.tryEnter();
    NotificationPlan plan;
    {
      const std::scoped_lock lock(mutex_);
      if (closed_)
      {
        return;
      }
      if (progressUpdate.has_value())
      {
        plan.progressCallback = observeProgressLocked(*progressUpdate);
      }
      if (cancelledNotification.has_value())
      {
        markInboundCancelledLocked(sender, cancelledNotification->requestId);
      }
      if (const auto handlerIt = notificationHandlers_.find(notification.method); handlerIt != notificationHandlers_.end())
      {
        plan.methodHandler = handlerIt->second;
      }
    }
    if (plan.progressCallback == nullptr && plan.methodHandler == nullptr)
    {
      return;
    }

    if (delivery == NotificationDelivery::kOrderedQueue || runtime_->isManual())
    {
      if (runtime_->isShutdown())
      {
        return;
      }
      enqueueCallback(
        [progressCallback = std::move(plan.progressCallback), methodHandler = std::move(plan.methodHandler), context, notification, progressUpdate](Core &core) -> void
        {
          if (!core.isClosed())
          {
            runNotificationCallbacks(context, notification, progressUpdate, progressCallback, methodHandler, core.errorReporter_);
          }
        });
      return;
    }

    if (plan.progressCallback != nullptr && !runtime_->isShutdown())
    {
      enqueueCallback(
        [progressCallback = std::move(plan.progressCallback), context, progressUpdate](Core &core) -> void
        {
          if (!core.isClosed())
          {
            runNotificationCallbacks(context, Notification {}, progressUpdate, progressCallback, nullptr, core.errorReporter_);
          }
        });
    }
    runNotificationCallbacks(context, notification, std::nullopt, nullptr, plan.methodHandler, errorReporter_);
  }

  auto sendRequestFuture(const RequestContext &context, Request request, OutboundRequestOptions options) -> std::future<Response>
  {
    const auto responsePromise = std::make_shared<std::promise<Response>>();
    std::future<Response> responseFuture = responsePromise->get_future();
    const RequestId requestId = request.id;

    try
    {
      ResponseCompletion completion = makePromiseCompletion(responsePromise, requestId, "Router shutdown before response was received.");
      if (!runtime_->isManual() && isRuntimeGone())
      {
        if (runtime_->isShutdown())
        {
          static_cast<void>(completeWith(completion, detail::makeInternalErrorResponse(requestId, kRuntimeShutdownReason)));
        }
        // Otherwise the dropped completion answers with the message above.
        return responseFuture;
      }
      sendRequestInline(context, std::move(request), std::move(options), std::move(completion));
    }
    catch (...)
    {
      try
      {
        detail::setPromiseValueNoThrow(*responsePromise, detail::makeInternalErrorResponse(requestId, "Failed to send outbound request."));
      }
      catch (...)
      {
        detail::setPromiseCurrentExceptionNoThrow(*responsePromise);
      }
    }

    return responseFuture;
  }

  /// Sends like the future-returning sendRequest(): the sender runs on the calling thread, inside
  /// this call. A manual runtime runs nothing outside poll(), so there the send is posted.
  auto sendRequestInline(const RequestContext &context, Request request, OutboundRequestOptions options, ResponseCompletion completion) -> void
  {
    if (runtime_->isManual())
    {
      asyncSendRequest(context, std::move(request), std::move(options), std::move(completion));
      return;
    }

    const RequestId requestId = request.id;
    const auto frame = activity_.tryEnter();
    OutboundAdmission admission;
    try
    {
      if (isRuntimeGone())
      {
        admission.rejection = detail::makeInternalErrorResponse(requestId, runtimeGoneReason());
      }
      else
      {
        admission = admitOutbound(context, std::move(request), std::move(options), completion);
      }
    }
    catch (...)
    {
      static_cast<void>(completeWith(completion, detail::makeInternalErrorResponse(requestId, "Failed to send outbound request.")));
      return;
    }
    if (admission.rejection.has_value())
    {
      static_cast<void>(completeWith(completion, std::move(*admission.rejection)));
      return;
    }
    sendAdmitted(admission.state);
  }

  auto sendRequestCallback(const RequestContext &context, Request request, OutboundRequestOptions options, ResponseCallback callback) -> void
  {
    if (!callback)
    {
      asyncSendRequest(context, std::move(request), std::move(options), ResponseCompletion([](const ResponseCompletion::Result &) -> void {}));
      return;
    }

    const RequestId requestId = request.id;
    ResponseCompletion completion(
      boost::asio::any_io_executor {},
      [weakSelf = weak_from_this(), requestId, userCallback = std::move(callback), reporter = errorReporter_](ResponseCompletion::Result result) mutable -> void
      {
        Response delivered = std::holds_alternative<Response>(result) ? std::move(std::get<Response>(result))
                                                                      : detail::makeInternalErrorResponse(requestId, std::get<ResponseCompletion::Error>(result).message);
        const auto self = weakSelf.lock();
        if (self == nullptr)
        {
          invokeResponseCallback(userCallback, std::move(delivered), reporter);
          return;
        }
        self->enqueueCallback([userCallback = std::move(userCallback), delivered = std::move(delivered)](Core &core) mutable -> void
                              { invokeResponseCallback(userCallback, std::move(delivered), core.errorReporter_); });
      });
    asyncSendRequest(context, std::move(request), std::move(options), std::move(completion));
  }

  auto asyncSendRequest(const RequestContext &context, Request request, OutboundRequestOptions options, ResponseCompletion completion) -> void
  {
    const RequestId requestId = request.id;
    OutboundAdmission admission;
    try
    {
      if (isRuntimeGone())
      {
        admission.rejection = detail::makeInternalErrorResponse(requestId, runtimeGoneReason());
      }
      else
      {
        admission = admitOutbound(context, std::move(request), std::move(options), completion);
      }
    }
    catch (...)
    {
      static_cast<void>(completeWith(completion, detail::makeInternalErrorResponse(requestId, "Failed to send outbound request.")));
      return;
    }
    if (admission.rejection.has_value())
    {
      static_cast<void>(completeWith(completion, std::move(*admission.rejection)));
      return;
    }

    try
    {
      boost::asio::post(runtime_->handlerExecutor(),
                        [weakSelf = weak_from_this(), weakState = std::weak_ptr<OutboundState>(admission.state)]() -> void
                        {
                          const auto self = weakSelf.lock();
                          const auto state = weakState.lock();
                          if (self != nullptr && state != nullptr)
                          {
                            const auto frame = self->activity_.tryEnter();
                            self->sendAdmitted(state);
                          }
                        });
    }
    catch (const std::exception &ex)
    {
      failUnsent(admission.state, "Failed to send outbound request.", std::string(ex.what()));
    }
    catch (...)
    {
      failUnsent(admission.state, "Failed to send outbound request.", std::string("unknown exception"));
    }
  }

  auto sendNotification(const RequestContext &context, Notification notification) -> void
  {
    const auto frame = activity_.tryEnter();
    SharedSender sender;
    {
      const std::scoped_lock lock(mutex_);
      if (closed_ || outboundStopped_)
      {
        return;
      }
      sender = outboundMessageSender_;
    }
    if (sender != nullptr)
    {
      static_cast<void>(detail::invokeSenderSafely(sender, context, Message {std::move(notification)}));
    }
  }

  auto dispatchResponse(const RequestContext &context, const Response &response) -> bool
  {
    static_cast<void>(context);
    const std::optional<RequestId> responseId = detail::extractResponseId(response);
    if (!responseId.has_value())
    {
      return false;
    }

    const auto frame = activity_.tryEnter();
    std::shared_ptr<OutboundState> answered;
    std::optional<RequestContext> lateTaskCancelContext;
    SharedSender sender;
    bool outboundOpen = false;
    {
      const std::scoped_lock lock(mutex_);
      answered = popInFlightLocked(*responseId);
      if (answered == nullptr && ignoredResponseIds_.erase(*responseId))
      {
        lateTaskCancelContext = pendingTaskCancellationByRequestId_.pop(*responseId);
        sender = outboundMessageSender_;
        outboundOpen = !closed_ && !outboundStopped_;
      }
    }
    if (answered != nullptr)
    {
      // A response that overtakes the posted send makes that send pointless.
      answered->cancelSource.cancel();
      static_cast<void>(completeWith(answered->completion, response));
      return true;
    }

    if (lateTaskCancelContext.has_value() && outboundOpen)
    {
      const std::optional<std::string> taskId = util::cancellation::extractCreateTaskResultTaskId(response);
      if (taskId.has_value())
      {
        Request cancelRequest = util::cancellation::makeTasksCancelRequest(RequestId {std::string("cancel:") + detail::requestIdToString(*responseId)}, *taskId);
        const auto cancelError = detail::invokeSenderSafely(sender, *lateTaskCancelContext, Message {std::move(cancelRequest)});
        if (cancelError.has_value())
        {
          reportError(errorReporter_, "Router::dispatchResponse", "Failed to send late task cancellation: " + *cancelError);
        }
      }
    }
    return false;
  }

  auto stop(std::string_view reason) noexcept -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      closed_ = true;
      outboundStopped_ = true;
    }
    try
    {
      stopOutbound(reason, CloseRouter::kYes);
    }
    catch (...)
    {
      // stop() is noexcept; the flags above already reject new work.
    }
    // Handlers that are running get to answer before the remaining inbound requests are failed.
    quiesce();
    try
    {
      static_cast<void>(sweepInbound(kInboundShutdownReason));
    }
    catch (...)
    {
      // stop() is noexcept.
    }
    quiesce();
  }

  auto destroy() noexcept -> void
  {
    stop("Router destroyed before response was received.");

    std::unordered_map<std::string, SharedRequestHandler> releasedRequestHandlers;
    std::unordered_map<std::string, SharedNotificationHandler> releasedNotificationHandlers;
    SharedSender releasedSender;
    const std::scoped_lock lock(mutex_);
    releasedRequestHandlers.swap(requestHandlers_);
    releasedNotificationHandlers.swap(notificationHandlers_);
    releasedSender.swap(outboundMessageSender_);
  }

  auto stopOutboundRequests(std::string_view reason) -> void
  {
    stopOutbound(reason, CloseRouter::kNo);
    quiesce();
  }

  auto stopOutboundRequestsWithoutWaiting(std::string_view reason) -> void { stopOutbound(reason, CloseRouter::kNo); }

  /// Runs @p callback once no thread runs work of this core and no queued run of callbacks_ is
  /// left (see activity_). When no thread of the handler executor will come for a queued run, the
  /// queue is drained here first, as quiesce() does. The thread inside the runtime's shutdown runs
  /// neither the queue nor @p callback: a hold taken across the registration goes to the next
  /// thread that drains the queue, which runs @p callback once nothing else holds the core.
  auto whenIdle(std::function<void()> callback) -> void
  {
    if (runtime::RuntimeIoAccess::runningInShutdown(*runtime_))
    {
      std::optional<Activity::Lease> hold = activity_.tryAcquire();
      activity_.onIdle(std::move(callback));
      if (hold.has_value())
      {
        leaveToNextDrain(std::move(*hold));
      }
      return;
    }
    if (isHandlerExecutorUnavailable())
    {
      runCallbacks();
    }
    activity_.onIdle(std::move(callback));
  }

  auto abortInFlightRequest(const RequestId &requestId, std::string_view reason) -> bool
  {
    const auto frame = activity_.tryEnter();
    std::shared_ptr<OutboundState> aborted;
    {
      const std::scoped_lock lock(mutex_);
      aborted = popInFlightLocked(requestId);
    }
    if (aborted == nullptr)
    {
      return false;
    }
    aborted->cancelSource.cancel();
    static_cast<void>(completeWith(aborted->completion, detail::makeInternalErrorResponse(requestId, std::string(reason))));
    return true;
  }

  auto failOutboundRequest(const RequestId &requestId, std::string_view detail) -> bool
  {
    const auto frame = activity_.tryEnter();
    std::shared_ptr<OutboundState> unsent;
    {
      const std::scoped_lock lock(mutex_);
      unsent = popInFlightLocked(requestId);
    }
    if (unsent == nullptr)
    {
      return false;
    }
    unsent->cancelSource.cancel();
    static_cast<void>(completeWith(unsent->completion, detail::makeInternalErrorResponse(requestId, "Failed to send outbound request.", std::string(detail))));
    return true;
  }

  auto abortAllInFlightRequests(std::string_view reason) -> std::size_t
  {
    const std::string reasonStr(reason);
    const auto frame = activity_.tryEnter();
    RequestMap aborted;
    {
      const std::scoped_lock lock(mutex_);
      aborted = takeInFlightLocked();
    }
    failOutbound(aborted, reasonStr);
    return aborted.size();
  }

  auto abortAllInboundRequests(std::string_view reason) -> std::size_t
  {
    return sweepInbound(reason.empty() ? std::string("Router stopped before request handler completed.") : std::string(reason));
  }

  auto stopInboundRequests(std::string_view reason) -> std::size_t { return stopInbound(reason.empty() ? std::string(kDefaultInboundStopReason) : std::string(reason)); }

  auto waitForActiveCallbacks() noexcept -> void { quiesce(); }

  auto waitForActiveCallbacks(std::chrono::milliseconds timeout) noexcept -> bool { return quiesceUntil(std::chrono::steady_clock::now() + timeout); }

  /// True when the calling thread is inside a handler or a queued callback that this core runs.
  [[nodiscard]] auto isCallingThreadInside() const noexcept -> bool { return activity_.isCurrentThreadActive(); }

  /// Puts @p callback into the ordered callback queue, behind what is queued already.
  auto queueCallback(std::function<void()> callback) -> void
  {
    if (!callback)
    {
      return;
    }
    enqueueCallback(
      [userCallback = std::move(callback)](Core &core) -> void
      {
        try
        {
          userCallback();
        }
        catch (...)
        {
          reportCurrentException(core.errorReporter_, "Router::queueCallback");
        }
      });
  }

  auto emitProgress(const RequestContext &context, const RequestId &progressToken, double progress, std::optional<double> total, std::optional<std::string> message) -> bool
  {
    const std::string sender = detail::senderKey(context);
    const auto frame = activity_.tryEnter();
    SharedSender outboundSender;
    {
      const std::scoped_lock lock(mutex_);
      if (closed_ || outboundStopped_)
      {
        return false;
      }
      InboundEntry *const entry = findInboundByProgressTokenLocked(sender, progressToken);
      if (entry == nullptr || entry->cancelled || !static_cast<bool>(entry->completion))
      {
        return false;
      }
      if (entry->lastEmittedProgress.has_value() && progress <= *entry->lastEmittedProgress)
      {
        return false;
      }
      entry->lastEmittedProgress = progress;
      outboundSender = outboundMessageSender_;
    }

    Notification progressNotification = util::progress::makeProgressNotification(progressToken, progress, total, std::move(message));
    return !detail::invokeSenderSafely(outboundSender, context, Message {std::move(progressNotification)}).has_value();
  }

private:
  [[nodiscard]] auto isClosed() const -> bool
  {
    const std::scoped_lock lock(mutex_);
    return closed_;
  }

  /// True when nothing can be scheduled any more: neither a handler nor a timeout would ever run.
  [[nodiscard]] auto isRuntimeGone() const noexcept -> bool { return runtime_->isShutdown() || runtime::RuntimeIoAccess::isIoStopped(*runtime_); }

  /// Why a request is refused when isRuntimeGone().
  [[nodiscard]] auto runtimeGoneReason() const noexcept -> const char * { return runtime_->isShutdown() ? kRuntimeShutdownReason : kDefaultOutboundStopReason; }

  [[nodiscard]] auto isHandlerExecutorUnavailable() const noexcept -> bool { return runtime_->isShutdown() || runtime::RuntimeIoAccess::isHandlerStopped(*runtime_); }

  /// Completes @p completion inside a frame, so quiesce() waits for a handler that runs on this
  /// thread. While the handler executor runs, the completion goes through the executor it is bound
  /// to. Afterwards it runs on this thread, whatever it is bound to: bound to the runtime, it
  /// would otherwise be dropped.
  auto completeWith(ResponseCompletion &completion, Response response) noexcept -> bool
  {
    try
    {
      const auto frame = activity_.tryEnter();
      return isHandlerExecutorUnavailable() ? completion.tryCompleteInline(std::move(response)) : completion.tryComplete(std::move(response));
    }
    catch (...)
    {
      return false;
    }
  }

  static auto invokeResponseCallback(const ResponseCallback &callback, Response response, const ErrorReporter &reporter) noexcept -> void
  {
    try
    {
      callback(std::move(response));
    }
    catch (...)
    {
      reportCurrentException(reporter, "Router::sendRequest(callback)");
    }
  }

  static auto runNotificationCallbacks(const RequestContext &context,
                                       const Notification &notification,
                                       const std::optional<ProgressUpdate> &progressUpdate,
                                       const SharedProgressCallback &progressCallback,
                                       const SharedNotificationHandler &methodHandler,
                                       const ErrorReporter &reporter) noexcept -> void
  {
    if (progressCallback != nullptr && progressUpdate.has_value())
    {
      try
      {
        (*progressCallback)(context, *progressUpdate);
      }
      catch (...)
      {
        reportCurrentException(reporter, "Router::dispatchNotification(progress)");
      }
    }
    if (methodHandler != nullptr)
    {
      try
      {
        (*methodHandler)(context, notification);
      }
      catch (...)
      {
        reportCurrentException(reporter, "Router::dispatchNotification(handler)");
      }
    }
  }

  // ---------------------------------------------------------------------------------------------
  // Waiting and the ordered callback queue
  // ---------------------------------------------------------------------------------------------

  /// Returns once no other thread runs router work and no queued callback is left to run, apart
  /// from callbacks queued behind one this thread is running. This is the only place the core
  /// waits. It never drives the runtime: on a manual runtime, work that is posted and not yet
  /// polled holds no frame, and sees the stop flags when it runs.
  auto quiesce() noexcept -> void
  {
    for (;;)
    {
      // A queued run of callbacks_ needs a thread of the handler executor. When none will come
      // (the executor has stopped, or the runtime is manual), or this thread is that thread, run
      // the queue here.
      if (runtime_->isManual() || isHandlerExecutorUnavailable() || runtime::RuntimeIoAccess::runningInHandlerThread(*runtime_))
      {
        runCallbacks();
      }
      if (activity_.join(kQuiesceSlice))
      {
        return;
      }
    }
  }

  /// quiesce() that gives up at @p deadline; false when other threads were still at work then.
  auto quiesceUntil(std::chrono::steady_clock::time_point deadline) noexcept -> bool
  {
    for (;;)
    {
      if (runtime_->isManual() || isHandlerExecutorUnavailable() || runtime::RuntimeIoAccess::runningInHandlerThread(*runtime_))
      {
        runCallbacks();
      }
      const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
      if (activity_.join(std::clamp(left, std::chrono::milliseconds::zero(), kQuiesceSlice)))
      {
        return true;
      }
      if (left <= std::chrono::milliseconds::zero())
      {
        return false;
      }
    }
  }

  auto enqueueCallback(QueuedCallback callback) noexcept -> void
  {
    bool needsRun = false;
    try
    {
      const std::scoped_lock lock(mutex_);
      callbacks_.push_back(std::move(callback));
      if (!callbackRunActive_ && !callbackRunLease_.has_value())
      {
        callbackRunLease_ = activity_.tryAcquire();
        needsRun = true;
      }
    }
    catch (...)
    {
      // Not queued: run it out of order rather than lose it.
      runCallback(callback);
      return;
    }

    if (isHandlerExecutorUnavailable())
    {
      // The thread inside the runtime's shutdown runs no user code: the next thread that drains
      // the queue runs this callback, and the lease taken above waits for it.
      if (!runtime::RuntimeIoAccess::runningInShutdown(*runtime_))
      {
        runCallbacks();
      }
      return;
    }
    if (!needsRun)
    {
      return;
    }
    try
    {
      boost::asio::post(runtime_->handlerExecutor(),
                        [weakSelf = weak_from_this()]() -> void
                        {
                          if (const auto self = weakSelf.lock())
                          {
                            self->runCallbacks();
                          }
                        });
    }
    catch (...)
    {
      runCallbacks();
    }
  }

  /// Leaves @p hold, a hold of activity_ taken on the thread inside the runtime's shutdown, to the
  /// next thread that drains the queue (see the class comment): that thread lets go of it, and if
  /// it is the last hold, runs there what whenIdle() registered. When a run of the queue is active
  /// or pending, its own hold outlives this one (a pending lease is taken only by runCallbacks()
  /// under mutex_; an active run holds the core until it has cleared callbackRunActive_ under
  /// mutex_), so this one goes at once without being the last: the run's thread lets go of the
  /// last. A callback of that run that waits for the router (stop()) therefore does not wait for
  /// this hold, which only a later run could let go of.
  auto leaveToNextDrain(Activity::Lease hold) noexcept -> void
  {
    const std::scoped_lock lock(mutex_);
    if (!callbackRunActive_ && !callbackRunLease_.has_value())
    {
      // runCallbacks() takes it as the lease of the next run.
      callbackRunLease_ = std::move(hold);
      return;
    }
    hold.release();
  }

  /// Drains `callbacks_` on this thread unless another run is active. A callback that reaches this
  /// function again returns at once; its outer run picks up what it queued.
  auto runCallbacks() noexcept -> void
  {
    const std::shared_ptr<Core> keepAlive = weak_from_this().lock();
    std::optional<Activity::Lease> lease;
    {
      const std::scoped_lock lock(mutex_);
      if (callbackRunActive_)
      {
        return;
      }
      lease = std::move(callbackRunLease_);
      callbackRunLease_.reset();
      if (callbacks_.empty())
      {
        return;
      }
      // The run holds the core from the moment it is marked active (see leaveToNextDrain()).
      if (!lease.has_value())
      {
        lease = activity_.tryAcquire();
      }
      callbackRunActive_ = true;
    }

    // No conditional expression over std::optional<Invocation>: Invocation is stack-pinned
    // (copy and move deleted), and MSVC materializes the conditional expression's result
    // through the deleted copy constructor. The frame is direct-initialized instead
    // (guaranteed copy elision); it marks this thread active for the drain's duration.
    if (lease.has_value())
    {
      const std::optional<Activity::Invocation> frame = Activity::adopt(std::move(*lease));
      static_cast<void>(frame);
      drainQueuedCallbacks();
      return;
    }
    drainQueuedCallbacks();
  }

  /// Drains the queued callbacks on this thread until the queue empties. The caller holds the
  /// activity frame and the run flag for the duration of the drain.
  auto drainQueuedCallbacks() noexcept -> void
  {
    for (;;)
    {
      QueuedCallback callback;
      {
        const std::scoped_lock lock(mutex_);
        if (callbacks_.empty())
        {
          callbackRunActive_ = false;
          return;
        }
        callback = std::move(callbacks_.front());
        callbacks_.pop_front();
      }
      runCallback(callback);
    }
  }

  auto runCallback(const QueuedCallback &callback) noexcept -> void
  {
    if (!callback)
    {
      return;
    }
    try
    {
      callback(*this);
    }
    catch (...)
    {
      // Queued callbacks catch and report what user code throws.
    }
  }

  // ---------------------------------------------------------------------------------------------
  // Outbound requests
  // ---------------------------------------------------------------------------------------------

  /// Admits an outbound request. On admission @p completion moves into the returned state;
  /// otherwise it stays with the caller, who completes it with the returned rejection.
  auto admitOutbound(const RequestContext &context, Request request, OutboundRequestOptions options, ResponseCompletion &completion) -> OutboundAdmission
  {
    // Before mutex_: on a runtime shut down already, the watch runs its callback at once.
    watchRuntimeShutdown();

    OutboundAdmission admission;
    const bool stateless = detail::isStatelessRequestContext(context);
    const SharedProgressCallback progressCallback = options.onProgress ? std::make_shared<const ProgressCallback>(std::move(options.onProgress)) : nullptr;
    auto state = std::make_shared<OutboundState>();
    state->context = context;
    state->request = std::move(request);
    state->cancelOnTimeout = options.cancelOnTimeout;
    state->taskAugmented = util::cancellation::isTaskAugmentedRequest(state->request);
    state->progressCallback = progressCallback;
    state->progressToken = util::progress::extractProgressToken(state->request);
    const RequestId &requestId = state->request.id;

    const std::scoped_lock lock(mutex_);
    if (outboundStopped_ || closed_)
    {
      admission.rejection = detail::makeInternalErrorResponse(requestId, outboundStopReason_);
      return admission;
    }
    // Checked under mutex_, after the watch exists: a request admitted before the shutdown
    // flag is set is in the map that failOnRuntimeShutdown() takes once it is set.
    if (runtime_->isShutdown())
    {
      admission.rejection = detail::makeInternalErrorResponse(requestId, kRuntimeShutdownReason);
      return admission;
    }
    if (inFlightRequests_.size() >= maxConcurrentInFlightRequests_)
    {
      admission.rejection = Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Exceeded configured max concurrent in-flight outbound requests."), requestId)};
      return admission;
    }
    if (!stateless && seenOutboundRequestIds_.contains(requestId))
    {
      admission.rejection = Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate outbound request id within session."), requestId)};
      return admission;
    }
    // The seen set is bounded, so an id that is still in flight may have left it.
    if (inFlightRequests_.find(requestId) != inFlightRequests_.end())
    {
      admission.rejection = Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate outbound request id for an in-flight request."), requestId)};
      return admission;
    }
    if (state->progressToken.has_value() && requestIdsByProgressToken_.find(*state->progressToken) != requestIdsByProgressToken_.end())
    {
      admission.rejection = Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate progress token for active outbound request."), requestId)};
      return admission;
    }

    state->sender = outboundMessageSender_;
    if (options.timeout.count() > 0)
    {
      try
      {
        armTimeoutLocked(state, options.timeout);
      }
      catch (const std::exception &ex)
      {
        admission.rejection = detail::makeInternalErrorResponse(requestId, "Failed to arm outbound request timeout.", std::string(ex.what()));
        return admission;
      }
    }

    const bool insertedSeenId = !stateless && seenOutboundRequestIds_.insert(requestId);
    try
    {
      inFlightRequests_.emplace(requestId, state);
      if (state->progressToken.has_value())
      {
        requestIdsByProgressToken_[*state->progressToken] = requestId;
      }
    }
    catch (...)
    {
      if (const auto it = inFlightRequests_.find(requestId); it != inFlightRequests_.end() && it->second == state)
      {
        inFlightRequests_.erase(it);
      }
      if (insertedSeenId)
      {
        seenOutboundRequestIds_.erase(requestId);
      }
      throw;
    }
    state->completion = std::move(completion);
    admission.state = std::move(state);
    return admission;
  }

  auto armTimeoutLocked(const std::shared_ptr<OutboundState> &state, std::chrono::milliseconds timeout) -> void
  {
    auto timer = std::make_unique<boost::asio::steady_timer>(runtime_->ioExecutor());
    timer->expires_after(timeout);
    timer->async_wait(
      [weakSelf = weak_from_this(), weakState = std::weak_ptr<OutboundState>(state)](const boost::system::error_code &errorCode) -> void
      {
        if (errorCode)
        {
          return;
        }
        const auto self = weakSelf.lock();
        const auto timedOut = weakState.lock();
        if (self != nullptr && timedOut != nullptr)
        {
          self->handleTimeout(timedOut);
        }
      });
    state->timeoutTimer = std::move(timer);
  }

  static auto cancelTimerLocked(OutboundState &state) noexcept -> void
  {
    if (state.timeoutTimer != nullptr)
    {
      try
      {
        state.timeoutTimer->cancel();
      }
      catch (...)
      {
        // Ignore timer cancel errors during shutdown.
      }
      state.timeoutTimer.reset();
    }
  }

  /// Calls the sender for an admitted request on the current thread, inside the caller's frame.
  auto sendAdmitted(const std::shared_ptr<OutboundState> &state) -> void
  {
    if (state->cancelSource.isCancelled())
    {
      return;
    }
    const std::optional<std::string> sendError = detail::invokeSenderSafely(state->sender, state->context, Message {state->request});
    if (sendError.has_value() && !state->cancelSource.isCancelled())
    {
      failUnsent(state, "Failed to send outbound request.", *sendError);
    }
  }

  auto failUnsent(const std::shared_ptr<OutboundState> &state, std::string message, const std::optional<std::string> &data) -> void
  {
    const auto frame = activity_.tryEnter();
    {
      const std::scoped_lock lock(mutex_);
      if (!popIfInFlightLocked(*state))
      {
        return;
      }
    }
    state->cancelSource.cancel();
    static_cast<void>(completeWith(state->completion, detail::makeInternalErrorResponse(state->request.id, std::move(message), data)));
  }

  auto handleTimeout(const std::shared_ptr<OutboundState> &state) -> void
  {
    const RequestId &requestId = state->request.id;
    const auto frame = activity_.tryEnter();
    bool sendCancellation = false;
    {
      const std::scoped_lock lock(mutex_);
      if (!popIfInFlightLocked(*state))
      {
        return;
      }
      ignoredResponseIds_.insert(requestId);
      const bool cancellable = state->cancelOnTimeout && state->request.method != "initialize";
      if (cancellable && state->taskAugmented)
      {
        // The task id is only known from the late response: dispatchResponse() cancels the task.
        pendingTaskCancellationByRequestId_.insert(requestId, state->context);
      }
      sendCancellation = cancellable && !state->taskAugmented && !closed_;
    }
    state->cancelSource.cancel();
    static_cast<void>(completeWith(state->completion, detail::makeInternalErrorResponse(requestId, "Request timed out.")));
    if (!sendCancellation)
    {
      return;
    }

    try
    {
      boost::asio::post(runtime_->handlerExecutor(),
                        [weakSelf = weak_from_this(),
                         context = state->context,
                         message = Message {util::cancellation::makeCancelledNotification(requestId, std::string("Request timed out."))}]() mutable -> void
                        {
                          if (const auto self = weakSelf.lock())
                          {
                            self->sendTimeoutCancellation(context, std::move(message));
                          }
                        });
    }
    catch (...)
    {
      reportCurrentException(errorReporter_, "Router::handleRequestTimeout");
    }
  }

  auto sendTimeoutCancellation(const RequestContext &context, Message message) -> void
  {
    const auto frame = activity_.tryEnter();
    SharedSender sender;
    {
      const std::scoped_lock lock(mutex_);
      if (closed_ || outboundStopped_)
      {
        return;
      }
      sender = outboundMessageSender_;
    }
    const auto cancelError = detail::invokeSenderSafely(sender, context, std::move(message));
    if (cancelError.has_value())
    {
      reportError(errorReporter_, "Router::handleRequestTimeout", "Failed to send cancellation notification: " + *cancelError);
    }
  }

  auto popInFlightLocked(const RequestId &requestId) -> std::shared_ptr<OutboundState>
  {
    const auto it = inFlightRequests_.find(requestId);
    if (it == inFlightRequests_.end())
    {
      return nullptr;
    }
    std::shared_ptr<OutboundState> state = std::move(it->second);
    inFlightRequests_.erase(it);
    if (state->progressToken.has_value())
    {
      requestIdsByProgressToken_.erase(*state->progressToken);
    }
    cancelTimerLocked(*state);
    return state;
  }

  /// Removes @p state if it is still the in-flight request under its id. The caller holds a
  /// reference, so nothing is destroyed here.
  auto popIfInFlightLocked(OutboundState &state) -> bool
  {
    const auto it = inFlightRequests_.find(state.request.id);
    if (it == inFlightRequests_.end() || it->second.get() != &state)
    {
      return false;
    }
    inFlightRequests_.erase(it);
    if (state.progressToken.has_value())
    {
      requestIdsByProgressToken_.erase(*state.progressToken);
    }
    cancelTimerLocked(state);
    return true;
  }

  auto takeInFlightLocked() noexcept -> RequestMap
  {
    for (const auto &entry : inFlightRequests_)
    {
      cancelTimerLocked(*entry.second);
    }
    RequestMap taken = std::move(inFlightRequests_);
    inFlightRequests_.clear();
    requestIdsByProgressToken_.clear();
    return taken;
  }

  auto failOutbound(const RequestMap &states, const std::string &reason) -> void
  {
    for (const auto &entry : states)
    {
      entry.second->cancelSource.cancel();
      static_cast<void>(completeWith(entry.second->completion, detail::makeInternalErrorResponse(entry.first, reason)));
    }
  }

  auto stopOutbound(std::string_view reason, CloseRouter closeRouter) -> void
  {
    const std::string effectiveReason = reason.empty() ? std::string(kDefaultOutboundStopReason) : std::string(reason);
    // Holding the frame while delivering lets a concurrent stop wait until every request is answered.
    const auto frame = activity_.tryEnter();
    RequestMap stopped;
    {
      const std::scoped_lock lock(mutex_);
      outboundStopped_ = true;
      if (closeRouter == CloseRouter::kYes)
      {
        closed_ = true;
      }
      outboundStopReason_ = effectiveReason;
      stopped = takeInFlightLocked();
    }
    failOutbound(stopped, effectiveReason);
  }

  /// Subscribes failOnRuntimeShutdown() to the runtime's shutdown, once, with the first outbound
  /// request: a router that sends none (most server sessions) holds no subscription.
  auto watchRuntimeShutdown() -> void { std::call_once(runtimeShutdownWatchOnce_, &Core::subscribeToRuntimeShutdown, this); }

  /// What watchRuntimeShutdown() runs once. The subscription refers to the core weakly.
  auto subscribeToRuntimeShutdown() -> void
  {
    runtimeShutdownWatch_ = runtime::RuntimeIoAccess::shutdownToken(*runtime_).subscribeInline(
      [weakSelf = weak_from_this()]() -> void
      {
        if (const auto self = weakSelf.lock())
        {
          self->failOnRuntimeShutdown();
        }
      });
  }

  /// Ends every outbound request in flight: once the runtime is shut down, no response, timeout
  /// or queued send of it runs any more. Runs on the thread inside Runtime::shutdown() (see the
  /// class comment); a concurrent response, timeout or stop that took a request first ends it.
  ///
  /// What runs on that thread, per kind of completion (completeWith() delivers inline once the
  /// runtime is shut down, whatever executor a completion is bound to):
  /// - the promise of sendRequest()'s future is set;
  /// - a ResponseCallback is only queued (sendRequestCallback() -> enqueueCallback()), and runs on
  ///   the next thread that drains the queue;
  /// - a detail::Completion of asyncSendRequest()/sendRequestInline() runs here. The SDK's own
  ///   (the request, server/discover and subscriptions/listen completions of Client::Core) set
  ///   promises, update state under their own locks, and queue what reaches the application in
  ///   this router's callback queue; none of them waits.
  ///
  /// A router with no request in flight is left alone: none is admitted any more (admitOutbound()
  /// reads the shutdown flag under mutex_), so it takes no frame. The frame of one that has some is
  /// not let go of here but handed to the next thread that drains the queue (leaveToNextDrain()):
  /// what waits for the router to go idle (whenIdle()) does not run on this thread.
  auto failOnRuntimeShutdown() noexcept -> void
  {
    try
    {
      {
        const std::scoped_lock lock(mutex_);
        if (inFlightRequests_.empty())
        {
          return;
        }
      }
      // Held while delivering, like stopOutbound(): a concurrent stop waits for the answers.
      std::optional<Activity::Invocation> frame = activity_.tryEnter();
      {
        RequestMap ended;
        {
          const std::scoped_lock lock(mutex_);
          ended = takeInFlightLocked();
        }
        failOutbound(ended, kRuntimeShutdownReason);
      }
      if (frame.has_value())
      {
        leaveToNextDrain(activity_.transferToLease(*frame));
      }
    }
    catch (...)
    {
      // Runs inside Runtime::shutdown(), which is noexcept; completeWith() throws nothing.
    }
  }

  auto observeProgressLocked(const ProgressUpdate &update) -> SharedProgressCallback
  {
    const auto idIt = requestIdsByProgressToken_.find(update.progressToken);
    if (idIt == requestIdsByProgressToken_.end())
    {
      return nullptr;
    }
    const auto reqIt = inFlightRequests_.find(idIt->second);
    if (reqIt == inFlightRequests_.end())
    {
      return nullptr;
    }
    OutboundState &state = *reqIt->second;
    if (state.lastObservedProgress.has_value() && update.progress <= *state.lastObservedProgress)
    {
      return nullptr;
    }
    state.lastObservedProgress = update.progress;
    return state.progressCallback;
  }

  // ---------------------------------------------------------------------------------------------
  // Inbound requests
  // ---------------------------------------------------------------------------------------------

  /// Admits an inbound request. On admission @p completion moves into the returned entry;
  /// otherwise it stays with the caller, who completes it with the returned rejection.
  /// @p queuedStart is given when the handler starts later on the handler executor.
  auto admitInbound(const RequestContext &context, const Request &request, ResponseCompletion &completion, std::optional<InboundStart> queuedStart) -> InboundAdmission
  {
    InboundAdmission admission;
    auto entry = std::make_shared<InboundEntry>(detail::senderKey(context), request.id);
    entry->method = request.method;
    entry->taskAugmented = util::cancellation::isTaskAugmentedRequest(request);
    entry->progressToken = util::progress::extractProgressToken(request);
    const std::string &sender = entry->sender;

    const std::scoped_lock lock(mutex_);
    // Checked first: the refusal names the reason whatever else is wrong with the request, and
    // the id is not remembered as seen.
    if (inboundStopped_)
    {
      admission.rejection = detail::makeInternalErrorResponse(request.id, inboundStopReason_);
      return admission;
    }
    if (!detail::isStatelessRequestContext(context) && !seenRequestIdsBySender_.insert(sender, request.id))
    {
      admission.rejection = Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate request id for sender within session."), request.id)};
      return admission;
    }
    const auto handlerIt = requestHandlers_.find(request.method);
    if (handlerIt == requestHandlers_.end() || handlerIt->second == nullptr)
    {
      admission.rejection = Response {makeErrorResponse(makeMethodNotFoundError(), request.id)};
      return admission;
    }
    if (closed_)
    {
      admission.rejection = detail::makeInternalErrorResponse(request.id, "Router is shutting down.");
      return admission;
    }

    std::size_t activeInbound = 0;
    for (const auto &senderEntry : inboundRequestsBySender_)
    {
      activeInbound += senderEntry.second.size();
    }
    if (activeInbound >= maxConcurrentInFlightRequests_)
    {
      admission.rejection = Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Exceeded configured max concurrent in-flight inbound requests."), request.id)};
      return admission;
    }
    if (const auto senderIt = inboundRequestsBySender_.find(sender); senderIt != inboundRequestsBySender_.end() && senderIt->second.find(request.id) != senderIt->second.end())
    {
      admission.rejection = Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate request id for an in-flight request of this sender."), request.id)};
      return admission;
    }
    if (entry->progressToken.has_value())
    {
      const auto tokensIt = inboundRequestIdsByProgressTokenBySender_.find(sender);
      if (tokensIt != inboundRequestIdsByProgressTokenBySender_.end() && tokensIt->second.find(*entry->progressToken) != tokensIt->second.end())
      {
        admission.rejection = Response {makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate progress token for active inbound request."), request.id)};
        return admission;
      }
    }

    linkInboundLocked(entry);
    admission.handler = handlerIt->second;
    if (queuedStart.has_value())
    {
      queuedStart->handler = admission.handler;
      entry->start = std::move(queuedStart);
    }
    else
    {
      // The calling thread runs the handler next: the request is taken in this step.
      entry->handlerRunning = true;
    }
    entry->completion = std::move(completion);
    admission.entry = std::move(entry);
    return admission;
  }

  auto linkInboundLocked(const std::shared_ptr<InboundEntry> &entry) -> void
  {
    try
    {
      inboundRequestsBySender_[entry->sender].emplace(entry->id, entry);
      if (entry->progressToken.has_value())
      {
        inboundRequestIdsByProgressTokenBySender_[entry->sender][*entry->progressToken] = entry->id;
      }
    }
    catch (...)
    {
      unlinkInboundLocked(*entry);
      throw;
    }
  }

  /// Removes @p entry from the tables. The caller holds a reference, so nothing is destroyed here.
  auto unlinkInboundLocked(const InboundEntry &entry) noexcept -> void
  {
    if (const auto senderIt = inboundRequestsBySender_.find(entry.sender); senderIt != inboundRequestsBySender_.end())
    {
      if (const auto reqIt = senderIt->second.find(entry.id); reqIt != senderIt->second.end() && reqIt->second.get() == &entry)
      {
        senderIt->second.erase(reqIt);
      }
      if (senderIt->second.empty())
      {
        inboundRequestsBySender_.erase(senderIt);
      }
    }
    if (!entry.progressToken.has_value())
    {
      return;
    }
    if (const auto tokensIt = inboundRequestIdsByProgressTokenBySender_.find(entry.sender); tokensIt != inboundRequestIdsByProgressTokenBySender_.end())
    {
      if (const auto tokenIt = tokensIt->second.find(*entry.progressToken); tokenIt != tokensIt->second.end() && tokenIt->second == entry.id)
      {
        tokensIt->second.erase(tokenIt);
      }
      if (tokensIt->second.empty())
      {
        inboundRequestIdsByProgressTokenBySender_.erase(tokensIt);
      }
    }
  }

  auto removeInboundLocked(InboundEntry &entry) noexcept -> void
  {
    if (!entry.removed)
    {
      entry.removed = true;
      unlinkInboundLocked(entry);
    }
  }

  auto findInboundByProgressTokenLocked(const std::string &sender, const RequestId &progressToken) -> InboundEntry *
  {
    const auto tokensIt = inboundRequestIdsByProgressTokenBySender_.find(sender);
    if (tokensIt == inboundRequestIdsByProgressTokenBySender_.end())
    {
      return nullptr;
    }
    const auto tokenIt = tokensIt->second.find(progressToken);
    if (tokenIt == tokensIt->second.end())
    {
      return nullptr;
    }
    const auto senderIt = inboundRequestsBySender_.find(sender);
    if (senderIt == inboundRequestsBySender_.end())
    {
      return nullptr;
    }
    const auto reqIt = senderIt->second.find(tokenIt->second);
    return reqIt != senderIt->second.end() ? reqIt->second.get() : nullptr;
  }

  auto markInboundCancelledLocked(const std::string &sender, const RequestId &requestId) -> void
  {
    const auto senderIt = inboundRequestsBySender_.find(sender);
    if (senderIt == inboundRequestsBySender_.end())
    {
      return;
    }
    const auto reqIt = senderIt->second.find(requestId);
    if (reqIt != senderIt->second.end() && reqIt->second->method != "initialize" && !reqIt->second->taskAugmented)
    {
      reqIt->second->cancelled = true;
    }
  }

  /// Runs on the handler executor: starts the handler of a request queued by dispatchInbound().
  auto startInbound(const std::shared_ptr<InboundEntry> &entry) -> void
  {
    const auto frame = activity_.tryEnter();
    std::optional<InboundStart> start;
    bool closed = false;
    {
      const std::scoped_lock lock(mutex_);
      if (entry->removed || !entry->start.has_value())
      {
        return;
      }
      start = std::move(entry->start);
      entry->start.reset();
      closed = closed_;
      if (closed)
      {
        removeInboundLocked(*entry);
      }
      else
      {
        // Taken in the same step as the start: no sweep finds the request neither queued nor
        // running between here and the handler call.
        entry->handlerRunning = true;
      }
    }
    if (closed)
    {
      static_cast<void>(completeWith(entry->completion, detail::makeInternalErrorResponse(entry->id, "Router is shutting down.")));
      return;
    }
    runInboundHandler(entry, *start->handler, start->context, start->request);
  }

  /// Calls @p handler on the current thread, inside the caller's frame, for a request the
  /// caller marked as running its handler (InboundEntry::handlerRunning).
  auto runInboundHandler(const std::shared_ptr<InboundEntry> &entry, const AsyncRequestHandler &handler, const RequestContext &context, const Request &request) -> void
  {
    detail::runRouterSyncHook(detail::RouterSyncPoint::kInboundHandlerStarting, request, errorReporter_);
    Responder responder;
    try
    {
      responder = makeInboundResponder(entry);
    }
    catch (...)
    {
      rejectInbound(entry, "Failed to dispatch inbound request.");
      return;
    }
    try
    {
      handler(context, request, std::move(responder));
    }
    catch (...)
    {
      static_cast<void>(responder.respond(detail::makeInternalErrorResponse(request.id, "Request handler threw an exception.")));
      reportCurrentException(errorReporter_, "Router::dispatchRequest(sync handler)");
    }
    {
      const std::scoped_lock lock(mutex_);
      entry->handlerRunning = false;
    }
  }

  auto makeInboundResponder(const std::shared_ptr<InboundEntry> &entry) -> Responder
  {
    // The responder refers to the core weakly, so one that user code keeps holds nothing back.
    // Once the core is gone, stop() has answered the request.
    return {
      entry->id,
      [weakSelf = weak_from_this(), entry](Response response) -> void
      {
        const auto self = weakSelf.lock();
        if (self == nullptr)
        {
          return;
        }
        static_cast<void>(self->completeWith(entry->completion, std::move(response)));
        const std::scoped_lock lock(self->mutex_);
        self->removeInboundLocked(*entry);
      },
    };
  }

  auto rejectInbound(const std::shared_ptr<InboundEntry> &entry, std::string message) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      removeInboundLocked(*entry);
    }
    static_cast<void>(completeWith(entry->completion, detail::makeInternalErrorResponse(entry->id, std::move(message))));
  }

  /// Fails every pending inbound request with @p reason, except one whose handler is still
  /// running (handlerRunning), on either dispatch path. That handler answers the request itself:
  /// a handler that stops or destroys its router is answered with its own result, and a sweep
  /// made from the handler's own stop() releases nothing its stack still unwinds through (on the
  /// runner's request path the completion holds the server). A handler that returns without
  /// answering leaves its request pending until its responder answers or a later sweep fails it.
  /// A request whose handler has not started never runs and is failed here, as is one whose
  /// handler has returned.
  auto sweepInbound(const std::string &reason) -> std::size_t
  {
    const auto frame = activity_.tryEnter();
    // Released after the lock is gone: an entry holds its handler and its request.
    std::vector<std::shared_ptr<InboundEntry>> swept;
    {
      const std::scoped_lock lock(mutex_);
      for (const auto &senderEntry : inboundRequestsBySender_)
      {
        for (const auto &requestEntry : senderEntry.second)
        {
          const std::shared_ptr<InboundEntry> &entry = requestEntry.second;
          if (entry->handlerRunning)
          {
            continue;
          }
          swept.push_back(entry);
        }
      }
      for (const std::shared_ptr<InboundEntry> &entry : swept)
      {
        removeInboundLocked(*entry);
      }
    }
    std::size_t completedCount = 0;
    for (const std::shared_ptr<InboundEntry> &entry : swept)
    {
      if (completeWith(entry->completion, detail::makeInternalErrorResponse(entry->id, reason)))
      {
        ++completedCount;
      }
    }
    return completedCount;
  }

  /// From now on every inbound request is refused with @p reason. Those whose handler has not
  /// started are failed with it as well and their handlers never run; a request whose handler
  /// has started is left alone.
  auto stopInbound(const std::string &reason) -> std::size_t
  {
    const auto frame = activity_.tryEnter();
    // Destroyed after the lock is released: an entry holds its handler and its request.
    std::vector<std::shared_ptr<InboundEntry>> unstarted;
    {
      const std::scoped_lock lock(mutex_);
      inboundStopped_ = true;
      inboundStopReason_ = reason;
      for (const auto &senderEntry : inboundRequestsBySender_)
      {
        for (const auto &requestEntry : senderEntry.second)
        {
          if (requestEntry.second->start.has_value())
          {
            unstarted.push_back(requestEntry.second);
          }
        }
      }
      for (const std::shared_ptr<InboundEntry> &entry : unstarted)
      {
        removeInboundLocked(*entry);
      }
    }

    std::size_t completedCount = 0;
    for (const std::shared_ptr<InboundEntry> &entry : unstarted)
    {
      if (completeWith(entry->completion, detail::makeInternalErrorResponse(entry->id, reason)))
      {
        ++completedCount;
      }
    }
    return completedCount;
  }

  std::shared_ptr<runtime::Runtime> runtime_;
  /// See watchRuntimeShutdown(); written once, under runtimeShutdownWatchOnce_.
  std::once_flag runtimeShutdownWatchOnce_;
  ::mcp::detail::CancelRegistration runtimeShutdownWatch_;
  std::size_t maxConcurrentInFlightRequests_;
  HandlerConcurrency handlerConcurrency_;
  ErrorReporter errorReporter_;
  Activity activity_;

  mutable std::mutex mutex_;
  bool closed_ = false;
  bool outboundStopped_ = false;
  std::string outboundStopReason_ = kDefaultOutboundStopReason;
  bool inboundStopped_ = false;
  std::string inboundStopReason_ = kDefaultInboundStopReason;
  SharedSender outboundMessageSender_;
  std::unordered_map<std::string, SharedRequestHandler> requestHandlers_;
  std::unordered_map<std::string, SharedNotificationHandler> notificationHandlers_;

  RequestMap inFlightRequests_;
  detail::BoundedRequestIdSet seenOutboundRequestIds_;
  detail::BoundedRequestIdSet ignoredResponseIds_;
  PendingTaskCancellationMap pendingTaskCancellationByRequestId_;
  ProgressTokenMap requestIdsByProgressToken_;

  InboundSenderMap inboundRequestsBySender_;
  std::unordered_map<std::string, ProgressTokenMap> inboundRequestIdsByProgressTokenBySender_;
  detail::BoundedSenderRequestIdMap seenRequestIdsBySender_;

  std::deque<QueuedCallback> callbacks_;
  bool callbackRunActive_ = false;
  std::optional<Activity::Lease> callbackRunLease_;
};

Router::Router(RouterOptions options)
  : core_(std::make_shared<Core>(std::move(options)))
{
}

Router::~Router() noexcept
{
  if (core_ != nullptr)
  {
    core_->destroy();
  }
}

auto Router::setOutboundMessageSender(OutboundMessageSender sender) -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->setOutboundMessageSender(std::move(sender));
  }
}

auto Router::registerRequestHandler(std::string method, RequestHandler handler) -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->registerAsyncHandler(std::move(method), core->adaptLegacyHandler(std::move(handler)));
  }
}

auto Router::registerRequestHandler(std::string method, AsyncRequestHandler handler) -> void
{
  registerAsyncRequestHandler(std::move(method), std::move(handler));
}

auto Router::registerAsyncRequestHandler(std::string method, AsyncRequestHandler handler) -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->registerAsyncHandler(std::move(method), std::move(handler));
  }
}

auto Router::adaptRequestHandler(RequestHandler handler) const -> AsyncRequestHandler
{
  const std::shared_ptr<Core> core = core_;
  return core != nullptr ? core->adaptLegacyHandler(std::move(handler)) : AsyncRequestHandler {};
}

auto Router::registerNotificationHandler(std::string method, NotificationHandler handler) -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->registerNotificationHandler(std::move(method), std::move(handler));
  }
}

auto Router::unregisterHandler(const std::string &method) -> bool
{
  const std::shared_ptr<Core> core = core_;
  return core != nullptr && core->unregisterHandler(method);
}

auto Router::dispatchRequest(const RequestContext &context, const Request &request) -> std::future<Response>
{
  const std::shared_ptr<Core> core = core_;
  return core->dispatchRequest(context, request);
}

auto Router::dispatchInbound(const RequestContext &context, const Request &request, ::mcp::detail::Completion<Response> completion) -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->dispatchInbound(context, request, std::move(completion));
  }
}

auto Router::dispatchNotification(const RequestContext &context, const Notification &notification) -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->dispatchNotification(context, notification, Core::NotificationDelivery::kCallingThread);
  }
}

auto Router::queueNotification(const RequestContext &context, const Notification &notification) -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->dispatchNotification(context, notification, Core::NotificationDelivery::kOrderedQueue);
  }
}

auto Router::sendRequest(const RequestContext &context, Request request, OutboundRequestOptions options) -> std::future<Response>
{
  const std::shared_ptr<Core> core = core_;
  return core->sendRequestFuture(context, std::move(request), std::move(options));
}

auto Router::sendRequest(const RequestContext &context, Request request, OutboundRequestOptions options, ResponseCallback callback) -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->sendRequestCallback(context, std::move(request), std::move(options), std::move(callback));
  }
}

auto Router::asyncSendRequest(const RequestContext &context, Request request, OutboundRequestOptions options, ::mcp::detail::Completion<Response> completion) -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->asyncSendRequest(context, std::move(request), std::move(options), std::move(completion));
  }
}

auto Router::sendRequestInline(const RequestContext &context, Request request, OutboundRequestOptions options, ::mcp::detail::Completion<Response> completion) -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->sendRequestInline(context, std::move(request), std::move(options), std::move(completion));
  }
}

auto Router::sendNotification(const RequestContext &context, Notification notification) const -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->sendNotification(context, std::move(notification));
  }
}

auto Router::dispatchResponse(const RequestContext &context, const Response &response) -> bool
{
  const std::shared_ptr<Core> core = core_;
  return core != nullptr && core->dispatchResponse(context, response);
}

auto Router::stop(std::string_view reason) noexcept -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->stop(reason);
  }
}

auto Router::stopOutboundRequests(std::string_view reason) -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->stopOutboundRequests(reason);
  }
}

auto Router::abortInFlightRequest(const RequestId &requestId, std::string_view reason) -> bool
{
  const std::shared_ptr<Core> core = core_;
  return core != nullptr && core->abortInFlightRequest(requestId, reason);
}

auto Router::failOutboundRequest(const RequestId &requestId, std::string_view detail) -> bool
{
  const std::shared_ptr<Core> core = core_;
  return core != nullptr && core->failOutboundRequest(requestId, detail);
}

auto Router::abortAllInFlightRequests(std::string_view reason) -> std::size_t
{
  const std::shared_ptr<Core> core = core_;
  return core != nullptr ? core->abortAllInFlightRequests(reason) : 0U;
}

auto Router::abortAllInboundRequests(std::string_view reason) -> std::size_t
{
  const std::shared_ptr<Core> core = core_;
  return core != nullptr ? core->abortAllInboundRequests(reason) : 0U;
}

auto Router::stopInboundRequests(std::string_view reason) -> std::size_t
{
  const std::shared_ptr<Core> core = core_;
  return core != nullptr ? core->stopInboundRequests(reason) : 0U;
}

auto Router::waitForActiveCallbacks() noexcept -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->waitForActiveCallbacks();
  }
}

auto Router::waitForActiveCallbacks(std::chrono::milliseconds timeout) noexcept -> bool
{
  const std::shared_ptr<Core> core = core_;
  return core == nullptr || core->waitForActiveCallbacks(timeout);
}

auto Router::queueCallback(std::function<void()> callback) -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->queueCallback(std::move(callback));
  }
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
  const std::shared_ptr<Core> core = core_;
  return core != nullptr && core->emitProgress(context, progressToken, progress, total, std::move(message));
}

auto detail::RouterAccess::isCallingThreadInside(const Router &router) noexcept -> bool
{
  const std::shared_ptr<Router::Core> core = router.core_;
  return core != nullptr && core->isCallingThreadInside();
}

auto detail::RouterAccess::stopOutboundRequestsWithoutWaiting(Router &router, std::string_view reason) -> void
{
  const std::shared_ptr<Router::Core> core = router.core_;
  if (core != nullptr)
  {
    core->stopOutboundRequestsWithoutWaiting(reason);
  }
}

auto detail::RouterAccess::whenIdle(Router &router, std::function<void()> callback) -> void
{
  const std::shared_ptr<Router::Core> core = router.core_;
  if (core == nullptr)
  {
    callback();
    return;
  }
  core->whenIdle(std::move(callback));
}

auto detail::setRouterSyncHook(std::function<void(RouterSyncPoint, const Request &)> hook) -> void
{
  RouterSyncHookSlot &slot = routerSyncHookSlot();
  std::shared_ptr<const std::function<void(RouterSyncPoint, const Request &)>> installed;
  if (hook)
  {
    installed = std::make_shared<const std::function<void(RouterSyncPoint, const Request &)>>(std::move(hook));
  }
  slot.installed.store(installed != nullptr, std::memory_order_release);
  std::atomic_store(&slot.hook, std::move(installed));
}

}  // namespace mcp::jsonrpc
