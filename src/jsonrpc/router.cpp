#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <iterator>
#include <list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mcp/jsonrpc/router.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/system/error_code.hpp>
#include <jsoncons/json.hpp>

#include "mcp/detail/async_scope.hpp"
#include "mcp/detail/cancel_source.hpp"
#include "mcp/detail/completion.hpp"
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

static auto invokeSenderSafely(const OutboundMessageSender &sender, const RequestContext &context, Message message) -> std::optional<std::string>
{
  if (!sender)
  {
    return std::string("no outbound message sender configured");
  }
  try
  {
    sender(context, std::move(message));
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

}  // namespace detail

class Router::Core : public std::enable_shared_from_this<Router::Core>
{
public:
  using Strand = boost::asio::strand<boost::asio::any_io_executor>;

  explicit Core(RouterOptions options)
    : runtime_(options.runtime != nullptr ? std::move(options.runtime) : runtime::Runtime::shared())
    , protocolStrand_(boost::asio::make_strand(runtime_->ioExecutor()))
    , callbackStrand_(boost::asio::make_strand(runtime_->handlerExecutor()))
    , maxConcurrentInFlightRequests_(options.maxConcurrentInFlightRequests)
    , errorReporter_(std::move(options.errorReporter))
  {
    static_cast<void>(detail::outOfMemoryExceptionPtr());
    postShutdownOutboundPendingLease_ = postShutdownOutboundGate_.tryAcquire();
    postShutdownOutboundGate_.close();
    postShutdownInboundPendingLease_ = postShutdownInboundGate_.tryAcquire();
    postShutdownInboundGate_.close();
  }
  ~Core() noexcept
  {
    PendingResponseCallback *cursor = pendingResponseCallbacks_.exchange(nullptr, std::memory_order_acq_rel);
    while (cursor != nullptr)
    {
      std::unique_ptr<PendingResponseCallback> current(cursor);
      cursor = current->next;
    }
    PendingProtocolOp *opCursor = pendingProtocolOps_.exchange(nullptr, std::memory_order_acq_rel);
    while (opCursor != nullptr)
    {
      std::unique_ptr<PendingProtocolOp> current(opCursor);
      opCursor = current->next;
    }
  }

  Core(const Core &) = delete;
  auto operator=(const Core &) -> Core & = delete;
  Core(Core &&) = delete;
  auto operator=(Core &&) -> Core & = delete;

  enum class SyncCallPhase : std::uint8_t
  {
    kQueued = 0,
    kRunning = 1,
    kDone = 2,
    kAbandoned = 3,
  };

  struct SyncCallStateBase
  {
    ::mcp::detail::AsyncScope sync;
    std::atomic<std::uint8_t> phase {static_cast<std::uint8_t>(SyncCallPhase::kQueued)};
    std::exception_ptr failure;
  };

  template<typename ReturnType>
  struct SyncCallState : SyncCallStateBase
  {
    std::optional<ReturnType> resultValue;
  };

  auto waitStepForSyncCall(SyncCallStateBase &callState, bool onIoThread) noexcept -> bool
  {
    constexpr std::chrono::milliseconds kIoThreadWaitSlice {1};
    constexpr std::chrono::milliseconds kExternalWaitSlice {2};

    if (!onIoThread)
    {
      return callState.sync.join(kExternalWaitSlice);
    }
    if (runtime::RuntimeIoAccess::pollIoOneOnCurrentThread(*runtime_))
    {
      return callState.phase.load(std::memory_order_acquire) == static_cast<std::uint8_t>(SyncCallPhase::kDone);
    }
    return callState.sync.join(kIoThreadWaitSlice);
  }

  auto waitForSyncCall(SyncCallStateBase &callState, bool onIoThread) noexcept -> bool
  {
    for (;;)
    {
      if (callState.phase.load(std::memory_order_acquire) == static_cast<std::uint8_t>(SyncCallPhase::kDone))
      {
        callState.sync.join();
        return true;
      }
      if (waitStepForSyncCall(callState, onIoThread))
      {
        callState.sync.join();
        return callState.phase.load(std::memory_order_acquire) == static_cast<std::uint8_t>(SyncCallPhase::kDone);
      }
      if (runtime::RuntimeIoAccess::isIoStopped(*runtime_))
      {
        auto expected = static_cast<std::uint8_t>(SyncCallPhase::kQueued);
        if (callState.phase.compare_exchange_strong(expected, static_cast<std::uint8_t>(SyncCallPhase::kAbandoned), std::memory_order_acq_rel))
        {
          return false;
        }
      }
    }
  }

  class AtomicFlagReset
  {
  public:
    explicit AtomicFlagReset(std::atomic<bool> *flag) noexcept
      : flag_(flag)
    {
    }
    ~AtomicFlagReset() noexcept { flag_->store(false, std::memory_order_seq_cst); }
    AtomicFlagReset(const AtomicFlagReset &) = delete;
    auto operator=(const AtomicFlagReset &) -> AtomicFlagReset & = delete;
    AtomicFlagReset(AtomicFlagReset &&) = delete;
    auto operator=(AtomicFlagReset &&) -> AtomicFlagReset & = delete;

  private:
    std::atomic<bool> *flag_;
  };

  /// A manual runtime has no thread of its own: protocol state is touched by whichever threads call
  /// poll() and the public methods. This is the mutual exclusion those threads share.
  template<typename Fn>
  auto runSerializedManualProtocol(Fn &&callable) -> decltype(std::forward<Fn>(callable)())
  {
    if (manualProtocolScope_.isCurrentThreadActive())
    {
      return std::forward<Fn>(callable)();
    }
    while (manualProtocolActive_.exchange(true, std::memory_order_seq_cst))
    {
      manualProtocolScope_.join();
    }
    const AtomicFlagReset reset(&manualProtocolActive_);
    const auto inv = manualProtocolScope_.tryEnter();
    static_cast<void>(inv);
    return std::forward<Fn>(callable)();
  }

  /// Runs @p body with protocol state held, from a handler posted to protocolStrand_.
  template<typename Fn>
  auto withProtocolStateOnStrand(const Fn &body) -> void
  {
    Core *const self = this;
    const auto guarded = [self, &body]() -> void
    {
      if (const auto strandInv = self->protocolActivity_.tryEnter(); strandInv.has_value())
      {
        body();
      }
    };
    if (runtime_->isManual())
    {
      runSerializedManualProtocol(guarded);
      return;
    }
    guarded();
  }

  template<typename ReturnType, typename Callable>
  auto invokeOnProtocolStrandSync(Callable &&callable, ReturnType fallbackOnDrop) -> ReturnType
  {
    if (runtime_->isManual())
    {
      Core *const self = this;
      return runSerializedManualProtocol(
        [self, &callable, &fallbackOnDrop]() -> ReturnType
        {
          const auto strandInv = self->protocolActivity_.tryEnter();
          return strandInv.has_value() ? std::forward<Callable>(callable)(self) : std::move(fallbackOnDrop);
        });
    }
    if (protocolStrand_.running_in_this_thread())
    {
      const auto strandInv = protocolActivity_.tryEnter();
      return strandInv.has_value() ? std::forward<Callable>(callable)(this) : std::move(fallbackOnDrop);
    }
    if (runtime_->isShutdown())
    {
      return fallbackOnDrop;
    }

    const auto callState = std::make_shared<SyncCallState<ReturnType>>();
    auto lease = callState->sync.tryAcquire();
    callState->sync.close();
    if (!lease.has_value())
    {
      return fallbackOnDrop;
    }

    const bool onIoThread = runtime::RuntimeIoAccess::runningInIoThread(*runtime_);
    auto strandStep = [weakSelf = weak_from_this(), callState, stepLease = std::move(*lease), workFn = std::forward<Callable>(callable)]() mutable noexcept -> void
    {
      const auto self = weakSelf.lock();
      if (!self)
      {
        stepLease.release();
        return;
      }
      const auto strandInv = self->protocolActivity_.tryEnter();
      auto expected = static_cast<std::uint8_t>(SyncCallPhase::kQueued);
      if (!strandInv.has_value() || !callState->phase.compare_exchange_strong(expected, static_cast<std::uint8_t>(SyncCallPhase::kRunning), std::memory_order_acq_rel))
      {
        stepLease.release();
        return;
      }
      try
      {
        callState->resultValue.emplace(workFn(self.get()));
      }
      catch (...)
      {
        callState->failure = std::current_exception();
      }
      callState->phase.store(static_cast<std::uint8_t>(SyncCallPhase::kDone), std::memory_order_release);
      stepLease.release();
    };

    try
    {
      if (onIoThread)
      {
        boost::asio::dispatch(protocolStrand_, std::move(strandStep));
      }
      else
      {
        boost::asio::post(protocolStrand_, std::move(strandStep));
      }
    }
    catch (...)
    {
      return fallbackOnDrop;
    }

    if (!waitForSyncCall(*callState, onIoThread))
    {
      return fallbackOnDrop;
    }
    if (callState->failure != nullptr)
    {
      std::rethrow_exception(callState->failure);
    }
    return callState->resultValue.has_value() ? std::move(*callState->resultValue) : std::move(fallbackOnDrop);
  }

  auto setOutboundMessageSender(OutboundMessageSender sender) -> void
  {
    OutboundMessageSender replaced;
    static_cast<void>(invokeOnProtocolStrandSync<bool>(
      [senderIn = std::move(sender), &replaced](Core *self) mutable -> bool
      {
        replaced = std::move(self->outboundMessageSender_);
        self->outboundMessageSender_ = std::move(senderIn);
        return true;
      },
      /*fallbackOnDrop=*/false));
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
      const ErrorReporter reporter = self != nullptr ? self->snapshotErrorReporter() : ErrorReporter {};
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

      // DEV-2: await pending std::future on the blocking executor without holding a scope frame,
      // so Router::stop() completes the inbound request immediately without blocking on an
      // unfulfilled user future.
      try
      {
        const bool manualRuntime = self->runtime_->isManual();
        boost::asio::post(self->runtime_->blockingExecutor(),
                          [weakSelf, manualRuntime, futureIn = std::move(handlerFuture), requestId, reporter, resp = std::move(responder)]() mutable noexcept -> void
                          {
                            if (manualRuntime)
                            {
                              const auto locked = weakSelf.lock();
                              if (locked == nullptr || locked->scope_.isClosed())
                              {
                                return;
                              }
                            }
                            consumeLegacyFutureIntoResponder(std::move(futureIn), requestId, reporter, std::move(resp));
                          });
      }
      catch (...)
      {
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
    AsyncRequestHandler replaced;
    static_cast<void>(invokeOnProtocolStrandSync<bool>(
      [&method, &handler, &replaced](Core *self) -> bool
      {
        auto &slot = self->requestHandlers_[std::move(method)];
        replaced = std::move(slot);
        slot = std::move(handler);
        return true;
      },
      /*fallbackOnDrop=*/false));
  }

  auto registerNotificationHandler(std::string method, NotificationHandler handler) -> void
  {
    NotificationHandler replaced;
    static_cast<void>(invokeOnProtocolStrandSync<bool>(
      [methodIn = std::move(method), handlerIn = std::move(handler), &replaced](Core *self) mutable -> bool
      {
        auto &slot = self->notificationHandlers_[std::move(methodIn)];
        replaced = std::move(slot);
        slot = std::move(handlerIn);
        return true;
      },
      /*fallbackOnDrop=*/false));
  }

  auto unregisterHandler(const std::string &method) -> bool
  {
    AsyncRequestHandler removedRequest;
    NotificationHandler removedNotification;
    const bool result = invokeOnProtocolStrandSync<bool>(
      [&method, &removedRequest, &removedNotification](Core *self) -> bool
      {
        bool anyRemoved = false;
        if (const auto reqIt = self->requestHandlers_.find(method); reqIt != self->requestHandlers_.end())
        {
          removedRequest = std::move(reqIt->second);
          self->requestHandlers_.erase(reqIt);
          anyRemoved = true;
        }
        if (const auto notifIt = self->notificationHandlers_.find(method); notifIt != self->notificationHandlers_.end())
        {
          removedNotification = std::move(notifIt->second);
          self->notificationHandlers_.erase(notifIt);
          anyRemoved = true;
        }
        return anyRemoved;
      },
      /*fallbackOnDrop=*/false);
    return result;
  }

  static auto makePromiseCompletion(const std::shared_ptr<std::promise<Response>> &promise, const RequestId &requestId, std::string dropMessage)
    -> ::mcp::detail::Completion<Response>
  {
    return ::mcp::detail::Completion<Response>(
      [promise, requestId, dropMsg = std::move(dropMessage)](::mcp::detail::Completion<Response>::Result result) mutable -> void
      {
        if (std::holds_alternative<Response>(result))
        {
          detail::setPromiseValueNoThrow(*promise, std::move(std::get<Response>(result)));
          return;
        }
        const auto &errorInfo = std::get<::mcp::detail::Completion<Response>::Error>(result);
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
      ::mcp::detail::Completion<Response> completion = makePromiseCompletion(responsePromise, request.id, "Router shutdown before request handler completed.");

      if (runtime_->isManual())
      {
        dispatchInbound(context, request, std::move(completion));
        return responseFuture;
      }

      auto ticket = invokeOnProtocolStrandSync<InboundTicket>([&context, &request, comp = std::move(completion)](Core *self) mutable -> InboundTicket
                                                              { return self->admitInboundOnStrand(context, request, std::move(comp)); },
                                                              InboundTicket {});

      if (!ticket.admitted)
      {
        if (ticket.rejectedResponse.has_value() && ticket.rejectedCompletion)
        {
          ticket.rejectedCompletion.complete(std::move(*ticket.rejectedResponse));
        }
        return responseFuture;
      }

      const auto invocation = scope_.tryEnter();
      const auto allCallbackInv = allCallbacksScope_.tryEnter();
      static_cast<void>(allCallbackInv);
      ticket.lease.release();
      if (!invocation.has_value())
      {
        static_cast<void>(ticket.responder.respond(detail::makeInternalErrorResponse(request.id, "Router is shutting down.")));
        return responseFuture;
      }
      try
      {
        ticket.handler(context, request, std::move(ticket.responder));
      }
      catch (...)
      {
        static_cast<void>(ticket.responder.respond(detail::makeInternalErrorResponse(request.id, "Request handler threw an exception.")));
        reportCurrentException(snapshotErrorReporter(), "Router::dispatchRequest(sync handler)");
      }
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

  auto dispatchInbound(const RequestContext &context, const Request &request, ::mcp::detail::Completion<Response> completion) -> void
  {
    const auto sharedComp = std::make_shared<::mcp::detail::Completion<Response>>(std::move(completion));
    const RequestId requestId = request.id;
    enqueueProtocolOp([context, request, sharedComp](Core &self) mutable -> void { self.admitAndScheduleInboundOnStrand(context, request, std::move(*sharedComp)); },
                      [sharedComp, requestId]() mutable noexcept -> void
                      {
                        if (*sharedComp)
                        {
                          static_cast<void>(sharedComp->tryCompleteInline(detail::makeInternalErrorResponse(requestId, "Router shutdown before request handler completed.")));
                        }
                      });
  }

  // NOLINTNEXTLINE(readability-function-cognitive-complexity)
  auto dispatchNotification(const RequestContext &context, const Notification &notification) -> void
  {
    const std::optional<ProgressUpdate> progressUpdate = detail::parseProgressNotification(notification);
    const std::optional<util::cancellation::CancelledNotification> cancelledNotification = util::cancellation::parseCancelledNotification(notification);

    struct NotificationDispatchPlan
    {
      ProgressCallback progressCallback;
      NotificationHandler methodHandler;
      ErrorReporter reporter;
      bool allowed = false;
    };

    auto plan = invokeOnProtocolStrandSync<NotificationDispatchPlan>(
      [&context, &notification, &progressUpdate, &cancelledNotification](Core *self) -> NotificationDispatchPlan
      {
        NotificationDispatchPlan out;
        if (self->inboundStopped_ || self->scope_.isClosed())
        {
          return out;
        }
        out.allowed = true;
        out.reporter = self->errorReporter_;

        if (progressUpdate.has_value())
        {
          const auto idIt = self->requestIdsByProgressToken_.find(progressUpdate->progressToken);
          if (idIt != self->requestIdsByProgressToken_.end())
          {
            const auto reqIt = self->inFlightRequests_.find(idIt->second);
            if (reqIt != self->inFlightRequests_.end())
            {
              const auto &reqState = reqIt->second;
              const bool monotonic = !reqState->lastObservedProgress.has_value() || progressUpdate->progress > *reqState->lastObservedProgress;
              if (monotonic)
              {
                reqState->lastObservedProgress = progressUpdate->progress;
                out.progressCallback = reqState->progressCallback;
              }
            }
          }
        }

        if (cancelledNotification.has_value())
        {
          const std::string sender = detail::senderKey(context);
          const auto senderIt = self->inboundRequestsBySender_.find(sender);
          if (senderIt != self->inboundRequestsBySender_.end())
          {
            const auto reqIt = senderIt->second.find(cancelledNotification->requestId);
            if (reqIt != senderIt->second.end() && reqIt->second.method != "initialize" && !reqIt->second.taskAugmented)
            {
              reqIt->second.cancelled = true;
            }
          }
        }

        if (const auto handlerIt = self->notificationHandlers_.find(notification.method); handlerIt != self->notificationHandlers_.end())
        {
          out.methodHandler = handlerIt->second;
        }
        return out;
      },
      NotificationDispatchPlan {});

    if (!plan.allowed || (!plan.progressCallback && !plan.methodHandler))
    {
      return;
    }

    if (runtime_->isManual())
    {
      if (scope_.isClosed() || runtime_->isShutdown())
      {
        return;
      }
      enqueueResponseCallback(
        [weakSelf = weak_from_this(),
         progressCallback = std::move(plan.progressCallback),
         methodHandler = std::move(plan.methodHandler),
         reporter = std::move(plan.reporter),
         context,
         notification,
         progressUpdate]() mutable noexcept -> void
        {
          const auto self = weakSelf.lock();
          if (!self)
          {
            return;
          }
          const auto invocation = self->scope_.tryEnter();
          if (!invocation.has_value())
          {
            return;
          }
          runNotificationCallbacks(context, notification, progressUpdate, progressCallback, methodHandler, reporter);
        });
      return;
    }

    if (plan.progressCallback && progressUpdate.has_value())
    {
      bool pushed = false;
      {
        const auto admission = scope_.tryEnter();
        if (admission.has_value() && !runtime_->isShutdown())
        {
          std::function<void()> deliver = [weakSelf = weak_from_this(),
                                           progressCallback = std::move(plan.progressCallback),
                                           reporter = plan.reporter,
                                           context,
                                           update = *progressUpdate]() mutable noexcept -> void
          {
            const auto self = weakSelf.lock();
            if (!self)
            {
              return;
            }
            const auto invocation = self->scope_.tryEnter();
            if (!invocation.has_value())
            {
              return;
            }
            try
            {
              progressCallback(context, update);
            }
            catch (...)
            {
              reportCurrentException(reporter, "Router::dispatchNotification(progress)");
            }
          };
          pushed = pushPendingResponseCallback(deliver);
        }
      }
      if (pushed)
      {
        schedulePendingResponseCallbackPump();
      }
    }

    if (plan.methodHandler)
    {
      const auto invocation = scope_.tryEnter();
      const auto allCallbackInv = allCallbacksScope_.tryEnter();
      static_cast<void>(allCallbackInv);
      if (!invocation.has_value())
      {
        return;
      }
      try
      {
        plan.methodHandler(context, notification);
      }
      catch (...)
      {
        reportCurrentException(plan.reporter, "Router::dispatchNotification(handler)");
      }
    }
  }

  auto sendRequestFuture(const RequestContext &context, Request request, OutboundRequestOptions options) -> std::future<Response>
  {
    const auto responsePromise = std::make_shared<std::promise<Response>>();
    std::future<Response> responseFuture = responsePromise->get_future();

    try
    {
      ::mcp::detail::Completion<Response> completion = makePromiseCompletion(responsePromise, request.id, "Router shutdown before response was received.");

      if (runtime_->isManual())
      {
        asyncSendRequest(context, std::move(request), std::move(options), std::move(completion));
        return responseFuture;
      }

      const RequestId requestId = request.id;
      auto ticket = invokeOnProtocolStrandSync<OutboundTicket>(
        [&context, req = std::move(request), opts = std::move(options), comp = std::move(completion)](Core *self) mutable -> OutboundTicket
        { return self->admitOutboundOnStrand(context, std::move(req), std::move(opts), std::move(comp)); },
        OutboundTicket {});

      if (!ticket.admitted)
      {
        return responseFuture;
      }

      const auto invocation = scope_.tryEnter();
      const auto sendInvocation = outboundSendScope_.tryEnter();
      ticket.lease.release();
      if (!invocation.has_value() || !sendInvocation.has_value() || ticket.cancelToken.isCancelled())
      {
        return responseFuture;
      }

      const std::optional<std::string> sendError = detail::invokeSenderSafely(ticket.sender, context, std::move(ticket.outboundMessage));
      if (sendError.has_value() && !ticket.cancelToken.isCancelled())
      {
        static_cast<void>(invokeOnProtocolStrandSync<bool>(
          [&requestId, &sendError](Core *self) -> bool
          {
            self->failUnsentOnStrand(requestId, "Failed to send outbound request.", *sendError, RemoveSeenId::kNo);
            return true;
          },
          /*fallbackOnDrop=*/false));
      }
    }
    catch (...)
    {
      try
      {
        detail::setPromiseValueNoThrow(*responsePromise, detail::makeInternalErrorResponse(request.id, "Failed to send outbound request."));
      }
      catch (...)
      {
        detail::setPromiseCurrentExceptionNoThrow(*responsePromise);
      }
    }

    return responseFuture;
  }

  auto deliverPostStopCallback(const RequestId &requestId, ResponseCallback callback) -> void
  {
    const auto stopReason =
      invokeOnProtocolStrandSync<std::string>([](Core *self) -> std::string { return self->outboundStopReason_; }, std::string("Router stopped before response was received."));
    Response rejected = detail::makeInternalErrorResponse(requestId, stopReason);
    const ErrorReporter reporter = snapshotErrorReporter();
    auto postStopLease = postStopCallbackScope_.tryAcquire();
    if (!postStopLease.has_value())
    {
      try
      {
        callback(std::move(rejected));
      }
      catch (...)
      {
        reportCurrentException(reporter, "Router::sendRequest(callback)");
      }
      return;
    }
    auto leasePtr = std::make_shared<::mcp::detail::AsyncScope::Lease>(std::move(*postStopLease));
    enqueueResponseCallback(
      [leasePtr = std::move(leasePtr), userCallback = std::move(callback), resp = std::move(rejected), reporter]() mutable noexcept -> void
      {
        try
        {
          userCallback(std::move(resp));
        }
        catch (...)
        {
          reportCurrentException(reporter, "Router::sendRequest(callback)");
        }
        leasePtr->release();
      });
  }

  auto sendRequestCallback(const RequestContext &context, Request request, OutboundRequestOptions options, ResponseCallback callback) -> void
  {
    if (!callback)
    {
      asyncSendRequest(context, std::move(request), std::move(options), ::mcp::detail::Completion<Response>([](const ::mcp::detail::Completion<Response>::Result &) -> void {}));
      return;
    }

    const RequestId requestId = request.id;
    auto admissionLease = outboundAdmissionScope_.tryAcquire();
    if (!admissionLease.has_value())
    {
      deliverPostStopCallback(requestId, std::move(callback));
      return;
    }

    const ErrorReporter fallbackReporter = snapshotErrorReporter();
    ::mcp::detail::Completion<Response> completion(
      boost::asio::any_io_executor {},
      [weakSelf = weak_from_this(), requestId, userCallback = std::move(callback), fallbackReporter](::mcp::detail::Completion<Response>::Result result) mutable -> void
      {
        Response delivered = std::holds_alternative<Response>(result)
          ? std::move(std::get<Response>(result))
          : detail::makeInternalErrorResponse(requestId, std::get<::mcp::detail::Completion<Response>::Error>(result).message);
        const auto self = weakSelf.lock();
        if (!self)
        {
          try
          {
            userCallback(std::move(delivered));
          }
          catch (...)
          {
            reportCurrentException(fallbackReporter, "Router::sendRequest(callback)");
          }
          return;
        }
        auto deliver = [weakSelf, userCallback = std::move(userCallback), delivered = std::move(delivered), fallbackReporter]() mutable noexcept -> void
        {
          const auto liveSelf = weakSelf.lock();
          const auto invocation = (liveSelf != nullptr) ? liveSelf->activeCallbacksScope_.tryEnter() : std::optional<::mcp::detail::AsyncScope::Invocation> {};
          static_cast<void>(invocation);
          try
          {
            userCallback(std::move(delivered));
          }
          catch (...)
          {
            reportCurrentException(liveSelf != nullptr ? liveSelf->snapshotErrorReporter(fallbackReporter) : fallbackReporter, "Router::sendRequest(callback)");
          }
        };
        self->enqueueResponseCallback(std::move(deliver));
      });
    asyncSendRequestWithLease(context, std::move(request), std::move(options), std::move(completion), std::move(*admissionLease));
  }

  auto asyncSendRequest(const RequestContext &context, Request request, OutboundRequestOptions options, ::mcp::detail::Completion<Response> completion) -> void
  {
    asyncSendRequestWithLease(context, std::move(request), std::move(options), std::move(completion), ::mcp::detail::AsyncScope::Lease {});
  }

  auto asyncSendRequestWithLease(const RequestContext &context,
                                 Request request,
                                 OutboundRequestOptions options,
                                 ::mcp::detail::Completion<Response> completion,
                                 ::mcp::detail::AsyncScope::Lease admissionLease) -> void
  {
    if (runtime_->isManual())
    {
      const auto sharedComp = std::make_shared<::mcp::detail::Completion<Response>>(std::move(completion));
      const auto sharedLease = std::make_shared<::mcp::detail::AsyncScope::Lease>(std::move(admissionLease));
      const RequestId requestId = request.id;
      enqueueProtocolOp(
        [sharedLease, context, req = std::move(request), opts = std::move(options), sharedComp](Core &self) mutable -> void
        {
          const RequestId reqId = req.id;
          bool ranOnStrand = false;
          {
            const auto strandInv = self.protocolActivity_.tryEnter();
            if (strandInv.has_value())
            {
              self.admitAndScheduleOutboundOnStrand(context, std::move(req), std::move(opts), std::move(*sharedComp));
              ranOnStrand = true;
            }
          }
          if (!ranOnStrand && *sharedComp)
          {
            static_cast<void>(sharedComp->tryCompleteInline(detail::makeInternalErrorResponse(reqId, "Router stopped before response was received.")));
          }
          sharedLease->release();
        },
        [sharedLease, sharedComp, requestId]() mutable noexcept -> void
        {
          if (*sharedComp)
          {
            static_cast<void>(sharedComp->tryCompleteInline(detail::makeInternalErrorResponse(requestId, "Router stopped before response was received.")));
          }
          sharedLease->release();
        });
      return;
    }

    const auto sharedComp = std::make_shared<::mcp::detail::Completion<Response>>(std::move(completion));
    const RequestId requestId = request.id;
    const bool ran = invokeOnProtocolStrandSync<bool>(
      [&context, req = std::move(request), opts = std::move(options), sharedComp](Core *self) mutable -> bool
      {
        self->admitAndScheduleOutboundOnStrand(context, std::move(req), std::move(opts), std::move(*sharedComp));
        return true;
      },
      /*fallbackOnDrop=*/false);
    admissionLease.release();
    if (!ran && *sharedComp)
    {
      const bool deliverInline = runtime_->isShutdown() || runtime::RuntimeIoAccess::isHandlerStopped(*runtime_);
      auto errResp = detail::makeInternalErrorResponse(requestId, "Router stopped before response was received.");
      if (deliverInline)
      {
        static_cast<void>(sharedComp->tryCompleteInline(std::move(errResp)));
      }
      else
      {
        sharedComp->complete(std::move(errResp));
      }
    }
  }

  auto sendNotification(const RequestContext &context, Notification notification) -> void
  {
    const auto invocation = scope_.tryEnter();
    const auto sendInvocation = outboundSendScope_.tryEnter();
    if (!invocation.has_value() || !sendInvocation.has_value())
    {
      return;
    }
    const auto sender = invokeOnProtocolStrandSync<OutboundMessageSender>(
      [](Core *self) -> OutboundMessageSender
      {
        if (self->outboundStopped_ || self->scope_.isClosed())
        {
          return {};
        }
        return self->outboundMessageSender_;
      },
      OutboundMessageSender {});

    if (sender)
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

    struct ResponseAction
    {
      bool matched = false;
      std::optional<RequestContext> lateTaskCancelContext;
      OutboundMessageSender sender;
      ErrorReporter reporter;
    };

    const auto action = invokeOnProtocolStrandSync<ResponseAction>(
      [&responseId, &response](Core *self) -> ResponseAction
      {
        ResponseAction out;
        const auto inFlight = self->popInFlightOnStrand(*responseId, MarkIgnoredResponseId::kNo);
        if (inFlight != nullptr)
        {
          Core::cancelTimerOnStrand(*inFlight);
          static_cast<void>(inFlight->completion.tryComplete(response));
          out.matched = true;
          return out;
        }

        if (self->ignoredResponseIds_.erase(*responseId))
        {
          out.lateTaskCancelContext = self->pendingTaskCancellationByRequestId_.pop(*responseId);
          if (out.lateTaskCancelContext.has_value())
          {
            out.sender = self->outboundMessageSender_;
            out.reporter = self->errorReporter_;
          }
        }
        return out;
      },
      ResponseAction {});

    if (!action.matched && action.lateTaskCancelContext.has_value())
    {
      const std::optional<std::string> taskId = util::cancellation::extractCreateTaskResultTaskId(response);
      if (taskId.has_value())
      {
        const auto invocation = scope_.tryEnter();
        const auto sendInvocation = outboundSendScope_.tryEnter();
        if (invocation.has_value() && sendInvocation.has_value())
        {
          Request cancelRequest = util::cancellation::makeTasksCancelRequest(RequestId {std::string("cancel:") + detail::requestIdToString(*responseId)}, *taskId);
          const auto cancelError = detail::invokeSenderSafely(action.sender, *action.lateTaskCancelContext, Message {std::move(cancelRequest)});
          if (cancelError.has_value())
          {
            reportError(action.reporter, "Router::dispatchResponse", "Failed to send late task cancellation: " + *cancelError);
          }
        }
      }
    }

    return action.matched;
  }

  auto waitScopeOnIoExecutor(::mcp::detail::AsyncScope &targetScope) noexcept -> void
  {
    if (runtime_->isManual())
    {
      if (!runtime_->isShutdown())
      {
        try
        {
          static_cast<void>(runtime_->poll());
        }
        catch (...)
        {
          // noexcept drain.
        }
      }
      return;
    }

    const bool onIoThread = runtime::RuntimeIoAccess::runningInIoThread(*runtime_);
    while (!runtime::RuntimeIoAccess::isIoStopped(*runtime_))
    {
      if (targetScope.join(std::chrono::milliseconds {0}))
      {
        return;
      }
      if (onIoThread && runtime::RuntimeIoAccess::pollIoOneOnCurrentThread(*runtime_))
      {
        continue;
      }
      if (targetScope.join(std::chrono::milliseconds {1}))
      {
        return;
      }
    }
  }

  auto waitScopeOnHandlerExecutor(::mcp::detail::AsyncScope &targetScope) noexcept -> void
  {
    if (runtime_->isManual())
    {
      if (!runtime_->isShutdown())
      {
        try
        {
          static_cast<void>(runtime_->poll());
        }
        catch (...)
        {
          // noexcept drain.
        }
      }
      return;
    }

    const bool onHandlerThread = runtime::RuntimeIoAccess::runningInHandlerThread(*runtime_);
    while (!runtime::RuntimeIoAccess::isHandlerStopped(*runtime_))
    {
      if (targetScope.join(std::chrono::milliseconds {0}))
      {
        return;
      }
      if (onHandlerThread && runtime::RuntimeIoAccess::pollHandlerOneOnCurrentThread(*runtime_))
      {
        continue;
      }
      if (targetScope.join(std::chrono::milliseconds {1}))
      {
        return;
      }
    }
  }

  auto drainPendingResponseCallbacksLoop() noexcept -> void
  {
    while (true)
    {
      PendingResponseCallback *reversed = pendingResponseCallbacks_.exchange(nullptr, std::memory_order_seq_cst);
      if (reversed == nullptr)
      {
        return;
      }
      PendingResponseCallback *fifo = nullptr;
      while (reversed != nullptr)
      {
        PendingResponseCallback *const next = reversed->next;
        reversed->next = fifo;
        fifo = reversed;
        reversed = next;
      }
      while (fifo != nullptr)
      {
        std::unique_ptr<PendingResponseCallback> current(fifo);
        fifo = current->next;
        current->next = nullptr;
        if (current->deliver)
        {
          try
          {
            current->deliver();
          }
          catch (...)
          {
            // deliver() catches and reports user callback exceptions.
          }
        }
        current.reset();
      }
    }
  }

  template<typename Fn>
  auto runSerializedCallback(Fn &&callable) noexcept -> void
  {
    const auto selfPin = weak_from_this().lock();
    if (responseCallbackPumpScope_.isCurrentThreadActive())
    {
      try
      {
        std::forward<Fn>(callable)();
      }
      catch (...)
      {
        // caller catches and reports.
      }
      return;
    }
    while (callbackPumpActive_.exchange(true, std::memory_order_seq_cst))
    {
      responseCallbackPumpScope_.join();
    }
    {
      const auto pumpInvocation = responseCallbackPumpScope_.tryEnter();
      const auto allCallbackInv = allCallbacksScope_.tryEnter();
      static_cast<void>(pumpInvocation);
      static_cast<void>(allCallbackInv);
      try
      {
        std::forward<Fn>(callable)();
      }
      catch (...)
      {
        // caller catches and reports.
      }
    }
    callbackPumpActive_.store(false, std::memory_order_seq_cst);
  }

  auto tryPumpPendingResponseCallbacksNonBlocking() noexcept -> void
  {
    const auto selfPin = weak_from_this().lock();
    if (responseCallbackPumpScope_.isCurrentThreadActive())
    {
      // Outer drainPendingResponseCallbacksLoop() on this thread will drain any
      // newly queued items when the current callback returns (strictly non-re-entrant).
      return;
    }
    while (pendingResponseCallbacks_.load(std::memory_order_seq_cst) != nullptr)
    {
      if (callbackPumpActive_.exchange(true, std::memory_order_seq_cst))
      {
        return;
      }
      {
        const auto pumpInvocation = responseCallbackPumpScope_.tryEnter();
        const auto allCallbackInv = allCallbacksScope_.tryEnter();
        static_cast<void>(pumpInvocation);
        static_cast<void>(allCallbackInv);
        drainPendingResponseCallbacksLoop();
      }
      callbackPumpActive_.store(false, std::memory_order_seq_cst);
    }
  }

  auto pumpPendingResponseCallbacks() noexcept -> void
  {
    const auto selfPin = weak_from_this().lock();
    if (responseCallbackPumpScope_.isCurrentThreadActive())
    {
      return;
    }
    Core *const self = this;
    while (pendingResponseCallbacks_.load(std::memory_order_seq_cst) != nullptr)
    {
      runSerializedCallback([self]() noexcept -> void { self->drainPendingResponseCallbacksLoop(); });
    }
  }

  auto drainPendingResponseCallbacksInline() noexcept -> void
  {
    if (!callbackStrand_.running_in_this_thread() && !responseCallbackPumpScope_.isCurrentThreadActive())
    {
      responseCallbackPumpScope_.join();
    }
    pumpPendingResponseCallbacks();
    if (!callbackStrand_.running_in_this_thread() && !responseCallbackPumpScope_.isCurrentThreadActive())
    {
      responseCallbackPumpScope_.join();
    }
  }

  auto pumpPendingProtocolOpsOnStrand() noexcept -> void
  {
    const auto selfPin = weak_from_this().lock();
    const auto drainInvocation = protocolOpsDrainScope_.tryEnter();
    static_cast<void>(drainInvocation);
    if (runtime_->isManual())
    {
      Core *const self = this;
      runSerializedManualProtocol([self]() noexcept -> void { self->pumpPendingProtocolOpsLoop(); });
      return;
    }
    pumpPendingProtocolOpsLoop();
  }

  auto pumpPendingProtocolOpsLoop() noexcept -> void
  {
    while (true)
    {
      PendingProtocolOp *reversed = pendingProtocolOps_.exchange(nullptr, std::memory_order_acq_rel);
      if (reversed == nullptr)
      {
        return;
      }
      PendingProtocolOp *fifo = nullptr;
      while (reversed != nullptr)
      {
        PendingProtocolOp *const next = reversed->next;
        reversed->next = fifo;
        fifo = reversed;
        reversed = next;
      }
      while (fifo != nullptr)
      {
        std::unique_ptr<PendingProtocolOp> current(fifo);
        fifo = current->next;
        current->next = nullptr;
        if (current->run)
        {
          try
          {
            current->run(*this);
          }
          catch (...)
          {
            // noexcept strand pump.
          }
        }
        else if (current->failOnStop)
        {
          current->failOnStop();
        }
        current.reset();
      }
    }
  }

  auto failPendingProtocolOpsInline() noexcept -> void
  {
    const auto selfPin = weak_from_this().lock();
    const auto drainInvocation = protocolOpsDrainScope_.tryEnter();
    static_cast<void>(drainInvocation);
    while (true)
    {
      PendingProtocolOp *reversed = pendingProtocolOps_.exchange(nullptr, std::memory_order_acq_rel);
      if (reversed == nullptr)
      {
        return;
      }
      PendingProtocolOp *fifo = nullptr;
      while (reversed != nullptr)
      {
        PendingProtocolOp *const next = reversed->next;
        reversed->next = fifo;
        fifo = reversed;
        reversed = next;
      }
      while (fifo != nullptr)
      {
        std::unique_ptr<PendingProtocolOp> current(fifo);
        fifo = current->next;
        current->next = nullptr;
        if (current->failOnStop)
        {
          current->failOnStop();
        }
        current.reset();
      }
    }
  }

  auto drainProtocolOpsOnStop() noexcept -> void
  {
    if (!runtime_->isShutdown() && !runtime::RuntimeIoAccess::isIoStopped(*runtime_))
    {
      return;
    }
    const bool canJoinProtocolOps = !protocolOpsDrainScope_.isCurrentThreadActive();
    if (canJoinProtocolOps)
    {
      protocolOpsDrainScope_.join();
    }
    failPendingProtocolOpsInline();
    if (canJoinProtocolOps)
    {
      protocolOpsDrainScope_.join();
    }
  }

  auto enqueueProtocolOp(std::function<void(Core &)> run, std::function<void()> failOnStop) noexcept -> void
  {
    if (runtime_->isShutdown() || runtime::RuntimeIoAccess::isIoStopped(*runtime_))
    {
      if (failOnStop)
      {
        failOnStop();
      }
      return;
    }
    try
    {
      auto node = std::make_unique<PendingProtocolOp>();
      node->run = std::move(run);
      node->failOnStop = std::move(failOnStop);
      PendingProtocolOp *const raw = node.release();
      PendingProtocolOp *head = pendingProtocolOps_.load(std::memory_order_relaxed);
      raw->next = head;
      while (!pendingProtocolOps_.compare_exchange_weak(head, raw, std::memory_order_acq_rel, std::memory_order_relaxed))
      {
        raw->next = head;
      }
    }
    catch (...)
    {
      if (failOnStop)
      {
        failOnStop();
      }
      return;
    }

    if (runtime_->isShutdown() || runtime::RuntimeIoAccess::isIoStopped(*runtime_))
    {
      failPendingProtocolOpsInline();
      return;
    }

    try
    {
      boost::asio::post(protocolStrand_,
                        [weakSelf = weak_from_this()]() mutable noexcept -> void
                        {
                          if (const auto self = weakSelf.lock())
                          {
                            self->pumpPendingProtocolOpsOnStrand();
                          }
                        });
    }
    catch (...)
    {
      failPendingProtocolOpsInline();
    }
  }

  auto pushPendingResponseCallback(std::function<void()> &deliver) noexcept -> bool
  {
    try
    {
      auto node = std::make_unique<PendingResponseCallback>();
      node->deliver = std::move(deliver);
      PendingResponseCallback *const raw = node.release();
      PendingResponseCallback *head = pendingResponseCallbacks_.load(std::memory_order_seq_cst);
      raw->next = head;
      while (!pendingResponseCallbacks_.compare_exchange_weak(head, raw, std::memory_order_seq_cst, std::memory_order_seq_cst))
      {
        raw->next = head;
      }
      return true;
    }
    catch (...)
    {
      return false;
    }
  }

  auto schedulePendingResponseCallbackPump() noexcept -> void
  {
    if (runtime_->isShutdown() || runtime::RuntimeIoAccess::isHandlerStopped(*runtime_))
    {
      tryPumpPendingResponseCallbacksNonBlocking();
      return;
    }

    try
    {
      boost::asio::post(callbackStrand_,
                        [weakSelf = weak_from_this()]() mutable noexcept -> void
                        {
                          if (const auto self = weakSelf.lock())
                          {
                            self->pumpPendingResponseCallbacks();
                          }
                        });
    }
    catch (...)
    {
      tryPumpPendingResponseCallbacksNonBlocking();
    }
  }

  auto enqueueResponseCallback(std::function<void()> deliver) noexcept -> void
  {
    if (!pushPendingResponseCallback(deliver))
    {
      if (deliver)
      {
        try
        {
          deliver();
        }
        catch (...)
        {
          // noexcept fallback.
        }
      }
      return;
    }
    schedulePendingResponseCallbackPump();
  }

  auto drainCallbackStrandManual() noexcept -> void
  {
    while (!runtime_->isShutdown())
    {
      std::size_t ran = 0U;
      try
      {
        ran = runtime_->poll();
      }
      catch (...)
      {
        // noexcept drain.
      }
      if (responseCallbackPumpScope_.isCurrentThreadActive())
      {
        break;
      }
      responseCallbackPumpScope_.join();
      const bool idle = ran == 0U && !callbackPumpActive_.load(std::memory_order_seq_cst) && pendingResponseCallbacks_.load(std::memory_order_seq_cst) == nullptr;
      if (idle)
      {
        break;
      }
    }
    if (runtime_->isShutdown() || runtime::RuntimeIoAccess::isHandlerStopped(*runtime_))
    {
      drainPendingResponseCallbacksInline();
    }
  }

  auto drainCallbackStrand() noexcept -> void
  {
    if (runtime_->isManual())
    {
      drainCallbackStrandManual();
      return;
    }
    if (callbackStrand_.running_in_this_thread() || responseCallbackPumpScope_.isCurrentThreadActive())
    {
      return;
    }
    if (runtime_->isShutdown() || runtime::RuntimeIoAccess::isHandlerStopped(*runtime_))
    {
      drainPendingResponseCallbacksInline();
      return;
    }
    auto barrierLease = callbackBarrierScope_.tryAcquire();
    if (!barrierLease.has_value())
    {
      return;
    }
    try
    {
      boost::asio::post(callbackStrand_, [lease = std::move(*barrierLease)]() mutable noexcept -> void { lease.release(); });
    }
    catch (...)
    {
      return;
    }
    waitScopeOnHandlerExecutor(callbackBarrierScope_);
    if (!responseCallbackPumpScope_.isCurrentThreadActive())
    {
      responseCallbackPumpScope_.join();
    }
    if (runtime_->isShutdown() || runtime::RuntimeIoAccess::isHandlerStopped(*runtime_))
    {
      drainPendingResponseCallbacksInline();
    }
  }

  auto drainCallbacksOnStop(bool holdingProtocolGate) noexcept -> void
  {
    if (holdingProtocolGate)
    {
      activeCallbacksScope_.close();
      return;
    }
    const bool insideAnyCallback = allCallbacksScope_.isCurrentThreadActive();
    if (insideAnyCallback)
    {
      activeCallbacksScope_.close();
      allCallbacksScope_.join();
      return;
    }
    waitScopeOnHandlerExecutor(handlerQueuedScope_);
    drainCallbackStrand();
    activeCallbacksScope_.close();
    scope_.join();
    activeCallbacksScope_.join();
    allCallbacksScope_.join();
  }

  auto stop(std::string_view reason) noexcept -> void
  {
    const std::string effectiveStopReason = reason.empty() ? std::string("Router stopped before response was received.") : std::string(reason);
    try
    {
      static_cast<void>(invokeOnProtocolStrandSync<bool>(
        [&effectiveStopReason](Core *self) -> bool
        {
          if (!self->outboundStopped_)
          {
            self->outboundStopReason_ = effectiveStopReason;
          }
          return true;
        },
        /*fallbackOnDrop=*/false));
    }
    catch (...)
    {
      // stop() is noexcept.
    }

    scope_.close();
    outboundAdmissionScope_.close();
    if (!isCurrentThreadHoldingProtocolGate())
    {
      waitScopeOnIoExecutor(outboundAdmissionScope_);
    }

    try
    {
      stopOutboundAndDrain(effectiveStopReason, MarkInboundStopped::kYes);
    }
    catch (...)
    {
      // stop() is noexcept.
    }

    drainProtocolOpsOnStop();
    const bool holdingProtocolGate = isCurrentThreadHoldingProtocolGate();
    drainCallbacksOnStop(holdingProtocolGate);

    try
    {
      const std::string inboundStopReason("Router shutdown before request handler completed.");
      const bool ranSweepInbound = invokeOnProtocolStrandSync<bool>(
        [&inboundStopReason](Core *self) -> bool
        {
          static_cast<void>(self->sweepInboundOnStrand(inboundStopReason));
          return true;
        },
        /*fallbackOnDrop=*/false);

      if (!ranSweepInbound && (runtime_->isShutdown() || runtime::RuntimeIoAccess::isIoStopped(*runtime_)) && !protocolStrand_.running_in_this_thread())
      {
        if (postShutdownOutboundClaimed_.load(std::memory_order_acquire) && !postShutdownOutboundActive_.isCurrentThreadActive())
        {
          postShutdownOutboundGate_.join();
        }
        if (!postShutdownInboundClaimed_.exchange(true, std::memory_order_acq_rel))
        {
          const auto activeInbound = postShutdownInboundActive_.tryEnter();
          static_cast<void>(activeInbound);
          protocolActivity_.close();
          protocolActivity_.join();
          static_cast<void>(sweepInboundOnStrand(inboundStopReason));
          postShutdownInboundPendingLease_.reset();
        }
        else if (!postShutdownInboundActive_.isCurrentThreadActive())
        {
          postShutdownInboundGate_.join();
        }
      }

      if (runtime_->isManual() && !runtime_->isShutdown())
      {
        static_cast<void>(runtime_->poll());
      }
    }
    catch (...)
    {
      // stop() is noexcept.
    }
    drainProtocolOpsOnStop();
    if (!holdingProtocolGate && !allCallbacksScope_.isCurrentThreadActive() && (runtime_->isShutdown() || runtime::RuntimeIoAccess::isHandlerStopped(*runtime_)))
    {
      drainPendingResponseCallbacksInline();
    }
  }

  auto destroy() noexcept -> void
  {
    stop("Router destroyed before response was received.");
    postStopCallbackScope_.close();
    handlerQueuedScope_.close();
    const bool holdingProtocolGate = isCurrentThreadHoldingProtocolGate();
    if (!holdingProtocolGate && !allCallbacksScope_.isCurrentThreadActive())
    {
      if (!callbackStrand_.running_in_this_thread() && !responseCallbackPumpScope_.isCurrentThreadActive())
      {
        waitScopeOnHandlerExecutor(postStopCallbackScope_);
      }
      waitScopeOnHandlerExecutor(handlerQueuedScope_);
      drainCallbackStrand();
    }
    callbackBarrierScope_.close();
    std::unordered_map<std::string, AsyncRequestHandler> releasedRequestHandlers;
    std::unordered_map<std::string, NotificationHandler> releasedNotificationHandlers;
    OutboundMessageSender releasedSender;
    std::shared_ptr<StoppedOutboundBatch> releasedStoppedBatch;

    try
    {
      const bool ranOnStrand = invokeOnProtocolStrandSync<bool>(
        [&releasedRequestHandlers, &releasedNotificationHandlers, &releasedSender, &releasedStoppedBatch](Core *self) -> bool
        {
          releasedRequestHandlers = std::move(self->requestHandlers_);
          releasedNotificationHandlers = std::move(self->notificationHandlers_);
          releasedSender = std::move(self->outboundMessageSender_);
          releasedStoppedBatch = std::move(self->stoppedOutboundBatch_);
          return true;
        },
        /*fallbackOnDrop=*/false);

      if (!ranOnStrand && (runtime_->isShutdown() || runtime::RuntimeIoAccess::isIoStopped(*runtime_)) && !protocolStrand_.running_in_this_thread())
      {
        protocolActivity_.close();
        protocolActivity_.join();
        releasedRequestHandlers = std::move(requestHandlers_);
        releasedNotificationHandlers = std::move(notificationHandlers_);
        releasedSender = std::move(outboundMessageSender_);
        releasedStoppedBatch = std::move(stoppedOutboundBatch_);
      }
    }
    catch (...)
    {
      // ~Router() is noexcept.
    }
  }

  auto stopOutboundRequests(std::string_view reason) -> void
  {
    stopOutboundAndDrain(reason, MarkInboundStopped::kNo);
    if (!isCurrentThreadHoldingProtocolGate() && !allCallbacksScope_.isCurrentThreadActive() && (runtime_->isShutdown() || runtime::RuntimeIoAccess::isHandlerStopped(*runtime_))
        && !callbackStrand_.running_in_this_thread() && !responseCallbackPumpScope_.isCurrentThreadActive())
    {
      drainPendingResponseCallbacksInline();
    }
  }

  auto abortInFlightRequest(const RequestId &requestId, std::string_view reason) -> bool
  {
    const std::string reasonStr(reason);
    return invokeOnProtocolStrandSync<bool>(
      [&requestId, &reasonStr](Core *self) -> bool
      {
        const auto inFlight = self->popInFlightOnStrand(requestId, MarkIgnoredResponseId::kNo);
        if (inFlight == nullptr)
        {
          return false;
        }
        inFlight->cancelSource.cancel();
        Core::cancelTimerOnStrand(*inFlight);
        static_cast<void>(inFlight->completion.tryComplete(detail::makeInternalErrorResponse(requestId, reasonStr)));
        return true;
      },
      /*fallbackOnDrop=*/false);
  }

  auto abortAllInFlightRequests(std::string_view reason) -> std::size_t
  {
    const std::string reasonStr(reason);
    return invokeOnProtocolStrandSync<std::size_t>(
      [&reasonStr](Core *self) -> std::size_t
      {
        std::vector<std::shared_ptr<InFlightRequestState>> aborted;
        aborted.reserve(self->inFlightRequests_.size());
        for (auto &entry : self->inFlightRequests_)
        {
          aborted.push_back(std::move(entry.second));
        }
        self->inFlightRequests_.clear();
        self->requestIdsByProgressToken_.clear();

        for (const auto &reqState : aborted)
        {
          reqState->cancelSource.cancel();
          Core::cancelTimerOnStrand(*reqState);
          static_cast<void>(reqState->completion.tryComplete(detail::makeInternalErrorResponse(reqState->request.id, reasonStr)));
        }
        return aborted.size();
      },
      /*fallbackOnDrop=*/0U);
  }

  auto abortAllInboundRequests(std::string_view reason) -> std::size_t
  {
    const std::string effectiveReason = reason.empty() ? std::string("Router stopped before request handler completed.") : std::string(reason);
    return invokeOnProtocolStrandSync<std::size_t>([&effectiveReason](Core *self) -> std::size_t { return self->sweepInboundOnStrand(effectiveReason); },
                                                   /*fallbackOnDrop=*/0U);
  }

  auto waitForActiveCallbacks() noexcept -> void
  {
    if (isCurrentThreadHoldingProtocolGate())
    {
      return;
    }
    if (allCallbacksScope_.isCurrentThreadActive())
    {
      allCallbacksScope_.join();
      return;
    }
    if (runtime_->isShutdown() || runtime::RuntimeIoAccess::isHandlerStopped(*runtime_))
    {
      drainPendingResponseCallbacksInline();
    }
    waitScopeOnHandlerExecutor(handlerQueuedScope_);
    scope_.join();
    drainCallbackStrand();
    activeCallbacksScope_.join();
    scope_.join();
    allCallbacksScope_.join();
    if (runtime_->isShutdown() || runtime::RuntimeIoAccess::isHandlerStopped(*runtime_))
    {
      drainPendingResponseCallbacksInline();
    }
  }
  auto emitProgress(const RequestContext &context, const RequestId &progressToken, double progress, std::optional<double> total, std::optional<std::string> message) -> bool
  {
    struct ProgressDecision
    {
      bool allowed = false;
      OutboundMessageSender sender;
    };

    const auto decision = invokeOnProtocolStrandSync<ProgressDecision>(
      [&context, &progressToken, progress](Core *self) -> ProgressDecision
      {
        ProgressDecision out;
        if (self->inboundStopped_ || self->outboundStopped_ || self->scope_.isClosed())
        {
          return out;
        }
        const std::string senderKeyStr = detail::senderKey(context);
        const auto senderTokensIt = self->inboundRequestIdsByProgressTokenBySender_.find(senderKeyStr);
        if (senderTokensIt == self->inboundRequestIdsByProgressTokenBySender_.end())
        {
          return out;
        }
        const auto reqByTokenIt = senderTokensIt->second.find(progressToken);
        if (reqByTokenIt == senderTokensIt->second.end())
        {
          return out;
        }
        const auto senderReqsIt = self->inboundRequestsBySender_.find(senderKeyStr);
        if (senderReqsIt == self->inboundRequestsBySender_.end())
        {
          return out;
        }
        const auto reqIt = senderReqsIt->second.find(reqByTokenIt->second);
        if (reqIt == senderReqsIt->second.end() || reqIt->second.cancelled)
        {
          return out;
        }
        const auto slot = reqIt->second.slot.lock();
        if (slot == nullptr || !static_cast<bool>(slot->completion))
        {
          self->eraseInboundProgressTokenOnStrand(senderKeyStr, progressToken);
          senderReqsIt->second.erase(reqIt);
          if (senderReqsIt->second.empty())
          {
            self->inboundRequestsBySender_.erase(senderReqsIt);
          }
          return out;
        }
        if (reqIt->second.lastEmittedProgress.has_value() && progress <= *reqIt->second.lastEmittedProgress)
        {
          return out;
        }
        reqIt->second.lastEmittedProgress = progress;
        out.allowed = true;
        out.sender = self->outboundMessageSender_;
        return out;
      },
      ProgressDecision {});

    if (!decision.allowed)
    {
      return false;
    }

    const auto invocation = scope_.tryEnter();
    const auto sendInvocation = outboundSendScope_.tryEnter();
    if (!invocation.has_value() || !sendInvocation.has_value())
    {
      return false;
    }

    Notification progressNotification = util::progress::makeProgressNotification(progressToken, progress, total, std::move(message));
    const auto sendError = detail::invokeSenderSafely(decision.sender, context, Message {std::move(progressNotification)});
    return !sendError.has_value();
  }

private:
  enum class RemoveSeenId : std::uint8_t
  {
    kNo,
    kYes,
  };

  enum class MarkInboundStopped : std::uint8_t
  {
    kNo,
    kYes,
  };

  struct OutboundTicket
  {
    bool admitted = false;
    ::mcp::detail::AsyncScope::Lease lease;
    OutboundMessageSender sender;
    Message outboundMessage {Notification {}};
    ::mcp::detail::CancelToken cancelToken;
  };

  struct InboundTicket
  {
    bool admitted = false;
    ::mcp::detail::AsyncScope::Lease lease;
    AsyncRequestHandler handler;
    Responder responder;
    std::optional<Response> rejectedResponse;
    ::mcp::detail::Completion<Response> rejectedCompletion;
  };

  struct InFlightRequestState
  {
    RequestContext context;
    Request request;
    bool cancelOnTimeout = true;
    ProgressCallback progressCallback;
    std::optional<RequestId> progressToken;
    bool taskAugmented = false;
    std::optional<std::string> taskId;
    std::optional<double> lastObservedProgress;
    ::mcp::detail::CancelSource cancelSource;
    std::shared_ptr<boost::asio::steady_timer> timeoutTimer;
    ::mcp::detail::Completion<Response> completion;
  };

  struct InboundSlot
  {
    explicit InboundSlot(::mcp::detail::Completion<Response> completionIn) noexcept
      : completion(std::move(completionIn))
    {
    }

    ::mcp::detail::Completion<Response> completion;
  };

  struct StoppedOutboundBatch
  {
    std::string reason;
    std::vector<std::pair<RequestId, ::mcp::detail::Completion<Response>>> entries;
    ::mcp::detail::AsyncScope completionScope;
  };

  struct InboundRequestState
  {
    std::string method;
    bool taskAugmented = false;
    std::optional<RequestId> progressToken;
    std::optional<double> lastEmittedProgress;
    bool cancelled = false;
    std::weak_ptr<InboundSlot> slot;
  };

  using RequestMap = std::unordered_map<RequestId, std::shared_ptr<InFlightRequestState>, detail::RequestIdHash, detail::RequestIdEqual>;
  using ProgressTokenMap = std::unordered_map<RequestId, RequestId, detail::RequestIdHash, detail::RequestIdEqual>;
  using PendingTaskCancellationMap = detail::BoundedRequestIdMap<RequestContext>;
  using InboundRequestMap = std::unordered_map<RequestId, InboundRequestState, detail::RequestIdHash, detail::RequestIdEqual>;
  static auto runNotificationCallbacks(const RequestContext &context,
                                       const Notification &notification,
                                       const std::optional<ProgressUpdate> &progressUpdate,
                                       const ProgressCallback &progressCallback,
                                       const NotificationHandler &methodHandler,
                                       const ErrorReporter &reporter) noexcept -> void
  {
    if (progressCallback && progressUpdate.has_value())
    {
      try
      {
        progressCallback(context, *progressUpdate);
      }
      catch (...)
      {
        reportCurrentException(reporter, "Router::dispatchNotification(progress)");
      }
    }
    if (methodHandler)
    {
      try
      {
        methodHandler(context, notification);
      }
      catch (...)
      {
        reportCurrentException(reporter, "Router::dispatchNotification(handler)");
      }
    }
  }

  auto snapshotErrorReporter(const ErrorReporter &fallback = {}) const -> ErrorReporter { return errorReporter_ ? errorReporter_ : fallback; }

  static auto cancelTimerOnStrand(InFlightRequestState &state) noexcept -> void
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

  auto rememberPendingTaskCancellationOnStrand(const RequestId &requestId, const RequestContext &context) -> void
  {
    pendingTaskCancellationByRequestId_.insert(requestId, context);
  }

  auto admitOutboundOnStrand(const RequestContext &context, Request request, OutboundRequestOptions options, ::mcp::detail::Completion<Response> completion) -> OutboundTicket
  {
    OutboundTicket ticket;

    if (outboundStopped_ || scope_.isClosed())
    {
      completion.complete(detail::makeInternalErrorResponse(request.id, outboundStopReason_));
      return ticket;
    }

    if (inFlightRequests_.size() >= maxConcurrentInFlightRequests_)
    {
      completion.complete(Response {
        makeErrorResponse(makeInvalidRequestError(std::nullopt, "Exceeded configured max concurrent in-flight outbound requests."), request.id),
      });
      return ticket;
    }

    const bool stateless = detail::isStatelessRequestContext(context);
    if (stateless)
    {
      if (inFlightRequests_.find(request.id) != inFlightRequests_.end())
      {
        completion.complete(Response {
          makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate outbound request id for an in-flight request."), request.id),
        });
        return ticket;
      }
    }
    else if (seenOutboundRequestIds_.contains(request.id))
    {
      completion.complete(Response {
        makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate outbound request id within session."), request.id),
      });
      return ticket;
    }

    const std::optional<RequestId> progressToken = util::progress::extractProgressToken(request);
    if (progressToken.has_value() && requestIdsByProgressToken_.find(*progressToken) != requestIdsByProgressToken_.end())
    {
      completion.complete(Response {
        makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate progress token for active outbound request."), request.id),
      });
      return ticket;
    }

    auto lease = handlerQueuedScope_.tryAcquire();
    if (!lease.has_value())
    {
      completion.complete(detail::makeInternalErrorResponse(request.id, outboundStopReason_));
      return ticket;
    }

    const auto state = std::make_shared<InFlightRequestState>();
    state->context = context;
    state->request = std::move(request);
    state->cancelOnTimeout = options.cancelOnTimeout;
    state->progressCallback = std::move(options.onProgress);
    state->progressToken = progressToken;
    state->taskAugmented = util::cancellation::isTaskAugmentedRequest(state->request);
    state->completion = std::move(completion);

    const bool insertedSeenId = !stateless && seenOutboundRequestIds_.insert(state->request.id);
    inFlightRequests_[state->request.id] = state;
    if (state->progressToken.has_value())
    {
      requestIdsByProgressToken_[*state->progressToken] = state->request.id;
    }

    if (options.timeout.count() > 0 && !armOutboundTimeoutOnStrand(state, options.timeout, insertedSeenId ? RemoveSeenId::kYes : RemoveSeenId::kNo))
    {
      return ticket;
    }
    ticket.admitted = true;
    ticket.lease = std::move(*lease);
    ticket.sender = outboundMessageSender_;
    ticket.outboundMessage = Message {state->request};
    ticket.cancelToken = state->cancelSource.token();
    return ticket;
  }

  auto armOutboundTimeoutOnStrand(const std::shared_ptr<InFlightRequestState> &state, std::chrono::milliseconds timeout, RemoveSeenId removeSeenId) -> bool
  {
    try
    {
      const auto timer = std::make_shared<boost::asio::steady_timer>(protocolStrand_);
      timer->expires_after(timeout);
      state->timeoutTimer = timer;
      const RequestId requestId = state->request.id;
      timer->async_wait(
        [weakSelf = weak_from_this(), requestId](const boost::system::error_code &errorCode) -> void
        {
          if (errorCode)
          {
            return;
          }
          if (const auto self = weakSelf.lock())
          {
            self->withProtocolStateOnStrand([&self, &requestId]() -> void { self->handleTimeoutOnStrand(requestId); });
          }
        });
      return true;
    }
    catch (const std::exception &ex)
    {
      failUnsentOnStrand(state->request.id, "Failed to arm outbound request timeout.", std::string(ex.what()), removeSeenId);
      return false;
    }
  }

  auto admitAndScheduleOutboundOnStrand(const RequestContext &context, Request request, OutboundRequestOptions options, ::mcp::detail::Completion<Response> completion) -> void
  {
    const RequestId requestId = request.id;
    OutboundTicket ticket = admitOutboundOnStrand(context, std::move(request), std::move(options), std::move(completion));
    if (!ticket.admitted)
    {
      return;
    }

    try
    {
      boost::asio::post(runtime_->handlerExecutor(),
                        [self = shared_from_this(),
                         sendLease = std::move(ticket.lease),
                         sender = std::move(ticket.sender),
                         sendContext = context,
                         msg = std::move(ticket.outboundMessage),
                         requestId,
                         cancelToken = ticket.cancelToken]() mutable -> void
                        {
                          const auto invocation = self->scope_.tryEnter();
                          const auto sendInvocation = self->outboundSendScope_.tryEnter();
                          sendLease.release();
                          if (!invocation.has_value() || !sendInvocation.has_value() || cancelToken.isCancelled())
                          {
                            return;
                          }
                          const std::optional<std::string> sendError = detail::invokeSenderSafely(sender, sendContext, std::move(msg));
                          if (sendError.has_value() && !cancelToken.isCancelled())
                          {
                            boost::asio::post(self->protocolStrand_,
                                              [weakSelf = self->weak_from_this(), requestId, sendErr = *sendError]() mutable -> void
                                              {
                                                if (const auto core = weakSelf.lock())
                                                {
                                                  core->withProtocolStateOnStrand(
                                                    [&core, &requestId, &sendErr]() -> void
                                                    { core->failUnsentOnStrand(requestId, "Failed to send outbound request.", std::move(sendErr), RemoveSeenId::kNo); });
                                                }
                                              });
                          }
                        });
    }
    catch (const std::exception &ex)
    {
      failUnsentOnStrand(requestId, "Failed to send outbound request.", std::string(ex.what()), RemoveSeenId::kNo);
    }
    catch (...)
    {
      failUnsentOnStrand(requestId, "Failed to send outbound request.", std::string("unknown exception"), RemoveSeenId::kNo);
    }
  }

  auto failUnsentOnStrand(const RequestId &requestId, std::string message, const std::optional<std::string> &data, RemoveSeenId removeSeenId) -> void
  {
    const auto failed = popInFlightOnStrand(requestId, MarkIgnoredResponseId::kNo);
    if (removeSeenId == RemoveSeenId::kYes)
    {
      seenOutboundRequestIds_.erase(requestId);
    }
    if (failed == nullptr)
    {
      return;
    }
    failed->cancelSource.cancel();
    cancelTimerOnStrand(*failed);
    static_cast<void>(failed->completion.tryComplete(detail::makeInternalErrorResponse(requestId, std::move(message), data)));
  }

  auto popInFlightOnStrand(const RequestId &requestId, MarkIgnoredResponseId markIgnored) -> std::shared_ptr<InFlightRequestState>
  {
    const auto it = inFlightRequests_.find(requestId);
    if (it == inFlightRequests_.end())
    {
      return nullptr;
    }
    std::shared_ptr<InFlightRequestState> state = std::move(it->second);
    inFlightRequests_.erase(it);
    if (markIgnored == MarkIgnoredResponseId::kYes)
    {
      ignoredResponseIds_.insert(requestId);
    }
    if (state->progressToken.has_value())
    {
      requestIdsByProgressToken_.erase(*state->progressToken);
    }
    return state;
  }

  auto handleTimeoutOnStrand(const RequestId &requestId) -> void
  {
    const auto timedOut = popInFlightOnStrand(requestId, MarkIgnoredResponseId::kYes);
    if (timedOut == nullptr)
    {
      return;
    }

    timedOut->cancelSource.cancel();
    timedOut->timeoutTimer.reset();

    if (timedOut->cancelOnTimeout && timedOut->request.method != "initialize" && timedOut->taskAugmented && !timedOut->taskId.has_value())
    {
      rememberPendingTaskCancellationOnStrand(requestId, timedOut->context);
    }

    static_cast<void>(timedOut->completion.tryComplete(detail::makeInternalErrorResponse(requestId, "Request timed out.")));

    if (!timedOut->cancelOnTimeout || timedOut->request.method == "initialize")
    {
      return;
    }

    const OutboundMessageSender sender = outboundMessageSender_;
    const ErrorReporter reporter = errorReporter_;
    if (scope_.isClosed())
    {
      return;
    }
    auto cancelLease = handlerQueuedScope_.tryAcquire();
    if (!cancelLease.has_value())
    {
      return;
    }

    std::optional<Message> cancelMessage;
    const char *errorPrefix = "Failed to send cancellation notification: ";
    if (timedOut->taskAugmented)
    {
      if (!timedOut->taskId.has_value())
      {
        return;
      }
      errorPrefix = "Failed to send task cancellation: ";
      cancelMessage.emplace(util::cancellation::makeTasksCancelRequest(RequestId {std::string("cancel:") + detail::requestIdToString(requestId)}, *timedOut->taskId));
    }
    else
    {
      cancelMessage.emplace(util::cancellation::makeCancelledNotification(requestId, std::string("Request timed out.")));
    }

    boost::asio::post(
      runtime_->handlerExecutor(),
      [self = shared_from_this(), lease = std::move(*cancelLease), sender, reporter, sendContext = timedOut->context, msg = std::move(*cancelMessage), errorPrefix]() mutable
        -> void
      {
        const auto invocation = self->scope_.tryEnter();
        const auto sendInvocation = self->outboundSendScope_.tryEnter();
        lease.release();
        if (!invocation.has_value() || !sendInvocation.has_value())
        {
          return;
        }
        const auto cancelError = detail::invokeSenderSafely(sender, sendContext, std::move(msg));
        if (cancelError.has_value())
        {
          reportError(reporter, "Router::handleRequestTimeout", std::string(errorPrefix) + *cancelError);
        }
      });
  }

  auto admitInboundOnStrand(const RequestContext &context, const Request &request, ::mcp::detail::Completion<Response> completion) -> InboundTicket
  {
    InboundTicket ticket;
    const std::string sender = detail::senderKey(context);

    if (!detail::isStatelessRequestContext(context) && !seenRequestIdsBySender_.insert(sender, request.id))
    {
      ticket.rejectedResponse = Response {
        makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate request id for sender within session."), request.id),
      };
      ticket.rejectedCompletion = std::move(completion);
      return ticket;
    }

    const auto handlerIt = requestHandlers_.find(request.method);
    if (handlerIt == requestHandlers_.end() || !handlerIt->second)
    {
      ticket.rejectedResponse = Response {makeErrorResponse(makeMethodNotFoundError(), request.id)};
      ticket.rejectedCompletion = std::move(completion);
      return ticket;
    }
    AsyncRequestHandler handler = handlerIt->second;

    if (inboundStopped_ || scope_.isClosed())
    {
      ticket.rejectedResponse = detail::makeInternalErrorResponse(request.id, "Router is shutting down.");
      ticket.rejectedCompletion = std::move(completion);
      return ticket;
    }
    pruneCompletedInboundOnStrand();

    std::size_t activeInbound = 0;
    for (const auto &entry : inboundRequestsBySender_)
    {
      activeInbound += entry.second.size();
    }
    if (activeInbound >= maxConcurrentInFlightRequests_)
    {
      ticket.rejectedResponse = Response {
        makeErrorResponse(makeInvalidRequestError(std::nullopt, "Exceeded configured max concurrent in-flight inbound requests."), request.id),
      };
      ticket.rejectedCompletion = std::move(completion);
      return ticket;
    }

    auto &senderRequests = inboundRequestsBySender_[sender];
    if (senderRequests.find(request.id) != senderRequests.end())
    {
      ticket.rejectedResponse = Response {
        makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate request id for an in-flight request of this sender."), request.id),
      };
      ticket.rejectedCompletion = std::move(completion);
      return ticket;
    }

    const std::optional<RequestId> progressToken = util::progress::extractProgressToken(request);
    if (progressToken.has_value())
    {
      auto &tokensMap = inboundRequestIdsByProgressTokenBySender_[sender];
      if (tokensMap.find(*progressToken) != tokensMap.end())
      {
        if (senderRequests.empty())
        {
          inboundRequestsBySender_.erase(sender);
        }
        ticket.rejectedResponse = Response {
          makeErrorResponse(makeInvalidRequestError(std::nullopt, "Duplicate progress token for active inbound request."), request.id),
        };
        ticket.rejectedCompletion = std::move(completion);
        return ticket;
      }
    }

    auto lease = handlerQueuedScope_.tryAcquire();
    if (!lease.has_value())
    {
      if (senderRequests.empty())
      {
        inboundRequestsBySender_.erase(sender);
      }
      ticket.rejectedResponse = detail::makeInternalErrorResponse(request.id, "Router is shutting down.");
      ticket.rejectedCompletion = std::move(completion);
      return ticket;
    }

    const auto slot = std::make_shared<InboundSlot>(std::move(completion));
    const RequestId requestId = request.id;
    Responder responder = makeInboundResponderOnStrand(slot, sender, requestId);

    try
    {
      if (progressToken.has_value())
      {
        inboundRequestIdsByProgressTokenBySender_[sender][*progressToken] = requestId;
      }
      InboundRequestState reqState;
      reqState.method = request.method;
      reqState.taskAugmented = util::cancellation::isTaskAugmentedRequest(request);
      reqState.progressToken = progressToken;
      reqState.slot = slot;
      senderRequests.emplace(requestId, std::move(reqState));
    }
    catch (...)
    {
      if (progressToken.has_value())
      {
        eraseInboundProgressTokenOnStrand(sender, *progressToken);
      }
      if (senderRequests.empty())
      {
        inboundRequestsBySender_.erase(sender);
      }
      throw;
    }

    ticket.admitted = true;
    ticket.lease = std::move(*lease);
    ticket.handler = std::move(handler);
    ticket.responder = std::move(responder);
    return ticket;
  }

  auto makeInboundResponderOnStrand(const std::shared_ptr<InboundSlot> &slot, const std::string &sender, const RequestId &requestId) -> Responder
  {
    return {
      requestId,
      [self = shared_from_this(), slot, sender, requestId](Response response) -> void
      {
        if (self->runtime_->isManual())
        {
          try
          {
            boost::asio::post(self->protocolStrand_,
                              [weakSelf = self->weak_from_this(), slot, sender, requestId, resp = std::move(response)]() mutable -> void
                              {
                                static_cast<void>(slot->completion.tryComplete(std::move(resp)));
                                if (const auto core = weakSelf.lock())
                                {
                                  core->withProtocolStateOnStrand([&core, &sender, &requestId]() -> void { core->eraseInboundEntryOnStrand(sender, requestId); });
                                }
                              });
            return;
          }
          catch (...)
          {
            static_cast<void>(slot->completion.tryComplete(detail::makeInternalErrorResponse(requestId, "Failed to schedule inbound response.")));
            return;
          }
        }

        static_cast<void>(slot->completion.tryComplete(std::move(response)));
        try
        {
          boost::asio::post(self->protocolStrand_,
                            [weakSelf = self->weak_from_this(), sender, requestId]() -> void
                            {
                              if (const auto core = weakSelf.lock())
                              {
                                core->withProtocolStateOnStrand([&core, &sender, &requestId]() -> void { core->eraseInboundEntryOnStrand(sender, requestId); });
                              }
                            });
        }
        catch (...)
        {
          // Entry will be lazily pruned on protocolStrand_ via pruneCompletedInboundOnStrand().
        }
      },
    };
  }

  auto admitAndScheduleInboundOnStrand(const RequestContext &context, const Request &request, ::mcp::detail::Completion<Response> completion) -> void
  {
    InboundTicket ticket;
    {
      const auto strandInv = protocolActivity_.tryEnter();
      if (!strandInv.has_value())
      {
        static_cast<void>(completion.tryCompleteInline(detail::makeInternalErrorResponse(request.id, "Router shutdown before request handler completed.")));
        return;
      }
      ticket = admitInboundOnStrand(context, request, std::move(completion));
    }
    if (!ticket.admitted)
    {
      if (ticket.rejectedResponse.has_value() && ticket.rejectedCompletion)
      {
        ticket.rejectedCompletion.complete(std::move(*ticket.rejectedResponse));
      }
      return;
    }
    const ErrorReporter reporter = errorReporter_;
    try
    {
      boost::asio::post(runtime_->handlerExecutor(),
                        [self = shared_from_this(),
                         handlerLease = std::move(ticket.lease),
                         handler = std::move(ticket.handler),
                         reporter,
                         context,
                         request,
                         resp = std::move(ticket.responder)]() mutable -> void
                        {
                          const auto invocation = self->scope_.tryEnter();
                          const auto allCallbackInv = self->allCallbacksScope_.tryEnter();
                          static_cast<void>(allCallbackInv);
                          handlerLease.release();
                          if (!invocation.has_value())
                          {
                            static_cast<void>(resp.respond(detail::makeInternalErrorResponse(request.id, "Router is shutting down.")));
                            return;
                          }
                          try
                          {
                            handler(context, request, std::move(resp));
                          }
                          catch (...)
                          {
                            static_cast<void>(resp.respond(detail::makeInternalErrorResponse(request.id, "Request handler threw an exception.")));
                            reportCurrentException(reporter, "Router::dispatchRequest(sync handler)");
                          }
                        });
    }
    catch (...)
    {
      static_cast<void>(ticket.responder.respond(detail::makeInternalErrorResponse(request.id, "Failed to post request handler.")));
      const auto cleanupInv = protocolActivity_.tryEnter();
      if (cleanupInv.has_value())
      {
        eraseInboundEntryOnStrand(detail::senderKey(context), request.id);
      }
    }
  }

  auto eraseInboundProgressTokenOnStrand(const std::string &sender, const RequestId &progressToken) -> void
  {
    const auto mapIt = inboundRequestIdsByProgressTokenBySender_.find(sender);
    if (mapIt == inboundRequestIdsByProgressTokenBySender_.end())
    {
      return;
    }
    mapIt->second.erase(progressToken);
    if (mapIt->second.empty())
    {
      inboundRequestIdsByProgressTokenBySender_.erase(mapIt);
    }
  }

  auto pruneCompletedInboundOnStrand() -> void
  {
    for (auto senderIt = inboundRequestsBySender_.begin(); senderIt != inboundRequestsBySender_.end();)
    {
      for (auto reqIt = senderIt->second.begin(); reqIt != senderIt->second.end();)
      {
        const auto slot = reqIt->second.slot.lock();
        if (slot == nullptr || !static_cast<bool>(slot->completion))
        {
          if (reqIt->second.progressToken.has_value())
          {
            eraseInboundProgressTokenOnStrand(senderIt->first, *reqIt->second.progressToken);
          }
          reqIt = senderIt->second.erase(reqIt);
        }
        else
        {
          ++reqIt;
        }
      }
      if (senderIt->second.empty())
      {
        senderIt = inboundRequestsBySender_.erase(senderIt);
      }
      else
      {
        ++senderIt;
      }
    }
  }

  auto eraseInboundEntryOnStrand(const std::string &sender, const RequestId &requestId) -> void
  {
    const auto senderIt = inboundRequestsBySender_.find(sender);
    if (senderIt == inboundRequestsBySender_.end())
    {
      return;
    }
    const auto reqIt = senderIt->second.find(requestId);
    if (reqIt == senderIt->second.end())
    {
      return;
    }
    const std::optional<RequestId> progressToken = reqIt->second.progressToken;
    senderIt->second.erase(reqIt);
    if (senderIt->second.empty())
    {
      inboundRequestsBySender_.erase(senderIt);
    }
    if (progressToken.has_value())
    {
      eraseInboundProgressTokenOnStrand(sender, *progressToken);
    }
  }

  auto stopOutboundAndDrain(std::string_view reason, MarkInboundStopped markInboundStopped) -> void
  {
    const std::string effectiveReason = reason.empty() ? std::string("Router stopped before response was received.") : std::string(reason);

    outboundSendScope_.close();

    std::shared_ptr<StoppedOutboundBatch> batch;
    const bool ranExtract = invokeOnProtocolStrandSync<bool>(
      [&effectiveReason, markInboundStopped, &batch](Core *self) -> bool
      {
        if (markInboundStopped == MarkInboundStopped::kYes)
        {
          self->inboundStopped_ = true;
        }
        batch = self->extractStoppedOutboundOnStrand(effectiveReason);
        return true;
      },
      /*fallbackOnDrop=*/false);
    if (!ranExtract && (runtime_->isShutdown() || runtime::RuntimeIoAccess::isIoStopped(*runtime_)) && !protocolStrand_.running_in_this_thread())
    {
      if (!postShutdownOutboundClaimed_.exchange(true, std::memory_order_acq_rel))
      {
        {
          const auto activeOutbound = postShutdownOutboundActive_.tryEnter();
          static_cast<void>(activeOutbound);
          protocolActivity_.close();
          protocolActivity_.join();
          if (markInboundStopped == MarkInboundStopped::kYes)
          {
            inboundStopped_ = true;
          }
          batch = extractStoppedOutboundOnStrand(effectiveReason);
          outboundSendScope_.join();
          completeStoppedOutboundBatch(batch);
          postShutdownOutboundPendingLease_.reset();
        }
        return;
      }
      if (!postShutdownOutboundActive_.isCurrentThreadActive())
      {
        postShutdownOutboundGate_.join();
      }
      outboundSendScope_.join();
      return;
    }

    outboundSendScope_.join();
    completeStoppedOutboundBatch(batch);
  }

  [[nodiscard]] auto isCurrentThreadHoldingProtocolGate() const noexcept -> bool
  {
    return protocolStrand_.running_in_this_thread() || manualProtocolScope_.isCurrentThreadActive() || protocolOpsDrainScope_.isCurrentThreadActive()
      || postShutdownOutboundActive_.isCurrentThreadActive() || postShutdownInboundActive_.isCurrentThreadActive() || outboundSendScope_.isCurrentThreadActive()
      || batchCompletionActive_.isCurrentThreadActive();
  }

  auto completeStoppedOutboundBatch(const std::shared_ptr<StoppedOutboundBatch> &batch) noexcept -> void
  {
    if (batch == nullptr)
    {
      return;
    }
    const bool deliverInline = runtime_->isShutdown() || runtime::RuntimeIoAccess::isHandlerStopped(*runtime_);
    auto completionInv = batch->completionScope.tryEnter();
    if (completionInv.has_value())
    {
      const auto activeBatch = batchCompletionActive_.tryEnter();
      static_cast<void>(activeBatch);
      for (auto &entry : batch->entries)
      {
        auto errResp = detail::makeInternalErrorResponse(entry.first, batch->reason);
        if (deliverInline)
        {
          static_cast<void>(entry.second.tryCompleteInline(std::move(errResp)));
        }
        else
        {
          static_cast<void>(entry.second.tryComplete(std::move(errResp)));
        }
      }
      batch->completionScope.close();
      completionInv.reset();
    }
    batch->completionScope.join();
  }

  auto extractStoppedOutboundOnStrand(const std::string &reason) -> std::shared_ptr<StoppedOutboundBatch>
  {
    outboundStopReason_ = reason;
    if (outboundStopped_)
    {
      return stoppedOutboundBatch_;
    }

    outboundStopped_ = true;
    auto batch = std::make_shared<StoppedOutboundBatch>();
    batch->reason = reason;
    batch->entries.reserve(inFlightRequests_.size());
    for (const auto &entry : inFlightRequests_)
    {
      entry.second->cancelSource.cancel();
      cancelTimerOnStrand(*entry.second);
      batch->entries.emplace_back(entry.second->request.id, std::move(entry.second->completion));
    }
    inFlightRequests_.clear();
    requestIdsByProgressToken_.clear();
    stoppedOutboundBatch_ = batch;
    return batch;
  }

  auto sweepInboundOnStrand(const std::string &reason) -> std::size_t
  {
    std::vector<std::pair<RequestId, std::shared_ptr<InboundSlot>>> pending;
    for (const auto &senderEntry : inboundRequestsBySender_)
    {
      for (const auto &reqEntry : senderEntry.second)
      {
        if (auto slot = reqEntry.second.slot.lock())
        {
          pending.emplace_back(reqEntry.first, std::move(slot));
        }
      }
    }
    inboundRequestsBySender_.clear();
    inboundRequestIdsByProgressTokenBySender_.clear();

    const bool deliverInline = runtime_->isShutdown() || runtime::RuntimeIoAccess::isHandlerStopped(*runtime_);
    std::size_t completedCount = 0;
    for (const auto &item : pending)
    {
      auto errResp = detail::makeInternalErrorResponse(item.first, reason);
      const bool done = deliverInline ? item.second->completion.tryCompleteInline(std::move(errResp)) : item.second->completion.tryComplete(std::move(errResp));
      if (done)
      {
        ++completedCount;
      }
    }
    return completedCount;
  }

  std::shared_ptr<runtime::Runtime> runtime_;
  Strand protocolStrand_;
  Strand callbackStrand_;
  ::mcp::detail::AsyncScope protocolActivity_;
  ::mcp::detail::AsyncScope scope_;
  ::mcp::detail::AsyncScope outboundAdmissionScope_;
  ::mcp::detail::AsyncScope postStopCallbackScope_;
  ::mcp::detail::AsyncScope activeCallbacksScope_;
  ::mcp::detail::AsyncScope allCallbacksScope_;
  ::mcp::detail::AsyncScope handlerQueuedScope_;
  ::mcp::detail::AsyncScope manualProtocolScope_;
  std::atomic<bool> manualProtocolActive_ {false};
  ::mcp::detail::AsyncScope callbackBarrierScope_;
  ::mcp::detail::AsyncScope batchCompletionActive_;
  struct PendingResponseCallback
  {
    std::function<void()> deliver;
    PendingResponseCallback *next = nullptr;
  };
  std::atomic<PendingResponseCallback *> pendingResponseCallbacks_ {nullptr};
  ::mcp::detail::AsyncScope responseCallbackPumpScope_;
  std::atomic<bool> callbackPumpActive_ {false};
  struct PendingProtocolOp
  {
    std::function<void(Core &)> run;
    std::function<void()> failOnStop;
    PendingProtocolOp *next = nullptr;
  };
  std::atomic<PendingProtocolOp *> pendingProtocolOps_ {nullptr};
  ::mcp::detail::AsyncScope protocolOpsDrainScope_;
  ::mcp::detail::AsyncScope postShutdownOutboundGate_;
  ::mcp::detail::AsyncScope postShutdownOutboundActive_;
  std::optional<::mcp::detail::AsyncScope::Lease> postShutdownOutboundPendingLease_;
  ::mcp::detail::AsyncScope postShutdownInboundGate_;
  ::mcp::detail::AsyncScope postShutdownInboundActive_;
  std::optional<::mcp::detail::AsyncScope::Lease> postShutdownInboundPendingLease_;
  std::atomic<bool> postShutdownOutboundClaimed_ {false};
  std::atomic<bool> postShutdownInboundClaimed_ {false};
  ::mcp::detail::AsyncScope outboundSendScope_;
  std::size_t maxConcurrentInFlightRequests_;
  ErrorReporter errorReporter_;
  OutboundMessageSender outboundMessageSender_;

  std::unordered_map<std::string, AsyncRequestHandler> requestHandlers_;
  std::unordered_map<std::string, NotificationHandler> notificationHandlers_;

  RequestMap inFlightRequests_;
  detail::BoundedRequestIdSet seenOutboundRequestIds_;
  detail::BoundedRequestIdSet ignoredResponseIds_;
  PendingTaskCancellationMap pendingTaskCancellationByRequestId_;
  ProgressTokenMap requestIdsByProgressToken_;

  std::unordered_map<std::string, InboundRequestMap> inboundRequestsBySender_;
  std::unordered_map<std::string, ProgressTokenMap> inboundRequestIdsByProgressTokenBySender_;
  detail::BoundedSenderRequestIdMap seenRequestIdsBySender_;

  bool outboundStopped_ = false;
  bool inboundStopped_ = false;
  std::string outboundStopReason_ = "Router stopped before response was received.";
  std::shared_ptr<StoppedOutboundBatch> stoppedOutboundBatch_;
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
    core->dispatchNotification(context, notification);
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

auto Router::waitForActiveCallbacks() noexcept -> void
{
  const std::shared_ptr<Core> core = core_;
  if (core != nullptr)
  {
    core->waitForActiveCallbacks();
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

}  // namespace mcp::jsonrpc
