// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/client/client_subscription.hpp"

#include <boost/asio/steady_timer.hpp>

#include "client/client_core.hpp"
#include "client/client_internal.hpp"
#include "client/client_result_parsing.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/handler_types.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/outbound_request_options.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/lifecycle/session/request_options.hpp"
#include "mcp/server/subscription.hpp"
#include "mcp/transport/transport.hpp"
#include "mcp/util/cancellation.hpp"
#include "transport/http_client_transport.hpp"

namespace mcp::client
{
using detail::responseToResultOrThrow;
using detail::subscriptionIdKey;

namespace detail
{

/// Converts a listen request id to the demux map key used by
/// Client::handleNotification (string ids verbatim, integers as decimal).
auto subscriptionIdKey(const jsonrpc::RequestId &id) -> std::string
{
  if (std::holds_alternative<std::int64_t>(id))
  {
    return std::to_string(std::get<std::int64_t>(id));
  }
  return std::get<std::string>(id);
}
}  // namespace detail

/// Cancels request @p requestId by ending its response stream, which only the SDK's Streamable
/// HTTP transport does (and only on 2026-07-28). False when the caller has to send
/// `notifications/cancelled` instead.
static auto closeRequestStream(const std::shared_ptr<transport::Transport> &transport, const jsonrpc::RequestId &requestId) noexcept -> bool
{
  const auto httpTransport = std::dynamic_pointer_cast<transport::detail::HttpClientTransport>(transport);
  return httpTransport != nullptr && httpTransport->closeRequestStream(requestId);
}

auto Client::Core::drainActiveSubscriptionsLocked() -> DrainedSubscriptions
{
  DrainedSubscriptions drained;
  drained.active.reserve(activeSubscriptions_.size());
  for (auto &entry : activeSubscriptions_)
  {
    if (!entry.second)
    {
      continue;
    }
    entry.second->cancelled.store(true);
    if (entry.second->timeoutTimer)
    {
      entry.second->timeoutTimer->cancel();
      entry.second->timeoutTimer.reset();
    }
    drained.active.push_back(std::move(entry.second));
  }
  activeSubscriptions_.clear();
  drained.handlers.swap(subscriptionHandlers_);
  return drained;
}

auto Client::Core::cancelSubscriptionsForStop(const std::shared_ptr<transport::Transport> &transport, const std::vector<std::shared_ptr<ActiveSubscription>> &activeSubscriptions)
  -> void
{
  const bool transportRunning = transport && transport->isRunning();
  for (const std::shared_ptr<ActiveSubscription> &subscription : activeSubscriptions)
  {
    bool sendStarted = false;
    {
      const std::scoped_lock lock(mutex_);
      sendStarted = subscription && subscription->sendStarted;
    }
    if (!sendStarted)
    {
      continue;
    }
    if (closeRequestStream(transport, subscription->id))
    {
      continue;
    }
    {
      const std::scoped_lock lock(mutex_);
      subscription->cancelSentViaNotification = true;
    }
    if (!transportRunning)
    {
      continue;
    }
    try
    {
      jsonrpc::Notification cancelNotification = util::cancellation::makeCancelledNotification(subscription->id, "Client stopped");
      sendNotificationWithoutProbe(std::string(util::cancellation::kCancelledNotificationMethod), std::move(cancelNotification.params));
    }
    catch (...)
    {
      suppressException();
    }
  }
}

namespace
{

/// How long Client::listen waits for the acknowledgment when the request
/// options set no timeout.
constexpr std::chrono::milliseconds kListenAcknowledgmentTimeout {30000};

/// What ends the wait of Client::listen: the acknowledgment, or the end of the stream before
/// one came.
struct ListenStart  // NOLINT(llvm-prefer-static-over-anonymous-namespace)
{
  /// Set when the server acknowledged the subscription.
  std::optional<server::SubscriptionFilter> acknowledgedFilter;
  std::optional<jsonrpc::Response> finalResponse;
  std::optional<std::string> failure;
};

/// Shared between Client::listen, the arrival of the acknowledgment and the report of how the
/// stream ended; whichever comes first settles it.
struct ListenStartState  // NOLINT(llvm-prefer-static-over-anonymous-namespace)
{
  std::promise<ListenStart> outcome;
  std::atomic<bool> settled {false};

  auto settle(ListenStart start) -> void
  {
    if (!settled.exchange(true))
    {
      outcome.set_value(std::move(start));
    }
  }
};

}  // namespace

auto Client::Core::setMaxConcurrentSubscriptions(std::size_t limit) -> void
{
  if (limit == 0U)
  {
    throw std::invalid_argument("Client maximum concurrent subscriptions limit must be positive");
  }

  const std::scoped_lock lock(mutex_);
  maxConcurrentSubscriptions_ = limit;
}

auto Client::Core::maxConcurrentSubscriptions() const noexcept -> std::size_t
{
  const std::scoped_lock lock(mutex_);
  return maxConcurrentSubscriptions_;
}

auto Client::Core::finishSubscription(const std::string &idKey, std::optional<jsonrpc::Response> response, const std::exception_ptr &failure) -> void
{
  std::shared_ptr<ActiveSubscription> active;
  std::shared_ptr<SubscriptionHandlerEntry> removedHandler;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = activeSubscriptions_.find(idKey);
    if (it == activeSubscriptions_.end())
    {
      return;
    }
    active = std::move(it->second);
    activeSubscriptions_.erase(it);
    if (active)
    {
      if (active->timeoutTimer)
      {
        active->timeoutTimer->cancel();
        active->timeoutTimer.reset();
      }
    }
    const auto handlerIt = subscriptionHandlers_.find(idKey);
    if (handlerIt != subscriptionHandlers_.end())
    {
      removedHandler = std::move(handlerIt->second);
      subscriptionHandlers_.erase(handlerIt);
    }
  }

  if (active)
  {
    active->reportEnd(std::move(response), failure);
  }
  // A stream ends on whatever thread has its last message: the application's handler is not destroyed there.
  releaseOnCallbackQueue(std::move(removedHandler));
}

auto Client::Core::releaseOnCallbackQueue(std::shared_ptr<void> held) noexcept -> void
{
  if (!held)
  {
    return;
  }
  try
  {
    router_.queueCallback([held = std::move(held)]() mutable -> void { held.reset(); });
  }
  catch (...)
  {
    // Not queued: it is let go of here.
    suppressException();
  }
}

auto Client::Core::dispatchSubscriptionListen(jsonrpc::JsonValue params,
                                              lifecycle::session::RequestOptions options,  // NOLINT(performance-unnecessary-value-param)
                                              jsonrpc::NotificationHandler handler) -> std::pair<jsonrpc::RequestId, std::future<jsonrpc::Response>>
{
  const auto resultPromise = std::make_shared<std::promise<jsonrpc::Response>>();
  std::future<jsonrpc::Response> resultFuture = resultPromise->get_future();
  jsonrpc::RequestId id = startSubscriptionListen(std::move(params),
                                                  options,
                                                  std::move(handler),
                                                  [resultPromise](const jsonrpc::RequestId &, std::optional<jsonrpc::Response> response, const std::exception_ptr &failure) -> void
                                                  {
                                                    if (failure != nullptr)
                                                    {
                                                      resultPromise->set_exception(detail::handoffException(failure));
                                                      return;
                                                    }

                                                    resultPromise->set_value(std::move(*response));
                                                  });
  return {std::move(id), std::move(resultFuture)};
}

auto Client::Core::armSubscriptionTimeoutLocked(ActiveSubscription &subscription, std::chrono::milliseconds timeout) -> void
{
  if (timeout.count() <= 0)
  {
    return;
  }

  subscription.timeoutTimer = std::make_shared<boost::asio::steady_timer>(runtime_->ioExecutor());
  subscription.timeoutTimer->expires_after(timeout);
  subscription.timeoutTimer->async_wait(
    [weakSelf = weak_from_this(), idKey = subscription.idKey, requestId = subscription.id, cancelOnTimeout = subscription.cancelOnTimeout](
      const boost::system::error_code &error) -> void
    {
      const std::shared_ptr<Core> self = error ? nullptr : weakSelf.lock();
      if (!self)
      {
        return;
      }
      try
      {
        // A timer ends on an I/O thread, and ending the stream may send its cancellation.
        self->defer(
          [weakSelf, idKey, requestId, cancelOnTimeout](DeferredRun run) -> void
          {
            // A client that stops ends its subscriptions itself.
            const std::shared_ptr<Core> core = run == DeferredRun::kRun ? weakSelf.lock() : nullptr;
            if (core)
            {
              core->onSubscriptionTimeout(idKey, requestId, cancelOnTimeout);
            }
          });
      }
      catch (...)
      {
        reportCurrentException(self->errorReporter_, "Client::listen::timeout");
      }
    });
}

auto Client::Core::onSubscriptionTimeout(const std::string &idKey, const jsonrpc::RequestId &requestId, bool cancelOnTimeout) -> void
{
  std::shared_ptr<ActiveSubscription> timedOut;
  // Destroyed after mutex_ is released.
  std::shared_ptr<SubscriptionHandlerEntry> removedHandler;
  std::shared_ptr<transport::Transport> transport;
  bool wasSendStarted = false;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = activeSubscriptions_.find(idKey);
    if (it == activeSubscriptions_.end() || !it->second)
    {
      return;
    }
    timedOut = std::move(it->second);
    activeSubscriptions_.erase(it);
    // Cancelled before the lock is released: a send that has not started yet finds no
    // subscription, and the slot is free at once.
    timedOut->cancelled.store(true);
    wasSendStarted = timedOut->sendStarted;
    timedOut->timeoutTimer.reset();
    const auto handlerIt = subscriptionHandlers_.find(idKey);
    if (handlerIt != subscriptionHandlers_.end())
    {
      // The listen is given up: what has not reached the handler yet does not reach it.
      handlerIt->second->revoked.store(true);
      removedHandler = std::move(handlerIt->second);
      subscriptionHandlers_.erase(handlerIt);
    }
    transport = transport_;
  }

  if (wasSendStarted)
  {
    if (cancelOnTimeout)
    {
      cancelListenOnWire(transport, *timedOut, "Request timed out.");
    }
    abortRouterRequest(requestId, "Request timed out.");
  }
  timedOut->reportEnd(jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Request timed out."), requestId), nullptr);
}

auto Client::Core::cancelListenOnWire(const std::shared_ptr<transport::Transport> &transport, ActiveSubscription &subscription, std::string_view reason) noexcept -> void
{
  // 2026-07-28 "Transport-Specific Cancellation": on Streamable HTTP closing the response stream
  // of the listen request is the cancellation; other transports send notifications/cancelled
  // (and the server writes no final response for a subscription the client cancelled).
  try
  {
    if (closeRequestStream(transport, subscription.id))
    {
      return;
    }
    {
      const std::scoped_lock lock(mutex_);
      subscription.cancelSentViaNotification = true;
    }
    if (!transport || !transport->isRunning())
    {
      return;
    }
    jsonrpc::Notification cancelNotification = util::cancellation::makeCancelledNotification(subscription.id, std::string(reason));
    sendNotificationWithoutProbe(std::string(util::cancellation::kCancelledNotificationMethod), std::move(cancelNotification.params));
  }
  catch (...)
  {
    // The cancellation did not reach the peer. The stream ends on this side all the same.
    reportCurrentException(errorReporter_, "Client::cancelSubscription");
  }
}

auto Client::Core::startSubscriptionListen(jsonrpc::JsonValue params,
                                           const lifecycle::session::RequestOptions &options,
                                           jsonrpc::NotificationHandler handler,
                                           SubscriptionStreamEnd onStreamEnd,
                                           std::function<void(const jsonrpc::Notification &)> onArrival) -> jsonrpc::RequestId
{
  ensureProtocolModeResolvedOrThrow();

  if (!isStatelessActive())
  {
    throw std::runtime_error("subscriptions/listen requires stateless protocol mode (2026-07-28 and later)");
  }

  jsonrpc::Request request;
  request.id = nextRequestId();
  request.method = std::string(kSubscriptionsListenMethod);
  request.params = std::move(params);
  applyModernMeta(request, options);

  const jsonrpc::RequestId requestId = request.id;
  const std::string idKey = subscriptionIdKey(requestId);
  const auto active = std::make_shared<ActiveSubscription>(requestId, idKey, std::move(onStreamEnd), options.cancelOnTimeout);
  active->onArrival = std::move(onArrival);

  // Destroyed after mutex_ is released.
  std::shared_ptr<SubscriptionHandlerEntry> unusedHandler;
  bool registered = false;
  {
    const std::scoped_lock lock(mutex_);
    if (subscriptionsEnabled_.load() && asyncWorkEnabled_.load())
    {
      if (activeSubscriptions_.size() >= maxConcurrentSubscriptions_)
      {
        // A listen that is refused here reports no end of a stream.
        active->reported.store(true);
        throw std::runtime_error("Maximum concurrent subscriptions limit (" + std::to_string(maxConcurrentSubscriptions_) + ") reached");
      }

      try
      {
        if (handler)
        {
          subscriptionHandlers_[idKey] = std::make_shared<SubscriptionHandlerEntry>(std::move(handler));
        }
        activeSubscriptions_[idKey] = active;
        armSubscriptionTimeoutLocked(*active, options.timeout);
      }
      catch (...)
      {
        active->cancelled.store(true);
        active->reported.store(true);
        if (active->timeoutTimer)
        {
          active->timeoutTimer->cancel();
          active->timeoutTimer.reset();
        }
        activeSubscriptions_.erase(idKey);
        const auto handlerIt = subscriptionHandlers_.find(idKey);
        if (handlerIt != subscriptionHandlers_.end())
        {
          unusedHandler = std::move(handlerIt->second);
          subscriptionHandlers_.erase(handlerIt);
        }
        throw;
      }
      registered = true;
    }
  }

  if (!registered)
  {
    active->reportEnd(std::nullopt, std::make_exception_ptr(std::runtime_error("subscriptions/listen was dropped because the client is stopping")));
    return requestId;
  }

  // The stream is one request of the router, sent like any other. Its completion ends the
  // subscription with what the server closed the stream with, or with what kept the request
  // from being sent. A subscription that this client ended first is gone by then.
  jsonrpc::OutboundRequestOptions outboundOptions;
  outboundOptions.timeout = std::chrono::milliseconds {0};
  outboundOptions.cancelOnTimeout = false;
  try
  {
    router_.sendRequestInline(jsonrpc::RequestContext(),
                              std::move(request),
                              std::move(outboundOptions),
                              ResponseCompletion(
                                [weakSelf = weak_from_this(), idKey, requestId](const ResponseCompletion::Result &result) -> void
                                {
                                  const std::shared_ptr<Core> self = weakSelf.lock();
                                  if (!self)
                                  {
                                    return;
                                  }
                                  // An authorization failure of the send reaches the caller as the transport reported it.
                                  if (const std::exception_ptr refused = self->takeAuthorizationFailure(requestId); refused != nullptr)
                                  {
                                    self->finishSubscription(idKey, std::nullopt, refused);
                                    return;
                                  }
                                  if (const auto *response = std::get_if<jsonrpc::Response>(&result); response != nullptr)
                                  {
                                    self->finishSubscription(idKey, *response, nullptr);
                                    return;
                                  }
                                  const auto &error = std::get<ResponseCompletion::Error>(result);
                                  self->finishSubscription(
                                    idKey, std::nullopt, error.exception != nullptr ? error.exception : std::make_exception_ptr(std::runtime_error(error.message)));
                                }));
  }
  catch (...)
  {
    finishSubscription(idKey, std::nullopt, std::current_exception());
  }

  return requestId;
}

auto Client::Core::cancelSubscription(const jsonrpc::RequestId &subscriptionId) -> void
{
  const std::string idKey = subscriptionIdKey(subscriptionId);
  std::shared_ptr<transport::Transport> transport;
  std::shared_ptr<ActiveSubscription> active;
  // Destroyed after mutex_ is released.
  std::shared_ptr<SubscriptionHandlerEntry> removedHandler;
  bool wasSendStarted = false;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = activeSubscriptions_.find(idKey);
    if (it == activeSubscriptions_.end() || !it->second)
    {
      // Inactive or already-ended subscription: do not record a stale id in
      // StreamableHttpClient::pendingClosedRequestIds or emit a cancel.
      return;
    }
    if (it->second->cancelled.exchange(true))
    {
      return;
    }
    wasSendStarted = it->second->sendStarted;
    transport = transport_;
    // The application gives the handler up: what has not reached it yet does not reach it.
    const auto handlerIt = subscriptionHandlers_.find(idKey);
    if (handlerIt != subscriptionHandlers_.end())
    {
      handlerIt->second->revoked.store(true);
    }
    if (!wasSendStarted)
    {
      active = std::move(it->second);
      activeSubscriptions_.erase(it);
      if (active->timeoutTimer)
      {
        active->timeoutTimer->cancel();
        active->timeoutTimer.reset();
      }
      if (handlerIt != subscriptionHandlers_.end())
      {
        removedHandler = std::move(handlerIt->second);
        subscriptionHandlers_.erase(handlerIt);
      }
    }
    else
    {
      active = it->second;
    }
  }

  const std::exception_ptr cancelled = std::make_exception_ptr(std::runtime_error("Subscription cancelled"));
  if (!wasSendStarted)
  {
    // The request has not been handed to the transport: its send finds no subscription and
    // gives up, so nothing is cancelled on the wire.
    active->reportEnd(std::nullopt, cancelled);
    return;
  }

  // The stream ends on this side whatever becomes of the cancellation on the wire: the slot is
  // free for the next listen, and nothing of the request stays in flight.
  cancelListenOnWire(transport, *active, "Subscription cancelled");
  finishSubscription(idKey, std::nullopt, cancelled);
  abortRouterRequest(subscriptionId, "Subscription cancelled");
}

auto Client::Core::registerSubscriptionHandler(std::string subscriptionId, jsonrpc::NotificationHandler handler) -> void
{
  // Destroyed after mutex_ is released.
  std::shared_ptr<SubscriptionHandlerEntry> previous;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = subscriptionHandlers_.find(subscriptionId);
    if (it != subscriptionHandlers_.end())
    {
      it->second->revoked.store(true);
      previous = std::move(it->second);
      subscriptionHandlers_.erase(it);
    }
    if (handler)
    {
      subscriptionHandlers_[std::move(subscriptionId)] = std::make_shared<SubscriptionHandlerEntry>(std::move(handler));
    }
  }
}

auto Client::Core::unregisterSubscriptionHandler(const std::string &subscriptionId) -> void
{
  // Destroyed after mutex_ is released.
  std::shared_ptr<SubscriptionHandlerEntry> removed;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = subscriptionHandlers_.find(subscriptionId);
    if (it != subscriptionHandlers_.end())
    {
      it->second->revoked.store(true);
      removed = std::move(it->second);
      subscriptionHandlers_.erase(it);
    }
  }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - Dispatch, acknowledgment wait and error mapping of one request.
auto Client::Core::listen(const server::SubscriptionFilter &filter, jsonrpc::NotificationHandler handler, lifecycle::session::RequestOptions options)
  -> std::shared_ptr<ClientSubscription>
{
  ensureProtocolModeResolvedOrThrow();

  if (!isStatelessActive())
  {
    throw std::runtime_error("Client::listen requires stateless protocol mode (2026-07-28 and later)");
  }

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["notifications"] = server::subscriptionFilterToJson(filter);
  // filter the server agreed to honor (2026-07-28 subscriptions).
  const auto start = std::make_shared<ListenStartState>();
  std::future<ListenStart> startedFuture = start->outcome.get_future();
  // The acknowledgment is recorded where it arrives, so listen() does not depend on the thread
  // that runs the handler. The handler sees every notification of the stream, this one included.
  std::function<void(const jsonrpc::Notification &)> onArrival = [start](const jsonrpc::Notification &notification) -> void
  {
    if (notification.method != server::kSubscriptionsAcknowledgedNotificationMethod)
    {
      return;
    }

    std::optional<server::SubscriptionFilter> agreed;
    if (notification.params.has_value() && notification.params->is_object() && notification.params->contains("notifications"))
    {
      std::string parseError;
      agreed = server::parseSubscriptionFilter((*notification.params)["notifications"], parseError);
    }

    start->settle(ListenStart {agreed.value_or(server::SubscriptionFilter {}), std::nullopt, std::nullopt});
  };

  const std::chrono::milliseconds acknowledgmentTimeout = options.timeout.count() > 0 ? options.timeout : kListenAcknowledgmentTimeout;

  auto subscription = std::make_shared<ClientSubscription>();

  // When the stream ends: reap the demux entry so long-lived clients do not
  // accumulate entries, record why the stream ended, and wake listen() when
  // the server refused the subscription before acknowledging it. The stream
  // ends on server close, transport teardown, or request timeout.
  SubscriptionStreamEnd onStreamEnd = [weakSelf = weak_from_this(), weakSubscription = std::weak_ptr<ClientSubscription>(subscription), start](
                                        const jsonrpc::RequestId &endedId, std::optional<jsonrpc::Response> finalResponse, const std::exception_ptr &streamFailure) -> void
  {
    std::optional<std::string> failure;
    if (streamFailure != nullptr)
    {
      try
      {
        std::rethrow_exception(streamFailure);
      }
      catch (const std::exception &exception)
      {
        failure = std::string("subscriptions/listen stream failed: ") + exception.what();
      }
      catch (...)
      {
        failure = std::string("subscriptions/listen stream failed");
      }
    }
    else if (finalResponse.has_value() && std::holds_alternative<jsonrpc::ErrorResponse>(*finalResponse))
    {
      const auto &error = std::get<jsonrpc::ErrorResponse>(*finalResponse).error;
      failure = "subscriptions/listen failed with code " + std::to_string(error.code) + ": " + error.message;
    }

    if (const std::shared_ptr<Core> self = weakSelf.lock())
    {
      self->unregisterSubscriptionHandler(subscriptionIdKey(endedId));
    }

    const std::shared_ptr<ClientSubscription> endedSubscription = weakSubscription.lock();
    if (endedSubscription)
    {
      {
        const std::scoped_lock lock(endedSubscription->stateMutex_);
        // A stream that cancel() ended did not fail.
        if (!endedSubscription->closed_.load())
        {
          endedSubscription->error_ = failure;
        }
      }
      endedSubscription->closed_.store(true);
    }

    start->settle(ListenStart {std::nullopt, std::move(finalResponse), std::move(failure)});
  };
  lifecycle::session::RequestOptions streamOptions = std::move(options);
  streamOptions.timeout = std::chrono::milliseconds {0};
  const jsonrpc::RequestId id = startSubscriptionListen(std::move(params), streamOptions, std::move(handler), std::move(onStreamEnd), std::move(onArrival));
  const std::string idKey = subscriptionIdKey(id);
  subscription->id_ = id;

  subscription->transportCancelFn_ = [weakClient = weak_from_this(), id, idKey]() -> void
  {
    const std::shared_ptr<Core> client = weakClient.lock();
    if (!client)
    {
      return;
    }
    // Reap the demux entry immediately; cancelSubscription ends the stream,
    // which cancelling code does not wait on.
    client->unregisterSubscriptionHandler(idKey);
    client->cancelSubscription(id);
  };

  // The caller's own thread waits for the acknowledgment.
  if (startedFuture.wait_for(acknowledgmentTimeout) != std::future_status::ready)
  {
    subscription->cancel();
    throw std::runtime_error("subscriptions/listen was not acknowledged within " + std::to_string(acknowledgmentTimeout.count()) + " ms");
  }

  const ListenStart outcome = startedFuture.get();
  if (outcome.acknowledgedFilter.has_value())
  {
    const std::scoped_lock stateLock(subscription->stateMutex_);
    subscription->acknowledged_ = outcome.acknowledgedFilter;
    return subscription;
  }

  // The stream ended without an acknowledgment: surface the server's error.
  if (outcome.finalResponse.has_value() && std::holds_alternative<jsonrpc::ErrorResponse>(*outcome.finalResponse))
  {
    static_cast<void>(responseToResultOrThrow(*outcome.finalResponse, kSubscriptionsListenMethod));
  }

  throw std::runtime_error(outcome.failure.value_or(std::string("subscriptions/listen stream closed before it was acknowledged")));
}

auto ClientSubscription::acknowledgedFilter() const -> std::optional<server::SubscriptionFilter>
{
  const std::scoped_lock lock(stateMutex_);
  return acknowledged_;
}

auto ClientSubscription::error() const -> std::optional<std::string>
{
  const std::scoped_lock lock(stateMutex_);
  return error_;
}

auto ClientSubscription::cancel() -> void
{
  if (closed_.exchange(true))
  {
    return;
  }

  if (transportCancelFn_)
  {
    transportCancelFn_();
  }
}

auto ClientSubscription::isActive() const noexcept -> bool
{
  return !closed_.load();
}

auto ClientSubscription::subscriptionId() const noexcept -> const jsonrpc::RequestId &
{
  return id_;
}
}  // namespace mcp::client

// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
