// Acceptance tests for package RTR: strand-confined Router model
// (.mydocs/plans/plan-concurrency-model.md, sections 6.6 and 8.6;
// registry tests/extensions/registry/cm_planned.json, scenarios CM-P-030..CM-N-038).

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/client/client.hpp>
#include <mcp/detail/completion.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/server/all.hpp>

#if defined(MCP_SDK_ENABLE_SKILLS)
#  include <mcp/ext/skills/skill_catalog.hpp>
#  include <mcp/ext/skills/skills_server.hpp>
#endif

namespace
{

using mcp::jsonrpc::ErrorResponse;
using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Message;
using mcp::jsonrpc::Notification;
using mcp::jsonrpc::OutboundRequestOptions;
using mcp::jsonrpc::ProgressUpdate;
using mcp::jsonrpc::Request;
using mcp::jsonrpc::RequestContext;
using mcp::jsonrpc::RequestId;
using mcp::jsonrpc::Responder;
using mcp::jsonrpc::Response;
using mcp::jsonrpc::Router;
using mcp::jsonrpc::RouterOptions;
using mcp::jsonrpc::SuccessResponse;

constexpr std::chrono::milliseconds kBound {5000};

auto makeRequest(std::int64_t id, std::string method) -> Request
{
  Request req;
  req.id = id;
  req.method = std::move(method);
  req.params = JsonValue::object();
  return req;
}

auto makeSuccess(const RequestId &id, std::int64_t marker = 0) -> Response
{
  SuccessResponse ok;
  ok.id = id;
  ok.result = JsonValue::object();
  ok.result["marker"] = marker;
  return Response {std::move(ok)};
}

auto errorMessageOf(const Response &response) -> std::string
{
  if (const auto *err = std::get_if<ErrorResponse>(&response))
  {
    return err->error.message;
  }
  return {};
}

template<typename InnerExecutor>
class CountingExecutor
{
public:
  CountingExecutor(InnerExecutor inner, std::shared_ptr<std::atomic<std::size_t>> count) noexcept
    : inner_(std::move(inner))
    , count_(std::move(count))
  {
  }

  template<typename Property>
  auto query(const Property &prop) const noexcept(boost::asio::is_nothrow_query<const InnerExecutor &, Property>::value)
    -> std::enable_if_t<boost::asio::can_query<const InnerExecutor &, Property>::value, boost::asio::query_result_t<const InnerExecutor &, Property>>
  {
    return boost::asio::query(inner_, prop);
  }

  template<typename Property>
  auto require(const Property &prop) const -> std::enable_if_t<boost::asio::can_require<const InnerExecutor &, Property>::value,
                                                               CountingExecutor<std::decay_t<boost::asio::require_result_t<const InnerExecutor &, Property>>>>
  {
    using NextInner = std::decay_t<boost::asio::require_result_t<const InnerExecutor &, Property>>;
    return CountingExecutor<NextInner>(boost::asio::require(inner_, prop), count_);
  }

  template<typename Property>
  auto prefer(const Property &prop) const -> std::enable_if_t<boost::asio::can_prefer<const InnerExecutor &, Property>::value,
                                                              CountingExecutor<std::decay_t<boost::asio::prefer_result_t<const InnerExecutor &, Property>>>>
  {
    using NextInner = std::decay_t<boost::asio::prefer_result_t<const InnerExecutor &, Property>>;
    return CountingExecutor<NextInner>(boost::asio::prefer(inner_, prop), count_);
  }

  template<typename Function>
  auto execute(Function &&workFn) const -> void
  {
    count_->fetch_add(1U, std::memory_order_acq_rel);
    inner_.execute(std::forward<Function>(workFn));
  }

  friend auto operator==(const CountingExecutor &lhs, const CountingExecutor &rhs) noexcept -> bool { return lhs.inner_ == rhs.inner_ && lhs.count_ == rhs.count_; }

  friend auto operator!=(const CountingExecutor &lhs, const CountingExecutor &rhs) noexcept -> bool { return !(lhs == rhs); }

private:
  InnerExecutor inner_;
  std::shared_ptr<std::atomic<std::size_t>> count_;
};

}  // namespace

TEST_CASE("router: 1000 concurrent inbound requests with async handlers complete on the runtime's threads only", "[concurrency][cm][router][CM-P-030]")
{
  mcp::runtime::RuntimeOptions rtOpts;
  rtOpts.ioThreads = 2;
  rtOpts.handlerThreads = 4;
  rtOpts.blockingThreads = 2;
  const auto rt = mcp::runtime::Runtime::create(rtOpts);

  RouterOptions opts;
  opts.runtime = rt;
  opts.maxConcurrentInFlightRequests = 2048;
  Router router(opts);

  struct DeferredBatch
  {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::pair<std::int64_t, Responder>> responders;
  };
  const auto batch = std::make_shared<DeferredBatch>();

  std::mutex threadIdsMutex;
  std::vector<std::thread::id> observedThreads;

  router.registerAsyncRequestHandler("cm/async",
                                     [batch, &threadIdsMutex, &observedThreads](const RequestContext &, const Request &request, Responder responder) -> void
                                     {
                                       const std::thread::id tid = std::this_thread::get_id();
                                       {
                                         const std::scoped_lock lock(threadIdsMutex);
                                         if (std::find(observedThreads.begin(), observedThreads.end(), tid) == observedThreads.end())
                                         {
                                           observedThreads.push_back(tid);
                                         }
                                       }
                                       const std::scoped_lock lock(batch->mutex);
                                       batch->responders.emplace_back(std::get<std::int64_t>(request.id), std::move(responder));
                                       if (batch->responders.size() == 1000U)
                                       {
                                         batch->cv.notify_all();
                                       }
                                     });

  constexpr std::int64_t kTotalRequests = 1000;
  std::atomic<std::size_t> completedCount {0};
  std::atomic<std::size_t> matchedMarkers {0};
  std::promise<void> allDonePromise;
  std::future<void> allDone = allDonePromise.get_future();

  const RequestContext context;
  for (std::int64_t id = 1; id <= kTotalRequests; ++id)
  {
    router.dispatchInbound(context,
                           makeRequest(id, "cm/async"),
                           mcp::detail::Completion<Response>(
                             [id, &completedCount, &matchedMarkers, &allDonePromise](mcp::detail::Completion<Response>::Result result) -> void
                             {
                               if (const auto *resp = std::get_if<Response>(&result))
                               {
                                 if (const auto *ok = std::get_if<SuccessResponse>(resp))
                                 {
                                   if (ok->result["marker"].as<std::int64_t>() == id)
                                   {
                                     matchedMarkers.fetch_add(1U, std::memory_order_relaxed);
                                   }
                                 }
                               }
                               if (completedCount.fetch_add(1U, std::memory_order_acq_rel) + 1U == static_cast<std::size_t>(kTotalRequests))
                               {
                                 allDonePromise.set_value();
                               }
                             }));
  }

  std::vector<std::pair<std::int64_t, Responder>> parked;
  {
    std::unique_lock<std::mutex> lock(batch->mutex);
    REQUIRE(batch->cv.wait_for(lock, kBound, [&batch]() -> bool { return batch->responders.size() == 1000U; }));
    parked = std::move(batch->responders);
  }

  {
    const std::scoped_lock lock(threadIdsMutex);
    // Handlers run exclusively on the 4 handlerThreads of `rt` — never spawning per-request threads.
    REQUIRE(observedThreads.size() <= rtOpts.handlerThreads);
  }

  for (auto &entry : parked)
  {
    REQUIRE(entry.second.respond(makeSuccess(RequestId {entry.first}, entry.first)));
  }

  REQUIRE(allDone.wait_for(kBound) == std::future_status::ready);
  REQUIRE(completedCount.load() == 1000U);
  REQUIRE(matchedMarkers.load() == 1000U);
}

TEST_CASE("router: pending legacy handler futures do not delay a request with an async handler", "[concurrency][cm][router][CM-P-031]")
{
  mcp::runtime::RuntimeOptions rtOpts;
  rtOpts.ioThreads = 2;
  rtOpts.handlerThreads = 4;
  rtOpts.blockingThreads = 8;
  const auto rt = mcp::runtime::Runtime::create(rtOpts);

  RouterOptions opts;
  opts.runtime = rt;
  Router router(opts);

  // Saturate all 8 blocking threads plus 8 queued legacy futures (16 total).
  constexpr std::int64_t kLegacyPending = 16;
  std::vector<std::promise<Response>> legacyPromises(static_cast<std::size_t>(kLegacyPending));
  std::atomic<std::size_t> legacyEntered {0};

  router.registerRequestHandler("cm/legacy-slow",
                                [&legacyPromises, &legacyEntered](const RequestContext &, const Request &request) -> std::future<Response>
                                {
                                  const auto index = static_cast<std::size_t>(std::get<std::int64_t>(request.id) - 1);
                                  legacyEntered.fetch_add(1U, std::memory_order_acq_rel);
                                  return legacyPromises[index].get_future();
                                });

  router.registerAsyncRequestHandler(
    "ping", [](const RequestContext &, const Request &request, Responder responder) -> void { static_cast<void>(responder.respond(makeSuccess(request.id, 42))); });

  const RequestContext context;
  std::vector<std::future<Response>> slowFutures;
  for (std::int64_t id = 1; id <= kLegacyPending; ++id)
  {
    slowFutures.push_back(router.dispatchRequest(context, makeRequest(id, "cm/legacy-slow")));
  }
  REQUIRE(legacyEntered.load() == static_cast<std::size_t>(kLegacyPending));

  std::promise<Response> asyncPingPromise;
  std::future<Response> asyncPingFuture = asyncPingPromise.get_future();
  router.dispatchInbound(context,
                         makeRequest(100, "ping"),
                         mcp::detail::Completion<Response>([&asyncPingPromise](mcp::detail::Completion<Response>::Result result) -> void
                                                           { asyncPingPromise.set_value(std::move(std::get<Response>(result))); }));

  const bool answeredWhileLegacyBlocked = asyncPingFuture.wait_for(kBound) == std::future_status::ready;

  for (std::int64_t id = 1; id <= kLegacyPending; ++id)
  {
    legacyPromises[static_cast<std::size_t>(id - 1)].set_value(makeSuccess(RequestId {id}, id));
  }

  REQUIRE(answeredWhileLegacyBlocked);
  const Response pingResp = asyncPingFuture.get();
  REQUIRE(std::holds_alternative<SuccessResponse>(pingResp));

  for (auto &fut : slowFutures)
  {
    REQUIRE(fut.wait_for(kBound) == std::future_status::ready);
    REQUIRE(std::holds_alternative<SuccessResponse>(fut.get()));
  }
}

TEST_CASE("router: a timeout completes the future and sends the cancel while the original send is in progress", "[concurrency][cm][router][CM-P-032]")
{
  struct SendGate
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool originalSendEntered = false;
    bool releaseOriginalSend = false;
    bool cancelNotificationSent = false;
    std::size_t totalCancels = 0;
  };
  const auto gate = std::make_shared<SendGate>();

  Router router;
  router.setOutboundMessageSender(
    [gate](const RequestContext &, const Message &message) -> void
    {
      if (const auto *req = std::get_if<Request>(&message))
      {
        if (req->id == RequestId {std::int64_t {1}})
        {
          std::unique_lock<std::mutex> lock(gate->mutex);
          gate->originalSendEntered = true;
          gate->cv.notify_all();
          gate->cv.wait(lock, [&gate]() -> bool { return gate->releaseOriginalSend; });
        }
        return;
      }

      if (const auto *notif = std::get_if<Notification>(&message))
      {
        if (notif->method == "notifications/cancelled")
        {
          const std::scoped_lock lock(gate->mutex);
          gate->cancelNotificationSent = true;
          ++gate->totalCancels;
          gate->cv.notify_all();
        }
      }
    });

  OutboundRequestOptions timedOpts;
  timedOpts.timeout = std::chrono::milliseconds {40};

  std::promise<Response> callbackResponsePromise;
  std::future<Response> callbackResponseFuture = callbackResponsePromise.get_future();

  router.sendRequest(RequestContext {},
                     makeRequest(1, "cm/blocked-send"),
                     timedOpts,
                     [&callbackResponsePromise](Response response) -> void { callbackResponsePromise.set_value(std::move(response)); });

  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, kBound, [&gate]() -> bool { return gate->originalSendEntered; }));
  }

  // While the original send is STILL blocked in OutboundMessageSender:
  // (1) the response callback completes with "Request timed out.", and
  // (2) notifications/cancelled is delivered on the wire!
  REQUIRE(callbackResponseFuture.wait_for(kBound) == std::future_status::ready);
  REQUIRE(errorMessageOf(callbackResponseFuture.get()) == "Request timed out.");

  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, kBound, [&gate]() -> bool { return gate->cancelNotificationSent; }));
    gate->releaseOriginalSend = true;
    gate->cv.notify_all();
  }

  // F1-10 replacement (retired F1-P-973): a subsequent request after an earlier timeout (and after
  // stopping a sibling router from inside its cancel send) still times out and sends cancel.
  Router ephemeralRouter;
  ephemeralRouter.setOutboundMessageSender(
    [&ephemeralRouter](const RequestContext &, const Message &message) -> void
    {
      if (std::holds_alternative<Notification>(message))
      {
        ephemeralRouter.stop("stopped inside cancel send");
      }
    });
  std::future<Response> ephemeralTimedOut = ephemeralRouter.sendRequest(RequestContext {}, makeRequest(10, "cm/ephemeral"), timedOpts);
  REQUIRE(ephemeralTimedOut.wait_for(kBound) == std::future_status::ready);
  REQUIRE(errorMessageOf(ephemeralTimedOut.get()) == "Request timed out.");

  std::future<Response> secondTimedOut = router.sendRequest(RequestContext {}, makeRequest(2, "cm/subsequent-timeout"), timedOpts);
  REQUIRE(secondTimedOut.wait_for(kBound) == std::future_status::ready);
  REQUIRE(errorMessageOf(secondTimedOut.get()) == "Request timed out.");

  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, kBound, [&gate]() -> bool { return gate->totalCancels >= 2U; }));
  }
}

TEST_CASE("router: every sendRequest future is ready after stop", "[concurrency][cm][router][CM-P-033]")
{
  SECTION("Threaded runtime")
  {
    Router router;
    router.setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

    std::vector<std::future<Response>> futures;
    for (std::int64_t id = 1; id <= 32; ++id)
    {
      OutboundRequestOptions opts;
      if ((id % 2) == 0)
      {
        opts.timeout = std::chrono::seconds {60};
      }
      futures.push_back(router.sendRequest(RequestContext {}, makeRequest(id, "cm/pending"), opts));
    }

    router.stop("stopped for CM-P-033");

    for (auto &fut : futures)
    {
      REQUIRE(fut.wait_for(std::chrono::milliseconds {0}) == std::future_status::ready);
      REQUIRE(errorMessageOf(fut.get()) == "stopped for CM-P-033");
    }
  }

  SECTION("Manual runtime")
  {
    const auto manualRt = mcp::runtime::Runtime::manual();
    RouterOptions routerOpts;
    routerOpts.runtime = manualRt;
    Router router(routerOpts);
    router.setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

    std::future<Response> beforePoll = router.sendRequest(RequestContext {}, makeRequest(1, "cm/manual-a"));
    std::future<Response> afterPoll = router.sendRequest(RequestContext {}, makeRequest(2, "cm/manual-b"));
    REQUIRE(manualRt->runOne() == 1U);  // admits only the first request before stop()

    router.stop("manual stop");
    static_cast<void>(manualRt->poll());

    REQUIRE(beforePoll.wait_for(std::chrono::milliseconds {0}) == std::future_status::ready);
    REQUIRE(afterPoll.wait_for(std::chrono::milliseconds {0}) == std::future_status::ready);
    REQUIRE_FALSE(errorMessageOf(beforePoll.get()).empty());
    REQUIRE_FALSE(errorMessageOf(afterPoll.get()).empty());
  }

  SECTION("Manual runtime stepwise k = 0..N across stop and drop")
  {
    auto setupScenario = [](const std::shared_ptr<mcp::runtime::Runtime> &rt,
                            std::atomic<std::size_t> &callbackHits,
                            std::shared_ptr<bool> &cbDelivered,
                            std::vector<std::shared_future<Response>> &futures,
                            std::shared_ptr<std::optional<Responder>> &heldResponder) -> std::shared_ptr<Router>
    {
      RouterOptions opts;
      opts.runtime = rt;
      auto rtr = std::make_shared<Router>(opts);
      rtr->setOutboundMessageSender([&callbackHits](const RequestContext &, const Message &) -> void { callbackHits.fetch_add(1U, std::memory_order_acq_rel); });
      rtr->registerAsyncRequestHandler("cm/async",
                                       [&callbackHits](const RequestContext &, const Request &req, Responder responder) -> void
                                       {
                                         callbackHits.fetch_add(1U, std::memory_order_acq_rel);
                                         static_cast<void>(responder.respond(makeSuccess(req.id, 1)));
                                       });
      heldResponder = std::make_shared<std::optional<Responder>>();
      rtr->registerAsyncRequestHandler("cm/async-pending",
                                       [&callbackHits, heldResponder](const RequestContext &, const Request &, Responder responder) -> void
                                       {
                                         callbackHits.fetch_add(1U, std::memory_order_acq_rel);
                                         heldResponder->emplace(std::move(responder));
                                       });

      futures.push_back(rtr->sendRequest(RequestContext {}, makeRequest(1, "cm/out")).share());
      OutboundRequestOptions timed;
      timed.timeout = std::chrono::seconds {60};
      futures.push_back(rtr->sendRequest(RequestContext {}, makeRequest(2, "cm/out-timed"), timed).share());
      rtr->sendRequest(RequestContext {},
                       makeRequest(3, "cm/out-cb"),
                       OutboundRequestOptions {},
                       [&callbackHits, cbDelivered](const Response &) -> void
                       {
                         callbackHits.fetch_add(1U, std::memory_order_acq_rel);
                         *cbDelivered = true;
                       });
      futures.push_back(rtr->dispatchRequest(RequestContext {}, makeRequest(10, "cm/async")).share());
      futures.push_back(rtr->dispatchRequest(RequestContext {}, makeRequest(11, "cm/async-pending")).share());
      return rtr;
    };

    // Count N steps on a dry run without stopping.
    std::size_t totalSteps = 0;
    {
      const auto countRt = mcp::runtime::Runtime::manual();
      std::atomic<std::size_t> hits {0};
      auto cbDone = std::make_shared<bool>(false);
      std::vector<std::shared_future<Response>> dryFutures;
      std::shared_ptr<std::optional<Responder>> heldResponder;
      auto rtr = setupScenario(countRt, hits, cbDone, dryFutures, heldResponder);
      while (countRt->runOne() > 0U)
      {
        ++totalSteps;
      }
      rtr->stop("cleanup");
    }
    REQUIRE(totalSteps > 0U);

    for (const bool dropHandle : {false, true})
    {
      for (std::size_t stepK = 0; stepK <= totalSteps; ++stepK)
      {
        const auto manualRt = mcp::runtime::Runtime::manual();
        std::atomic<std::size_t> callbackHits {0};
        auto cbDone = std::make_shared<bool>(false);
        std::vector<std::shared_future<Response>> futures;
        std::shared_ptr<std::optional<Responder>> heldResponder;
        auto rtr = setupScenario(manualRt, callbackHits, cbDone, futures, heldResponder);

        for (std::size_t i = 0; i < stepK; ++i)
        {
          if (manualRt->runOne() == 0U)
          {
            break;
          }
        }

        if (dropHandle)
        {
          rtr.reset();
        }
        else
        {
          rtr->stop("stepwise stop");
        }

        const std::size_t hitsAtStopReturn = callbackHits.load(std::memory_order_acquire);
        REQUIRE(*cbDone);
        for (const auto &fut : futures)
        {
          REQUIRE(fut.wait_for(std::chrono::milliseconds {0}) == std::future_status::ready);
        }

        static_cast<void>(manualRt->poll());
        REQUIRE(callbackHits.load(std::memory_order_acquire) == hitsAtStopReturn);
      }
    }
  }
}

TEST_CASE("router: a request sent after stop writes nothing and holds the stop error", "[concurrency][cm][router][CM-N-034]")
{
  std::atomic<std::size_t> sentMessages {0};
  Router router;
  router.setOutboundMessageSender([&sentMessages](const RequestContext &, const Message &) -> void { sentMessages.fetch_add(1U, std::memory_order_acq_rel); });

  router.stop("router closed");

  std::future<Response> fut = router.sendRequest(RequestContext {}, makeRequest(1, "cm/after-stop"));
  REQUIRE(fut.wait_for(std::chrono::milliseconds {0}) == std::future_status::ready);
  REQUIRE(errorMessageOf(fut.get()) == "router closed");
  REQUIRE(sentMessages.load() == 0U);

  std::promise<Response> cbPromise;
  std::future<Response> cbFuture = cbPromise.get_future();
  router.sendRequest(
    RequestContext {}, makeRequest(2, "cm/after-stop-cb"), OutboundRequestOptions {}, [&cbPromise](Response resp) -> void { cbPromise.set_value(std::move(resp)); });
  REQUIRE(cbFuture.wait_for(kBound) == std::future_status::ready);
  REQUIRE(errorMessageOf(cbFuture.get()) == "router closed");
  REQUIRE(sentMessages.load() == 0U);
}

TEST_CASE("router: a response for an unknown id completes nothing", "[concurrency][cm][router][CM-N-035]")
{
  Router router;
  router.setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

  std::future<Response> inFlight = router.sendRequest(RequestContext {}, makeRequest(1, "cm/waiting"));
  REQUIRE_FALSE(router.dispatchResponse(RequestContext {}, makeSuccess(RequestId {std::int64_t {999}})));
  REQUIRE(inFlight.wait_for(std::chrono::milliseconds {0}) != std::future_status::ready);

  router.stop();
  REQUIRE(inFlight.wait_for(kBound) == std::future_status::ready);
}

TEST_CASE("router: a responder used twice is refused", "[concurrency][cm][router][CM-N-036]")
{
  std::atomic<std::size_t> deliveries {0};
  std::optional<Response> delivered;

  Responder responder(RequestId {std::int64_t {7}},
                      [&deliveries, &delivered](Response response) -> void
                      {
                        deliveries.fetch_add(1U, std::memory_order_acq_rel);
                        delivered = std::move(response);
                      });

  REQUIRE(static_cast<bool>(responder));
  REQUIRE(responder.respond(makeSuccess(RequestId {std::int64_t {7}}, 11)));
  REQUIRE_FALSE(static_cast<bool>(responder));
  REQUIRE_FALSE(responder.respond(makeSuccess(RequestId {std::int64_t {7}}, 22)));

  Responder moved = std::move(responder);
  REQUIRE_FALSE(responder.respond(makeSuccess(RequestId {std::int64_t {7}}, 33)));
  REQUIRE_FALSE(moved.respond(makeSuccess(RequestId {std::int64_t {7}}, 44)));

  REQUIRE(deliveries.load() == 1U);
  REQUIRE(delivered.has_value());
  REQUIRE(std::get<SuccessResponse>(*delivered).result["marker"].as<std::int64_t>() == 11);
}

TEST_CASE("router: a cancelled request delivers no late response to its caller", "[concurrency][cm][router][CM-N-037]")
{
  Router router;
  router.setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

  std::atomic<std::size_t> callbackCount {0};
  std::atomic<std::size_t> progressCount {0};
  std::promise<Response> firstOutcomePromise;
  std::future<Response> firstOutcome = firstOutcomePromise.get_future();

  Request req = makeRequest(5, "cm/cancellable");
  (*req.params)["_meta"] = JsonValue::object();
  (*req.params)["_meta"]["progressToken"] = "tok-5";

  OutboundRequestOptions opts;
  opts.onProgress = [&progressCount](const RequestContext &, const ProgressUpdate &) -> void { progressCount.fetch_add(1U, std::memory_order_acq_rel); };

  router.sendRequest(RequestContext {},
                     std::move(req),
                     std::move(opts),
                     [&callbackCount, &firstOutcomePromise](Response resp) -> void
                     {
                       if (callbackCount.fetch_add(1U, std::memory_order_acq_rel) == 0U)
                       {
                         firstOutcomePromise.set_value(std::move(resp));
                       }
                     });

  REQUIRE(router.abortInFlightRequest(RequestId {std::int64_t {5}}, "cancelled by caller"));
  REQUIRE(firstOutcome.wait_for(kBound) == std::future_status::ready);
  REQUIRE(errorMessageOf(firstOutcome.get()) == "cancelled by caller");

  Notification lateProgress;
  lateProgress.method = "notifications/progress";
  lateProgress.params = JsonValue::object();
  (*lateProgress.params)["progressToken"] = "tok-5";
  (*lateProgress.params)["progress"] = 0.5;
  router.dispatchNotification(RequestContext {}, lateProgress);

  REQUIRE_FALSE(router.dispatchResponse(RequestContext {}, makeSuccess(RequestId {std::int64_t {5}}, 99)));
  REQUIRE(callbackCount.load() == 1U);
  REQUIRE(progressCount.load() == 0U);
}

TEST_CASE("router: no SDK-registered handler runs on the blocking executor", "[concurrency][cm][router][CM-N-038]")
{
  boost::asio::io_context ioCtx;
  boost::asio::io_context handlerCtx;
  boost::asio::io_context blockingCtx;
  auto ioGuard = boost::asio::make_work_guard(ioCtx);
  auto handlerGuard = boost::asio::make_work_guard(handlerCtx);
  auto blockingGuard = boost::asio::make_work_guard(blockingCtx);

  const auto blockingPosts = std::make_shared<std::atomic<std::size_t>>(0U);
  const auto rt = mcp::runtime::Runtime::adopt(ioCtx.get_executor(), handlerCtx.get_executor(), CountingExecutor(blockingCtx.get_executor(), blockingPosts));

  std::thread ioThread([&ioCtx]() -> void { ioCtx.run(); });
  std::thread handlerThread([&handlerCtx]() -> void { handlerCtx.run(); });
  std::thread blockingThread([&blockingCtx]() -> void { blockingCtx.run(); });

  {
    mcp::server::ServerConfiguration serverConfig;
    serverConfig.runtime = rt;
    mcp::lifecycle::session::ToolsCapability toolsCap;
    mcp::lifecycle::session::ResourcesCapability resourcesCap;
    mcp::lifecycle::session::PromptsCapability promptsCap;
    serverConfig.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, promptsCap, resourcesCap, toolsCap, std::nullopt, std::nullopt);
#if defined(MCP_SDK_ENABLE_SKILLS)
    mcp::ext::skills::SkillsServer skillsServer(mcp::ext::skills::SkillCatalog {});
    skillsServer.declare(serverConfig.capabilities);
#endif
    auto server = mcp::server::Server::create(std::move(serverConfig));

#if defined(MCP_SDK_ENABLE_SKILLS)
    skillsServer.attach(*server);
#endif

    Request init = makeRequest(1, "initialize");
    (*init.params)["protocolVersion"] = "2025-11-25";
    (*init.params)["capabilities"] = JsonValue::object();
#if defined(MCP_SDK_ENABLE_SKILLS)
    (*init.params)["capabilities"]["extensions"] = JsonValue::object();
    (*init.params)["capabilities"]["extensions"]["io.modelcontextprotocol/skills"] = JsonValue::object();
#endif
    (*init.params)["clientInfo"]["name"] = "cm-client";
    (*init.params)["clientInfo"]["version"] = "1.0.0";
    REQUIRE(std::holds_alternative<SuccessResponse>(server->handleRequest(RequestContext {}, init).get()));

    Notification initialized;
    initialized.method = "notifications/initialized";
    server->handleNotification(RequestContext {}, initialized);

    for (const char *method : {"ping", "tools/list", "resources/list", "prompts/list"})
    {
      static int64_t nextId = 10;
      const Response resp = server->handleRequest(RequestContext {}, makeRequest(++nextId, method)).get();
      REQUIRE(std::holds_alternative<SuccessResponse>(resp));
    }
#if defined(MCP_SDK_ENABLE_SKILLS)
    const Response skillsResp = server->handleRequest(RequestContext {}, makeRequest(50, "skills/list")).get();
    REQUIRE(std::holds_alternative<SuccessResponse>(skillsResp));
#endif

    mcp::lifecycle::session::SessionOptions clientOpts;
    clientOpts.runtime = rt;
    auto client = mcp::client::Client::create(std::move(clientOpts));
    const Response clientPing = client->handleRequest(RequestContext {}, makeRequest(99, "ping")).get();
    REQUIRE(std::holds_alternative<SuccessResponse>(clientPing));

    client->stop();
    server->stop();
  }

  ioGuard.reset();
  handlerGuard.reset();
  blockingGuard.reset();
  ioCtx.stop();
  handlerCtx.stop();
  blockingCtx.stop();
  ioThread.join();
  handlerThread.join();
  blockingThread.join();

  REQUIRE(blockingPosts->load() == 0U);
}
