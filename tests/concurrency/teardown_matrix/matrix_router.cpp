// Teardown matrix: bare router cells (.mydocs/plans/plan-concurrency-model.md, section 9.2).
//
// Object "router": a bare mcp::jsonrpc::Router with dedicated (lazily created) pools,
// an outbound sender standing in for a silent peer, and an error reporter.
//
// "stop": today's Router has no stop(). Its owners stop it with these two calls
// (Server::stop calls stopOutboundRequests, Client::stop calls abortAllInFlightRequests
// and stopTimeoutWorker), so the matrix uses stopOutboundRequests() followed by
// stopTimeoutWorker(): it refuses new outbound requests as well.
// "drop": the last std::shared_ptr<Router> is released and ~Router runs.
//
// Every user callback (outbound sender, request and notification handlers, progress
// callback, error reporter) increments the cell's callback counter on entry.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

#include "matrix.hpp"

#include <mcp/jsonrpc/all.hpp>
#include <mcp/jsonrpc/router.hpp>
#include <mcp/sdk/error_reporter.hpp>

namespace
{

namespace jsonrpc = mcp::jsonrpc;
using cm_matrix::Cell;
using cm_matrix::CellOutcome;
using cm_matrix::CellProbe;
using cm_matrix::Clock;

constexpr std::int64_t kSilentRequestId = 1;
constexpr std::int64_t kProgressRequestId = 2;
constexpr std::int64_t kCallbackRequestId = 3;
constexpr std::int64_t kPendingInboundRequestId = 11;
constexpr std::int64_t kOriginInboundRequestId = 12;
constexpr std::string_view kSilentMethod = "cm/silent";
constexpr std::string_view kPendingMethod = "cm/pending";
constexpr std::string_view kStopMethod = "cm/stop";
constexpr std::string_view kProgressToken = "cm-matrix-progress";
constexpr double kFirstProgress = 0.25;
constexpr double kLateProgress = 0.75;

auto makeRequest(std::int64_t id, std::string_view method) -> jsonrpc::Request
{
  jsonrpc::Request request;
  request.id = id;
  request.method = std::string(method);
  request.params = jsonrpc::JsonValue::object();
  return request;
}

auto makeProgressRequest() -> jsonrpc::Request
{
  jsonrpc::Request request = makeRequest(kProgressRequestId, kSilentMethod);
  (*request.params)["_meta"] = jsonrpc::JsonValue::object();
  (*request.params)["_meta"]["progressToken"] = std::string(kProgressToken);
  return request;
}

auto makeNotification(std::string_view method) -> jsonrpc::Notification
{
  jsonrpc::Notification notification;
  notification.method = std::string(method);
  notification.params = jsonrpc::JsonValue::object();
  return notification;
}

auto makeProgressNotification(double progress) -> jsonrpc::Notification
{
  jsonrpc::Notification notification = makeNotification("notifications/progress");
  (*notification.params)["progressToken"] = std::string(kProgressToken);
  (*notification.params)["progress"] = progress;
  return notification;
}

auto makeSuccess(std::int64_t id) -> jsonrpc::Response
{
  jsonrpc::SuccessResponse success;
  success.id = id;
  success.result = jsonrpc::JsonValue::object();
  return jsonrpc::Response {success};
}

auto makeReadyResponse(std::int64_t id) -> std::future<jsonrpc::Response>
{
  std::promise<jsonrpc::Response> promise;
  promise.set_value(makeSuccess(id));
  return promise.get_future();
}

auto isReady(const std::shared_future<jsonrpc::Response> &future) -> bool
{
  return future.wait_for(std::chrono::seconds {0}) == std::future_status::ready;
}

auto stopRouter(jsonrpc::Router &router) -> void
{
  router.stop("teardown matrix: stop");
}

enum class HandleSlot
{
  kPrimary,
  kSecondary,
};

/// The owners of the router. The cell's threads use a raw pointer; "drop" releases these and ~Router runs with the last one.
class RouterHandles
{
public:
  explicit RouterHandles(std::shared_ptr<jsonrpc::Router> router)
    : primary_(std::move(router))
  {
  }

  /// Gives the router a second owner (two-origins-at-once with "drop": each origin releases one).
  auto addSecondOwner() -> void
  {
    const std::scoped_lock lock(mutex_);
    secondary_ = primary_;
  }

  /// Releases one owner outside the lock, so ~Router never runs under it.
  auto release(HandleSlot slot) -> void
  {
    std::shared_ptr<jsonrpc::Router> released;
    {
      const std::scoped_lock lock(mutex_);
      released = std::move(slot == HandleSlot::kPrimary ? primary_ : secondary_);
    }
    released.reset();
  }

  auto releaseAll() -> void
  {
    release(HandleSlot::kSecondary);
    release(HandleSlot::kPrimary);
  }

private:
  std::mutex mutex_;
  std::shared_ptr<jsonrpc::Router> primary_;
  std::shared_ptr<jsonrpc::Router> secondary_;
};

/// State shared by the cell's threads and the callbacks registered in the router.
struct RouterRig
{
  RouterRig(Cell rigCell, CellProbe rigProbe, const std::shared_ptr<jsonrpc::Router> &owned)
    : cell(std::move(rigCell))
    , probe(std::move(rigProbe))
    , router(owned.get())
    , handles(owned)
    , pendingHandlerFuture(pendingHandlerPromise.get_future())
  {
  }

  Cell cell;
  CellProbe probe;
  /// Valid until the last handle is released; never used after a "drop".
  jsonrpc::Router *router;
  RouterHandles handles;
  std::promise<jsonrpc::Response> pendingHandlerPromise;
  std::future<jsonrpc::Response> pendingHandlerFuture;
  std::shared_ptr<cm_matrix::Rendezvous> rendezvous;
  /// The armed timeout fired before the stop: the cell did not reach its state.
  std::atomic<bool> cancelSentBeforeStop {false};
};

/// The stop origin: stop() or drop, then report the return to the probe on this same thread.
auto fireStop(RouterRig &rig, std::string_view origin, HandleSlot slot) -> void
{
  if (rig.rendezvous && !rig.rendezvous->arriveAndWait(cm_matrix::kHangLimit))
  {
    rig.probe.setupProblem("the two stop origins did not meet within the hang limit");
  }

  const Clock::time_point started = Clock::now();
  if (rig.cell.drops())
  {
    rig.handles.release(slot);
  }
  else
  {
    stopRouter(*rig.router);
  }
  rig.probe.stopReturned(origin, started);
}

auto registerCallbacks(const std::shared_ptr<RouterRig> &rig) -> void
{
  const std::shared_ptr<cm_matrix::CallbackCounter> counter = rig->probe.counter();

  rig->router->setOutboundMessageSender(
    [counter, rig](const jsonrpc::RequestContext &, const jsonrpc::Message &message) -> void
    {
      const auto *notification = std::get_if<jsonrpc::Notification>(&message);
      if (notification != nullptr && notification->method == "notifications/cancelled" && !counter->fenced())
      {
        rig->cancelSentBeforeStop = true;
      }
      counter->hit("outbound sender");
    });

  rig->router->registerRequestHandler(std::string(kPendingMethod),
                                      [counter, rig](const jsonrpc::RequestContext &, const jsonrpc::Request &) -> std::future<jsonrpc::Response>
                                      {
                                        counter->hit("request handler cm/pending");
                                        return std::move(rig->pendingHandlerFuture);
                                      });

  rig->router->registerRequestHandler(std::string(kStopMethod),
                                      [counter, rig](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                      {
                                        counter->hit("request handler cm/stop");
                                        fireStop(*rig, cm_matrix::kOriginRequestHandler, HandleSlot::kPrimary);
                                        return makeReadyResponse(std::get<std::int64_t>(request.id));
                                      });

  rig->router->registerNotificationHandler(std::string(kStopMethod),
                                           [counter, rig](const jsonrpc::RequestContext &, const jsonrpc::Notification &) -> void
                                           {
                                             counter->hit("notification handler cm/stop");
                                             const bool second = rig->cell.origin == cm_matrix::kOriginTwoOriginsAtOnce;
                                             fireStop(*rig, cm_matrix::kOriginNotificationHandler, second ? HandleSlot::kSecondary : HandleSlot::kPrimary);
                                           });
}

auto routerApplicability(const Cell &cell) -> std::optional<std::string>
{
  if (cell.state == cm_matrix::kStateSubscriptionOpen)
  {
    return "a bare Router has no subscriptions; resources/subscribe and subscriptions/listen live in Client and Server";
  }
  if (cell.state == cm_matrix::kStateLiveSseOpen)
  {
    return "a bare Router has no transport; SSE streams belong to the HTTP client and server";
  }
  if (cell.state == cm_matrix::kStateGetListenBackoff)
  {
    return "a bare Router has no transport; the GET listen loop belongs to the HTTP client transport";
  }
  if (cell.state == cm_matrix::kStateDiscoverProbePending)
  {
    return "a bare Router has no discover probe; protocol-mode discovery belongs to Client";
  }
  if (cell.state == cm_matrix::kStateDeferredTokenVerificationPending)
  {
    return "a bare Router does no authorization; token verification belongs to the HTTP server";
  }
  if (cell.state == cm_matrix::kStateTaskRunning || cell.state == cm_matrix::kStateTaskAwaitingInput)
  {
    return "a bare Router has no task store and no task workers; tasks belong to Server";
  }
  if (cell.origin == cm_matrix::kOriginSubscriptionCallback)
  {
    return "a bare Router has no subscription event or stream-end callback";
  }
  if (cell.origin == cm_matrix::kOriginTokenProviderOrVerifier)
  {
    return "a bare Router has no token provider and no token verifier";
  }
  if (cell.origin == cm_matrix::kOriginTaskWorkFunction)
  {
    return "a bare Router runs no task work function";
  }
  return std::nullopt;
}

auto runRouterCell(const Cell &cell) -> CellOutcome
{
  if (const std::optional<std::string> reason = routerApplicability(cell); reason.has_value())
  {
    return cm_matrix::notImplemented(cell, "not applicable: " + *reason);
  }

  const bool twoOrigins = cell.origin == cm_matrix::kOriginTwoOriginsAtOnce;
  // Two origins that drop each release one of two owners; only the last release destroys the router, so only it is judged.
  const CellProbe probe(cell, twoOrigins ? 2U : 1U, twoOrigins && cell.drops() ? cm_matrix::StopJudgement::kLastReturn : cm_matrix::StopJudgement::kEachReturn);
  const std::shared_ptr<cm_matrix::CallbackCounter> counter = probe.counter();

  jsonrpc::RouterOptions options;
  options.errorReporter = [counter](const mcp::sdk::ErrorEvent &event) -> void { counter->hit("error reporter: " + std::string(event.component())); };

  std::shared_ptr<jsonrpc::Router> owned = std::make_shared<jsonrpc::Router>(std::move(options));
  const auto rig = std::make_shared<RouterRig>(cell, probe, owned);
  owned.reset();  // From here on only rig->handles own the router.
  registerCallbacks(rig);

  const jsonrpc::RequestContext context;
  std::optional<Clock::time_point> timeoutDue;
  std::optional<std::shared_future<jsonrpc::Response>> silentRequest;
  std::optional<std::shared_future<jsonrpc::Response>> pendingInbound;
  std::optional<std::shared_future<jsonrpc::Response>> progressRequest;

  // The pending state.
  if (cell.state == cm_matrix::kStateRequestInFlight || cell.state == cm_matrix::kStateRequestInFlightWithTimeout)
  {
    jsonrpc::OutboundRequestOptions requestOptions;
    if (cell.state == cm_matrix::kStateRequestInFlightWithTimeout)
    {
      requestOptions.timeout = cm_matrix::kArmedTimeout;
      timeoutDue = Clock::now() + cm_matrix::kArmedTimeout;
    }
    silentRequest = rig->router->sendRequest(context, makeRequest(kSilentRequestId, kSilentMethod), requestOptions).share();
    probe.expectReadyAtStop("outbound request to the silent peer", *silentRequest);
  }

  if (cell.state == cm_matrix::kStateLegacyHandlerFuturePending)
  {
    pendingInbound = rig->router->dispatchRequest(context, makeRequest(kPendingInboundRequestId, kPendingMethod)).share();
    probe.expectReadyAtStop("inbound request whose legacy handler future is pending", *pendingInbound);
  }

  // The machinery of the origin that has to exist before it fires.
  if (cell.origin == cm_matrix::kOriginProgressCallback)
  {
    jsonrpc::OutboundRequestOptions requestOptions;
    requestOptions.onProgress = [counter, rig](const jsonrpc::RequestContext &, const jsonrpc::ProgressUpdate &) -> void
    {
      counter->hit("progress callback");
      fireStop(*rig, cm_matrix::kOriginProgressCallback, HandleSlot::kPrimary);
    };
    progressRequest = rig->router->sendRequest(context, makeProgressRequest(), requestOptions).share();
    probe.expectReadyAtStop("outbound request whose progress callback stops", *progressRequest);
  }
  if (cell.origin == cm_matrix::kOriginResponseCallback)
  {
    rig->router->sendRequest(context,
                             makeRequest(kCallbackRequestId, kSilentMethod),
                             jsonrpc::OutboundRequestOptions {},
                             [counter, rig](const jsonrpc::Response &) -> void
                             {
                               counter->hit("response callback");
                               fireStop(*rig, cm_matrix::kOriginResponseCallback, HandleSlot::kPrimary);
                             });
  }

  if (twoOrigins)
  {
    rig->rendezvous = std::make_shared<cm_matrix::Rendezvous>(2U);
    if (cell.drops())
    {
      rig->handles.addSecondOwner();
    }
  }

  // The state must still hold when the origin fires.
  if (silentRequest.has_value() && isReady(*silentRequest))
  {
    probe.setupProblem("the request to the silent peer completed before the stop (did the armed timeout fire early?)");
  }
  if (pendingInbound.has_value() && isReady(*pendingInbound))
  {
    probe.setupProblem("the inbound request completed before its handler future was released");
  }
  if (progressRequest.has_value() && isReady(*progressRequest))
  {
    probe.setupProblem("the progress request completed before its progress callback ran");
  }

  // The stop origin.
  if (cell.origin == cm_matrix::kOriginExternalThread)
  {
    const bool returned = cm_support::completesWithin(cm_matrix::kHangLimit, [rig]() -> void { fireStop(*rig, cm_matrix::kOriginExternalThread, HandleSlot::kPrimary); });
    if (!returned)
    {
      cm_matrix::abandonHang(cell, "the stop on the external thread did not return");
    }
  }
  else
  {
    // A transport thread delivers the message whose callback is the origin, as an I/O thread would.
    auto transportDone = std::make_shared<std::promise<void>>();
    std::future<void> transportFinished = transportDone->get_future();
    std::thread transport(
      [rig, probe, transportDone, origin = cell.origin, &context]() -> void
      {
        jsonrpc::Router *const router = rig->router;
        if (origin == cm_matrix::kOriginRequestHandler)
        {
          const std::shared_future<jsonrpc::Response> own = router->dispatchRequest(context, makeRequest(kOriginInboundRequestId, kStopMethod)).share();
          probe.expectReadyAfterFrame("inbound request whose handler stops", own);
        }
        else if (origin == cm_matrix::kOriginProgressCallback)
        {
          router->dispatchNotification(context, makeProgressNotification(kFirstProgress));
        }
        else if (origin == cm_matrix::kOriginResponseCallback)
        {
          static_cast<void>(router->dispatchResponse(context, makeSuccess(kCallbackRequestId)));
        }
        else
        {
          router->dispatchNotification(context, makeNotification(kStopMethod));
        }
        transportDone->set_value();
      });

    std::thread external;
    if (twoOrigins)
    {
      external = std::thread([rig]() -> void { fireStop(*rig, cm_matrix::kOriginExternalThread, HandleSlot::kPrimary); });
    }

    if (!probe.waitForStops(cm_matrix::kHangLimit))
    {
      cm_matrix::abandonHang(cell, "the stop did not return on every origin");
    }
    if (transportFinished.wait_for(cm_matrix::kHangLimit) != std::future_status::ready)
    {
      cm_matrix::abandonHang(cell, "the transport thread did not leave the dispatch after the stop");
    }
    transport.join();
    if (external.joinable())
    {
      external.join();
    }
  }

  // Release what was pending.
  if (pendingInbound.has_value())
  {
    rig->pendingHandlerPromise.set_value(makeSuccess(kPendingInboundRequestId));
  }

  // Let it quiesce: past the armed timeout, so a timer that survived the stop fires inside the window
  // (the late answer below would cancel it, so it comes after the window).
  probe.quiesceUntil(timeoutDue.has_value() ? *timeoutDue + cm_matrix::kQuiesceWindow : Clock::now());
  if (rig->cancelSentBeforeStop)
  {
    probe.setupProblem("the armed timeout fired before the stop (the router sent notifications/cancelled)");
  }

  // After a stop the silent peer answers late; nothing may start. The router dispatches these inline.
  if (!cell.drops())
  {
    if (silentRequest.has_value())
    {
      static_cast<void>(rig->router->dispatchResponse(context, makeSuccess(kSilentRequestId)));
    }
    if (progressRequest.has_value())
    {
      rig->router->dispatchNotification(context, makeProgressNotification(kLateProgress));
      static_cast<void>(rig->router->dispatchResponse(context, makeSuccess(kProgressRequestId)));
    }
  }

  if (!cell.drops())
  {
    const bool destroyed = cm_support::completesWithin(cm_matrix::kHangLimit, [rig]() -> void { rig->handles.releaseAll(); });
    if (!destroyed)
    {
      cm_matrix::abandonHang(cell, "destroying the router after the stop did not return");
    }
  }
  probe.released();

  return probe.finish();
}

[[maybe_unused]] const bool kRouterRegistered = cm_matrix::registerObject(std::string(cm_matrix::kObjectRouter), &routerApplicability, &runRouterCell);

}  // namespace
