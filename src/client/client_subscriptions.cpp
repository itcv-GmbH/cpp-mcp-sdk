// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/client/client.hpp"

#include <boost/asio/steady_timer.hpp>

#include "client/client_internal.hpp"
#include "client/client_result_parsing.hpp"
#include "mcp/client/client_subscription.hpp"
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

auto ActiveListenCancelScope::currentSlot() noexcept -> const std::atomic<bool> *&
{
  thread_local const std::atomic<bool> *slot = nullptr;
  return slot;
}
}  // namespace detail

auto Client::drainActiveSubscriptionsLocked() -> DrainedSubscriptions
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
    if (const auto worker = entry.second->worker.lock())
    {
      worker->cancelled.store(true, std::memory_order_release);
    }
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

auto Client::cancelSubscriptionsForStop(const std::shared_ptr<transport::Transport> &transport, const std::vector<std::shared_ptr<ActiveSubscription>> &activeSubscriptions) -> void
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
    if (transport && transport->closeRequestStream(subscription->id))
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

/// Shared between Client::listen, its notification handler and the report
/// of how the stream ended.
struct ListenStartState  // NOLINT(llvm-prefer-static-over-anonymous-namespace)
{
  std::mutex mutex;
  std::condition_variable condition;
  bool acknowledged = false;
  bool finished = false;
  std::optional<server::SubscriptionFilter> acknowledgedFilter;
  std::optional<jsonrpc::Response> finalResponse;
  std::optional<std::string> failure;
};

}  // namespace

auto Client::setMaxConcurrentSubscriptions(std::size_t limit) -> void
{
  if (limit == 0U)
  {
    throw std::invalid_argument("Client maximum concurrent subscriptions limit must be positive");
  }

  const std::scoped_lock lock(mutex_);
  maxConcurrentSubscriptions_ = limit;
}

auto Client::maxConcurrentSubscriptions() const noexcept -> std::size_t
{
  const std::scoped_lock lock(mutex_);
  return maxConcurrentSubscriptions_;
}

auto Client::reapFinishedSubscriptionWorkers() -> void
{
  std::vector<std::shared_ptr<SubscriptionWorker>> finished;
  {
    const std::scoped_lock lock(mutex_);
    auto next = subscriptionWorkers_.begin();
    while (next != subscriptionWorkers_.end())
    {
      if (*next && (*next)->done.load(std::memory_order_acquire))
      {
        finished.push_back(std::move(*next));
        next = subscriptionWorkers_.erase(next);
      }
      else
      {
        ++next;
      }
    }
  }

  for (const std::shared_ptr<SubscriptionWorker> &worker : finished)
  {
    if (worker && worker->thread.joinable())
    {
      worker->thread.join();
    }
  }
}

auto Client::finishSubscription(const std::string &idKey, std::optional<jsonrpc::Response> response, const std::exception_ptr &failure) -> void
{
  std::shared_ptr<ActiveSubscription> active;
  jsonrpc::NotificationHandler removedHandler;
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
      if (const auto worker = active->worker.lock())
      {
        worker->cancelled.store(true, std::memory_order_release);
      }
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
}

auto Client::dispatchSubscriptionListen(jsonrpc::JsonValue params,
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
                                                      resultPromise->set_exception(failure);
                                                      return;
                                                    }

                                                    resultPromise->set_value(std::move(*response));
                                                  });
  return {std::move(id), std::move(resultFuture)};
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - Subscription registration, send launch, and optional timeout wiring.
auto Client::startSubscriptionListen(jsonrpc::JsonValue params,
                                     const lifecycle::session::RequestOptions &options,
                                     jsonrpc::NotificationHandler handler,
                                     SubscriptionStreamEnd onStreamEnd) -> jsonrpc::RequestId
{
  ensureProtocolModeResolvedOrThrow();

  if (!isStatelessActive())
  {
    throw std::runtime_error("subscriptions/listen requires stateless protocol mode (2026-07-28 and later)");
  }

  reapFinishedSubscriptionWorkers();

  jsonrpc::Request request;
  request.id = nextRequestId();
  request.method = std::string(kSubscriptionsListenMethod);
  request.params = std::move(params);
  applyModernMeta(request, options);

  const jsonrpc::RequestId requestId = request.id;
  const std::string idKey = subscriptionIdKey(requestId);
  const auto active = std::make_shared<ActiveSubscription>(requestId, idKey, std::move(onStreamEnd), options.cancelOnTimeout);
  const auto requestPtr = std::make_shared<jsonrpc::Request>(std::move(request));
  const auto worker = std::make_shared<SubscriptionWorker>();
  active->worker = worker;
  SubscriptionWorker *rawWorker = worker.get();

  // Dispatch on a managed (joined) thread outside asyncWorkPool_ so long-lived
  // blocking transports (Streamable HTTP live SSE) never starve ordinary
  // request workers. For non-blocking transports (stdio, in-process), send()
  // returns immediately and the thread exits at once; stream end is driven by
  // handleResponse(), cancelSubscription(), disconnect, timer, or stop().
  jsonrpc::NotificationHandler cleanupHandler;
  bool started = false;
  {
    const std::scoped_lock lock(mutex_);
    if (subscriptionsEnabled_.load() && asyncWorkEnabled_.load())
    {
      std::size_t activeWorkerCount = 0U;
      for (const std::shared_ptr<SubscriptionWorker> &existing : subscriptionWorkers_)
      {
        if (existing && !existing->done.load(std::memory_order_acquire) && !existing->cancelled.load(std::memory_order_acquire))
        {
          ++activeWorkerCount;
        }
      }

      if (activeSubscriptions_.size() >= maxConcurrentSubscriptions_ || activeWorkerCount >= maxConcurrentSubscriptions_)
      {
        // Suppress ~ActiveSubscription() end-report on synchronous rejection.
        active->reported.store(true);
        throw std::runtime_error("Maximum concurrent subscriptions limit (" + std::to_string(maxConcurrentSubscriptions_) + ") reached");
      }

      // Reserve before spawning the thread so push_back cannot throw after
      // worker->thread starts.
      subscriptionWorkers_.reserve(subscriptionWorkers_.size() + 1U);

      if (handler)
      {
        subscriptionHandlers_[idKey] = std::move(handler);
      }
      activeSubscriptions_[idKey] = active;
      try
      {
        // Create and arm timeoutTimer entirely while holding mutex_ so
        // Client::stop() cannot destroy asyncWorkPool_ before async_wait()
        // binds and completes registration, and no timer handle survives
        // outside active->timeoutTimer.
        if (options.timeout.count() > 0 && asyncWorkPool_)
        {
          active->timeoutTimer = std::make_shared<boost::asio::steady_timer>(asyncWorkPool_->get_executor());
          active->timeoutTimer->expires_after(options.timeout);
          active->timeoutTimer->async_wait(
            [this, idKey, requestId, cancelOnTimeout = options.cancelOnTimeout](const boost::system::error_code &errorCode) noexcept -> void
            {
              const ClientOwnedThreadGuard threadGuard(*this, ClientThreadRole::kAsyncWorker);
              std::shared_ptr<ActiveSubscription> timedOut;
              jsonrpc::NotificationHandler removedHandler;
              try
              {
                if (errorCode)
                {
                  return;
                }

                std::shared_ptr<transport::Transport> transport;
                bool wasSendStarted = false;
                {
                  const std::scoped_lock timerLock(mutex_);
                  const auto it = activeSubscriptions_.find(idKey);
                  if (it == activeSubscriptions_.end())
                  {
                    return;
                  }
                  timedOut = std::move(it->second);
                  activeSubscriptions_.erase(it);
                  if (timedOut)
                  {
                    // Mark cancelled BEFORE unlocking so any pending worker
                    // cannot send subscriptions/listen after timeout and the
                    // cap slot is freed immediately.
                    timedOut->cancelled.store(true);
                    if (const auto worker = timedOut->worker.lock())
                    {
                      worker->cancelled.store(true, std::memory_order_release);
                    }
                    wasSendStarted = timedOut->sendStarted;
                    if (timedOut->timeoutTimer)
                    {
                      timedOut->timeoutTimer->cancel();
                      timedOut->timeoutTimer.reset();
                    }
                  }
                  const auto handlerIt = subscriptionHandlers_.find(idKey);
                  if (handlerIt != subscriptionHandlers_.end())
                  {
                    removedHandler = std::move(handlerIt->second);
                    subscriptionHandlers_.erase(handlerIt);
                  }
                  transport = transport_;
                }

                if (cancelOnTimeout && wasSendStarted)
                {
                  if (!transport || !transport->closeRequestStream(requestId))
                  {
                    if (timedOut)
                    {
                      const std::scoped_lock timerLock(mutex_);
                      timedOut->cancelSentViaNotification = true;
                    }
                    if (transport && transport->isRunning())
                    {
                      jsonrpc::Notification cancelNotification = util::cancellation::makeCancelledNotification(requestId, "Request timed out.");
                      sendNotificationWithoutProbe(std::string(util::cancellation::kCancelledNotificationMethod), std::move(cancelNotification.params));
                    }
                  }
                }

                if (wasSendStarted)
                {
                  abortRouterRequest(requestId, "Request timed out.");
                }
                if (timedOut)
                {
                  timedOut->reportEnd(jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Request timed out."), requestId), nullptr);
                }
              }
              catch (...)
              {
                suppressException();
              }
              // Destroy removedHandler and timedOut (and any user callbacks)
              // while ClientOwnedThreadGuard is still active.
              removedHandler = nullptr;
              timedOut.reset();
            });
        }

        worker->thread = std::thread(
          [this, requestPtr = requestPtr, active = active, rawWorker]() mutable noexcept -> void
          {
            const ClientOwnedThreadGuard threadGuard(*this, ClientThreadRole::kSubscriptionWorker);
            try
            {
              if (active->cancelled.load() || !subscriptionsEnabled_.load())
              {
                finishSubscription(active->idKey, std::nullopt, std::make_exception_ptr(std::runtime_error("subscriptions/listen was cancelled")));
              }
              else
              {
                jsonrpc::OutboundRequestOptions outboundOptions;
                outboundOptions.timeout = std::chrono::milliseconds {0};
                outboundOptions.cancelOnTimeout = false;
                auto listenFuture = router_.sendRequest(jsonrpc::RequestContext(), *requestPtr, std::move(outboundOptions));
                if (const std::exception_ptr failure = takeAuthorizationFailure(requestPtr->id); failure != nullptr)
                {
                  finishSubscription(active->idKey, std::nullopt, failure);
                }
                else if (listenFuture.wait_for(std::chrono::seconds::zero()) == std::future_status::ready)
                {
                  try
                  {
                    finishSubscription(active->idKey, listenFuture.get(), nullptr);
                  }
                  catch (...)
                  {
                    finishSubscription(active->idKey, std::nullopt, std::current_exception());
                  }
                }
              }
            }
            catch (...)
            {
              finishSubscription(active->idKey, std::nullopt, std::current_exception());
            }

            // Release captures and post background reaping while
            // ClientOwnedThreadGuard is still active, then mark done as the
            // worker's very last action so it never touches this Client again
            // once a concurrent reap can remove it from subscriptionWorkers_.
            active.reset();
            requestPtr.reset();
            static_cast<void>(postManagedTask([this]() -> void { reapFinishedSubscriptionWorkers(); }));
            rawWorker->done.store(true, std::memory_order_release);
          });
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
          cleanupHandler = std::move(handlerIt->second);
          subscriptionHandlers_.erase(handlerIt);
        }
        throw;
      }

      subscriptionWorkers_.push_back(worker);
      started = true;
    }
  }

  if (!started)
  {
    active->reportEnd(std::nullopt, std::make_exception_ptr(std::runtime_error("subscriptions/listen was dropped because the client is stopping")));
    return requestId;
  }

  return requestId;
}

auto Client::cancelSubscription(const jsonrpc::RequestId &subscriptionId) -> void
{
  // 2026-07-28 "Transport-Specific Cancellation": on Streamable HTTP closing
  // the listen request's response stream is the cancellation; stdio sends
  // notifications/cancelled (and the server writes no final response for a
  // client-cancelled subscription).
  const std::string idKey = subscriptionIdKey(subscriptionId);
  std::shared_ptr<transport::Transport> transport;
  std::shared_ptr<ActiveSubscription> active;
  jsonrpc::NotificationHandler removedHandler;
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
    if (const auto worker = it->second->worker.lock())
    {
      worker->cancelled.store(true, std::memory_order_release);
    }
    wasSendStarted = it->second->sendStarted;
    transport = transport_;
    if (!wasSendStarted)
    {
      active = std::move(it->second);
      activeSubscriptions_.erase(it);
      if (active->timeoutTimer)
      {
        active->timeoutTimer->cancel();
        active->timeoutTimer.reset();
      }
      const auto handlerIt = subscriptionHandlers_.find(idKey);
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

  if (!wasSendStarted)
  {
    // Worker has not started sending yet and will see the subscription absent
    // in dispatchOutboundMessage() before transport->send(); report cancel now
    // without calling closeRequestStream() or sending notifications/cancelled.
    active->reportEnd(std::nullopt, std::make_exception_ptr(std::runtime_error("Subscription cancelled")));
    return;
  }

  if (transport && transport->closeRequestStream(subscriptionId))
  {
    // HTTP stream-close cancellation was accepted: free the active slot and
    // settle the subscription immediately so an immediate listen() at the cap
    // succeeds without waiting for the unwinding worker thread.
    abortRouterRequest(subscriptionId, "Subscription cancelled");
    finishSubscription(idKey, std::nullopt, std::make_exception_ptr(std::runtime_error("Subscription cancelled")));
    return;
  }

  {
    const std::scoped_lock lock(mutex_);
    active->cancelSentViaNotification = true;
  }

  if (transport && transport->isRunning())
  {
    jsonrpc::Notification cancelNotification = util::cancellation::makeCancelledNotification(subscriptionId, "Subscription cancelled");
    sendNotificationWithoutProbe(std::string(util::cancellation::kCancelledNotificationMethod), std::move(cancelNotification.params));
  }

  abortRouterRequest(subscriptionId, "Subscription cancelled");
  finishSubscription(idKey, std::nullopt, std::make_exception_ptr(std::runtime_error("Subscription cancelled")));
}

auto Client::registerSubscriptionHandler(std::string subscriptionId, jsonrpc::NotificationHandler handler) -> void
{
  jsonrpc::NotificationHandler previous;
  {
    const std::scoped_lock lock(mutex_);
    auto &slot = subscriptionHandlers_[std::move(subscriptionId)];
    previous = std::move(slot);
    slot = std::move(handler);
  }
}

auto Client::unregisterSubscriptionHandler(const std::string &subscriptionId) -> void
{
  jsonrpc::NotificationHandler removed;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = subscriptionHandlers_.find(subscriptionId);
    if (it != subscriptionHandlers_.end())
    {
      removed = std::move(it->second);
      subscriptionHandlers_.erase(it);
    }
  }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - Dispatch, acknowledgment wait and error mapping of one request.
auto Client::listen(const server::SubscriptionFilter &filter, jsonrpc::NotificationHandler handler, lifecycle::session::RequestOptions options)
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
  // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks) - std::function owns the lambda; the analyzer loses track through the move.
  jsonrpc::NotificationHandler demuxHandler = [start, handler = std::move(handler)](const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
  {
    if (notification.method == server::kSubscriptionsAcknowledgedNotificationMethod)
    {
      std::optional<server::SubscriptionFilter> agreed;
      if (notification.params.has_value() && notification.params->is_object() && notification.params->contains("notifications"))
      {
        std::string parseError;
        agreed = server::parseSubscriptionFilter((*notification.params)["notifications"], parseError);
      }

      {
        const std::scoped_lock lock(start->mutex);
        if (!start->acknowledged)
        {
          start->acknowledged = true;
          start->acknowledgedFilter = agreed.value_or(server::SubscriptionFilter {});
        }
      }
      start->condition.notify_all();
    }

    if (handler)
    {
      handler(context, notification);
    }
  };

  const std::chrono::milliseconds acknowledgmentTimeout = options.timeout.count() > 0 ? options.timeout : kListenAcknowledgmentTimeout;

  auto subscription = std::make_shared<ClientSubscription>();

  // When the stream ends: reap the demux entry so long-lived clients do not
  // accumulate entries, record why the stream ended, and wake listen() when
  // the server refused the subscription before acknowledging it. The stream
  // ends on server close, transport teardown, or request timeout.
  SubscriptionStreamEnd onStreamEnd = [this, weakSubscription = std::weak_ptr<ClientSubscription>(subscription), start](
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

    unregisterSubscriptionHandler(subscriptionIdKey(endedId));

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

    {
      const std::scoped_lock lock(start->mutex);
      start->finished = true;
      start->finalResponse = std::move(finalResponse);
      start->failure = std::move(failure);
    }
    start->condition.notify_all();
  };
  lifecycle::session::RequestOptions streamOptions = std::move(options);
  streamOptions.timeout = std::chrono::milliseconds {0};
  const jsonrpc::RequestId id = startSubscriptionListen(std::move(params), streamOptions, std::move(demuxHandler), std::move(onStreamEnd));
  const std::string idKey = subscriptionIdKey(id);
  subscription->id_ = id;

  std::weak_ptr<Client> weakClient;
  try
  {
    weakClient = shared_from_this();
  }
  catch (const std::bad_weak_ptr &)
  {
    // Stack-allocated Client (no shared owner): cancellation degrades to a
    // no-op rather than throwing.
  }

  subscription->transportCancelFn_ = [weakClient, id, idKey]() -> void
  {
    const std::shared_ptr<Client> client = weakClient.lock();
    if (!client)
    {
      return;
    }
    // Reap the demux entry immediately; cancelSubscription ends the stream,
    // which cancelling code does not wait on.
    client->unregisterSubscriptionHandler(idKey);
    client->cancelSubscription(id);
  };

  std::unique_lock<std::mutex> lock(start->mutex);
  const bool settled = start->condition.wait_for(lock, acknowledgmentTimeout, [&start]() -> bool { return start->acknowledged || start->finished; });
  if (settled && start->acknowledged)
  {
    const std::scoped_lock stateLock(subscription->stateMutex_);
    subscription->acknowledged_ = start->acknowledgedFilter;
    return subscription;
  }

  if (!settled)
  {
    lock.unlock();
    subscription->cancel();
    throw std::runtime_error("subscriptions/listen was not acknowledged within " + std::to_string(acknowledgmentTimeout.count()) + " ms");
  }

  // The stream ended without an acknowledgment: surface the server's error.
  if (start->finalResponse.has_value() && std::holds_alternative<jsonrpc::ErrorResponse>(*start->finalResponse))
  {
    const jsonrpc::Response refusal = *start->finalResponse;
    lock.unlock();
    static_cast<void>(responseToResultOrThrow(refusal, kSubscriptionsListenMethod));
  }

  throw std::runtime_error(start->failure.value_or(std::string("subscriptions/listen stream closed before it was acknowledged")));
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
