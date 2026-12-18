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
#include <stdexcept>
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

#if MCP_SDK_ENABLE_SKILLS
#  include <mcp/ext/skills/skill_catalog.hpp>
#  include <mcp/ext/skills/skills_server.hpp>
#endif

namespace
{

struct ThrowingExec
{
  boost::asio::io_context::executor_type inner;
  std::shared_ptr<std::atomic<bool>> shouldThrow;
  std::shared_ptr<std::atomic<std::thread::id>> throwOnThread;

  auto query(boost::asio::execution::context_t c) const noexcept -> boost::asio::io_context & { return boost::asio::query(inner, c); }
  static constexpr auto query(boost::asio::execution::blocking_t) noexcept -> boost::asio::execution::blocking_t::never_t { return boost::asio::execution::blocking.never; }
  auto require(boost::asio::execution::blocking_t::never_t) const noexcept -> ThrowingExec { return *this; }
  // The context_as query and the identity preferences below exist for the
  // MSVC/C++17 fallback path: Asio's deduced traits are off there (asio
  // detail/config.hpp), so the free-dispatch fallback that resolved these in
  // deduced builds is not detected - the members must exist explicitly. They
  // return exactly what the fallback resolved to before (the context, and the
  // unchanged executor).
  auto query(boost::asio::execution::context_as_t<boost::asio::execution_context &> /*prop*/) const noexcept -> boost::asio::execution_context &
  {
    return query(boost::asio::execution::context_t {});
  }

  auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::blocking_t::possibly_t> /*prop*/) const noexcept -> ThrowingExec { return *this; }
  auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::tracked_t> /*prop*/) const noexcept -> ThrowingExec { return *this; }
  auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::untracked_t> /*prop*/) const noexcept -> ThrowingExec { return *this; }
  auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::fork_t> /*prop*/) const noexcept -> ThrowingExec { return *this; }
  auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::continuation_t> /*prop*/) const noexcept -> ThrowingExec { return *this; }

  template<typename Fn>
  auto execute(Fn &&fn) const -> void
  {
    if (shouldThrow && shouldThrow->load(std::memory_order_acquire) && throwOnThread && std::this_thread::get_id() == throwOnThread->load(std::memory_order_acquire))
    {
      throw std::runtime_error("injected post failure");
    }
    inner.execute(std::forward<Fn>(fn));
  }

  auto operator==(const ThrowingExec &o) const noexcept -> bool { return inner == o.inner && shouldThrow == o.shouldThrow && throwOnThread == o.throwOnThread; }
  auto operator!=(const ThrowingExec &o) const noexcept -> bool { return !(*this == o); }
};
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

namespace boost::asio::traits
{

// Fallback-path specializations for the two executors above (the documented
// pattern: Boost.Asio "Proposed Standard Executors", "Traits for Deducing
// Conformance to the Executor Concept"). Asio turns its expression-SFINAE trait
// deduction off on MSVC/C++17 (asio detail/config.hpp); there these types need
// explicit specializations or any_io_executor's constructor SFINAE-rejects them.
// The guards keep them out of the deduced builds (GCC, Clang, MSVC C++20).
// Each specialization mirrors exactly what the member it describes does.

#if !defined(BOOST_ASIO_HAS_DEDUCED_EXECUTE_MEMBER_TRAIT)
template<typename Function>
struct execute_member<ThrowingExec, Function>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef void result_type;
};

template<typename InnerExecutor, typename Function>
struct execute_member<CountingExecutor<InnerExecutor>, Function>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef void result_type;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_EXECUTE_MEMBER_TRAIT)

#if !defined(BOOST_ASIO_HAS_DEDUCED_EQUALITY_COMPARABLE_TRAIT)
template<>
struct equality_comparable<ThrowingExec>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
};

template<typename InnerExecutor>
struct equality_comparable<CountingExecutor<InnerExecutor>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_EQUALITY_COMPARABLE_TRAIT)

#if !defined(BOOST_ASIO_HAS_DEDUCED_QUERY_MEMBER_TRAIT)
template<>
struct query_member<ThrowingExec, boost::asio::execution::context_as_t<boost::asio::execution_context &>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef boost::asio::execution_context &result_type;
};

template<typename InnerExecutor>
struct query_member<CountingExecutor<InnerExecutor>, boost::asio::execution::context_as_t<boost::asio::execution_context &>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = boost::asio::is_nothrow_query<const InnerExecutor &, boost::asio::execution::context_as_t<boost::asio::execution_context &>>::value;
  typedef boost::asio::query_result_t<const InnerExecutor &, boost::asio::execution::context_as_t<boost::asio::execution_context &>> result_type;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_QUERY_MEMBER_TRAIT)

#if !defined(BOOST_ASIO_HAS_DEDUCED_REQUIRE_MEMBER_TRAIT)
template<>
struct require_member<ThrowingExec, boost::asio::execution::blocking_t::never_t>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef ThrowingExec result_type;
};

template<typename InnerExecutor>
struct require_member<CountingExecutor<InnerExecutor>, boost::asio::execution::blocking_t::never_t>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef CountingExecutor<std::decay_t<boost::asio::require_result_t<const InnerExecutor &, boost::asio::execution::blocking_t::never_t>>> result_type;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_REQUIRE_MEMBER_TRAIT)

#if !defined(BOOST_ASIO_HAS_DEDUCED_PREFER_MEMBER_TRAIT)
template<>
struct prefer_member<ThrowingExec, boost::asio::execution::prefer_only<boost::asio::execution::blocking_t::possibly_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef ThrowingExec result_type;
};

template<>
struct prefer_member<ThrowingExec, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::tracked_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef ThrowingExec result_type;
};

template<>
struct prefer_member<ThrowingExec, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::untracked_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef ThrowingExec result_type;
};

template<>
struct prefer_member<ThrowingExec, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::fork_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef ThrowingExec result_type;
};

template<>
struct prefer_member<ThrowingExec, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::continuation_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef ThrowingExec result_type;
};

template<typename InnerExecutor>
struct prefer_member<CountingExecutor<InnerExecutor>, boost::asio::execution::prefer_only<boost::asio::execution::blocking_t::possibly_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef CountingExecutor<std::decay_t<boost::asio::prefer_result_t<const InnerExecutor &, boost::asio::execution::prefer_only<boost::asio::execution::blocking_t::possibly_t>>>>
    result_type;
};

template<typename InnerExecutor>
struct prefer_member<CountingExecutor<InnerExecutor>, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::tracked_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef CountingExecutor<
    std::decay_t<boost::asio::prefer_result_t<const InnerExecutor &, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::tracked_t>>>>
    result_type;
};

template<typename InnerExecutor>
struct prefer_member<CountingExecutor<InnerExecutor>, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::untracked_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef CountingExecutor<
    std::decay_t<boost::asio::prefer_result_t<const InnerExecutor &, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::untracked_t>>>>
    result_type;
};

template<typename InnerExecutor>
struct prefer_member<CountingExecutor<InnerExecutor>, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::fork_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef CountingExecutor<std::decay_t<boost::asio::prefer_result_t<const InnerExecutor &, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::fork_t>>>>
    result_type;
};

template<typename InnerExecutor>
struct prefer_member<CountingExecutor<InnerExecutor>, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::continuation_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef CountingExecutor<
    std::decay_t<boost::asio::prefer_result_t<const InnerExecutor &, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::continuation_t>>>>
    result_type;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_PREFER_MEMBER_TRAIT)

}  // namespace boost::asio::traits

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
                             [id, &completedCount, &matchedMarkers, &allDonePromise, kTotalRequests](mcp::detail::Completion<Response>::Result result) -> void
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
#if MCP_SDK_ENABLE_SKILLS
    mcp::ext::skills::SkillsServer skillsServer(mcp::ext::skills::SkillCatalog {});
    skillsServer.declare(serverConfig.capabilities);
#endif
    auto server = mcp::server::Server::create(std::move(serverConfig));

#if MCP_SDK_ENABLE_SKILLS
    skillsServer.attach(*server);
#endif

    Request init = makeRequest(1, "initialize");
    (*init.params)["protocolVersion"] = "2025-11-25";
    (*init.params)["capabilities"] = JsonValue::object();
#if MCP_SDK_ENABLE_SKILLS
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
#if MCP_SDK_ENABLE_SKILLS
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

TEST_CASE("Router methods invoked on a 1-I/O-thread Runtime::ioExecutor() never deadlock [cm-router-single-io-thread]", "[jsonrpc][router][concurrency]")
{
  mcp::runtime::RuntimeOptions rtOpts;
  rtOpts.ioThreads = 1;
  rtOpts.handlerThreads = 1;
  rtOpts.blockingThreads = 1;
  auto rt = mcp::runtime::Runtime::create(rtOpts);

  RouterOptions opts;
  opts.runtime = rt;
  auto router = std::make_shared<Router>(opts);

  std::promise<void> ioOpsDonePromise;
  auto ioOpsDone = ioOpsDonePromise.get_future();
  std::promise<void> callbacksDonePromise;
  auto callbacksDone = callbacksDonePromise.get_future();
  auto callbackCount = std::make_shared<std::atomic<int>>(0);
  auto notifCount = std::make_shared<std::atomic<int>>(0);

  boost::asio::post(rt->ioExecutor(),
                    [router, callbackCount, notifCount, &ioOpsDonePromise, &callbacksDonePromise]() -> void
                    {
                      router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
                      router->registerRequestHandler("ping",
                                                     [](const RequestContext &, const Request &req, Responder responder) -> void
                                                     {
                                                       JsonValue out = JsonValue::object();
                                                       out["ok"] = true;
                                                       static_cast<void>(responder.respond(Response {mcp::jsonrpc::makeSuccessResponse(req.id, std::move(out))}));
                                                     });
                      router->registerNotificationHandler("notifications/test", [notifCount](const RequestContext &, const Notification &) -> void { notifCount->fetch_add(1); });

                      router->sendRequest(RequestContext {},
                                          makeRequest(1, "ping"),
                                          OutboundRequestOptions {},
                                          [callbackCount, &callbacksDonePromise](const Response &resp) -> void
                                          {
                                            if (std::holds_alternative<SuccessResponse>(resp) && callbackCount->fetch_add(1) + 1 == 2)
                                            {
                                              callbacksDonePromise.set_value();
                                            }
                                          });
                      REQUIRE(router->dispatchResponse(RequestContext {}, Response {mcp::jsonrpc::makeSuccessResponse(RequestId {std::int64_t {1}}, JsonValue::object())}));

                      router->sendRequest(RequestContext {},
                                          makeRequest(2, "ping"),
                                          OutboundRequestOptions {},
                                          [callbackCount, &callbacksDonePromise](const Response &resp) -> void
                                          {
                                            if (std::holds_alternative<ErrorResponse>(resp) && callbackCount->fetch_add(1) + 1 == 2)
                                            {
                                              callbacksDonePromise.set_value();
                                            }
                                          });
                      REQUIRE(router->abortInFlightRequest(RequestId {std::int64_t {2}}, "aborted from io thread"));

                      Notification notif;
                      notif.method = "notifications/test";
                      router->dispatchNotification(RequestContext {}, notif);

                      ioOpsDonePromise.set_value();
                    });

  REQUIRE(ioOpsDone.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  REQUIRE(callbacksDone.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  REQUIRE(callbackCount->load() == 2);
  REQUIRE(notifCount->load() == 1);

  auto pendingAtStop = router->sendRequest(RequestContext {}, makeRequest(3, "ping"));
  std::promise<void> ioStopDonePromise;
  auto ioStopDone = ioStopDonePromise.get_future();
  boost::asio::post(rt->ioExecutor(),
                    [router, &ioStopDonePromise]() -> void
                    {
                      router->stop("stopped from single io thread");
                      ioStopDonePromise.set_value();
                    });

  REQUIRE(ioStopDone.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  REQUIRE(pendingAtStop.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  REQUIRE(std::holds_alternative<ErrorResponse>(pendingAtStop.get()));
  router.reset();
  rt->shutdown();
}

TEST_CASE("Router stop and destruction after Runtime::shutdown complete cleanly on owned and adopted runtimes [cm-router-post-runtime-shutdown]", "[jsonrpc][router][concurrency]")
{
  // 1) Runtime::shutdown() called on a 1-handler-thread worker while callback/handler tasks are queued,
  //    followed by Router::stop() and ~Router().
  {
    mcp::runtime::RuntimeOptions rtOpts;
    rtOpts.ioThreads = 1;
    rtOpts.handlerThreads = 1;
    rtOpts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(rtOpts);
    RouterOptions opts;
    opts.runtime = rt;
    auto router = std::make_shared<Router>(opts);
    router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

    auto pending = router->sendRequest(RequestContext {}, makeRequest(10, "slow"));
    auto queuedCallbackRuns = std::make_shared<std::atomic<int>>(0);
    std::promise<void> donePromise;
    auto done = donePromise.get_future();

    boost::asio::post(rt->handlerExecutor(),
                      [rt, router = std::move(router), queuedCallbackRuns, &donePromise]() mutable -> void
                      {
                        router->sendRequest(RequestContext {},
                                            makeRequest(11, "queued-cb"),
                                            OutboundRequestOptions {},
                                            [queuedCallbackRuns](const Response &) -> void { queuedCallbackRuns->fetch_add(1, std::memory_order_acq_rel); });
                        REQUIRE(router->dispatchResponse(RequestContext {}, makeSuccess(RequestId {std::int64_t {11}})));
                        rt->shutdown();
                        router->stop("stopped after runtime shutdown on handler thread");
                        router.reset();
                        donePromise.set_value();
                      });

    REQUIRE(done.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
    REQUIRE(pending.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
    REQUIRE(std::holds_alternative<ErrorResponse>(pending.get()));
    REQUIRE(queuedCallbackRuns->load(std::memory_order_acquire) == 1);
    rt->shutdown();
  }

  // 1b) 1-handler-thread Router::stop() from inside a request handler AND from inside a response callback
  //     when sibling inbound handlers and response callbacks are already queued.
  {
    mcp::runtime::RuntimeOptions rtOpts;
    rtOpts.ioThreads = 1;
    rtOpts.handlerThreads = 1;
    rtOpts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(rtOpts);

    {
      RouterOptions opts;
      opts.runtime = rt;
      auto router = std::make_shared<Router>(opts);
      router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
      std::promise<void> firstEnteredPromise;
      auto firstEntered = firstEnteredPromise.get_future();
      std::promise<void> releaseFirstPromise;
      auto releaseFirst = releaseFirstPromise.get_future();

      // A registered handler must not hold the last strong reference to the Router: the
      // Core's handler registry holds the handler, so a strong capture closes a cycle the
      // destructor can never break and the graph survives to process exit.
      const std::weak_ptr<Router> routerWeak = router;
      router->registerAsyncRequestHandler("stop-here",
                                          [routerWeak, &firstEnteredPromise, &releaseFirst](const RequestContext &, const Request &req, Responder responder) -> void
                                          {
                                            if (req.id == RequestId {std::int64_t {1}})
                                            {
                                              firstEnteredPromise.set_value();
                                              releaseFirst.wait();
                                              if (const auto self = routerWeak.lock())
                                              {
                                                self->stop("stopped from single handler thread");
                                              }
                                            }
                                            static_cast<void>(responder.respond(makeSuccess(req.id)));
                                          });

      std::promise<Response> r1Promise;
      std::promise<Response> r2Promise;
      auto r1 = r1Promise.get_future();
      auto r2 = r2Promise.get_future();
      router->dispatchInbound(
        RequestContext {}, makeRequest(1, "stop-here"), mcp::detail::Completion<Response>([&r1Promise](auto res) -> void { r1Promise.set_value(std::get<Response>(res)); }));
      REQUIRE(firstEntered.wait_for(std::chrono::seconds {5}) == std::future_status::ready);

      router->dispatchInbound(
        RequestContext {}, makeRequest(2, "stop-here"), mcp::detail::Completion<Response>([&r2Promise](auto res) -> void { r2Promise.set_value(std::get<Response>(res)); }));
      releaseFirstPromise.set_value();

      REQUIRE(r1.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
      REQUIRE(r2.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
      REQUIRE(std::holds_alternative<ErrorResponse>(r2.get()));
    }

    {
      RouterOptions opts;
      opts.runtime = rt;
      auto router = std::make_shared<Router>(opts);
      router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
      std::promise<void> cb1EnteredPromise;
      auto cb1Entered = cb1EnteredPromise.get_future();
      std::promise<void> releaseCb1Promise;
      auto releaseCb1 = releaseCb1Promise.get_future();
      std::atomic<int> cb2Runs {0};
      std::promise<void> cb1DonePromise;
      auto cb1Done = cb1DonePromise.get_future();

      router->sendRequest(RequestContext {},
                          makeRequest(1, "cb1"),
                          OutboundRequestOptions {},
                          [router, &cb1EnteredPromise, &releaseCb1, &cb1DonePromise](const Response &) -> void
                          {
                            cb1EnteredPromise.set_value();
                            releaseCb1.wait();
                            router->stop("stopped from callbackStrand with sibling queued");
                            cb1DonePromise.set_value();
                          });
      router->sendRequest(RequestContext {}, makeRequest(2, "cb2"), OutboundRequestOptions {}, [&cb2Runs](const Response &) -> void { cb2Runs.fetch_add(1); });

      REQUIRE(router->dispatchResponse(RequestContext {}, makeSuccess(RequestId {std::int64_t {1}})));
      REQUIRE(cb1Entered.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
      REQUIRE(router->dispatchResponse(RequestContext {}, makeSuccess(RequestId {std::int64_t {2}})));
      releaseCb1Promise.set_value();

      REQUIRE(cb1Done.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
      router->waitForActiveCallbacks();
      REQUIRE(cb2Runs.load() == 1);
    }

    rt->shutdown();
  }
  // 2) Runtime::adopt() shut down while user io_context threads remain live.
  {
    boost::asio::io_context ioCtx;
    boost::asio::io_context handlerCtx;
    boost::asio::io_context blockingCtx;
    auto ioGuard = boost::asio::make_work_guard(ioCtx);
    auto handlerGuard = boost::asio::make_work_guard(handlerCtx);
    auto blockingGuard = boost::asio::make_work_guard(blockingCtx);

    std::thread ioThread([&ioCtx]() -> void { ioCtx.run(); });
    std::thread handlerThread([&handlerCtx]() -> void { handlerCtx.run(); });
    std::thread blockingThread([&blockingCtx]() -> void { blockingCtx.run(); });

    auto rt = mcp::runtime::Runtime::adopt(ioCtx.get_executor(), handlerCtx.get_executor(), blockingCtx.get_executor());
    RouterOptions opts;
    opts.runtime = rt;
    auto router = std::make_unique<Router>(opts);
    router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
    auto pending = router->sendRequest(RequestContext {}, makeRequest(20, "adopted-slow"));

    rt->shutdown();
    router->stop("stopped after adopted runtime shutdown");
    router.reset();

    REQUIRE(pending.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
    REQUIRE(std::holds_alternative<ErrorResponse>(pending.get()));

    ioGuard.reset();
    handlerGuard.reset();
    blockingGuard.reset();
    ioCtx.stop();
    handlerCtx.stop();
    blockingCtx.stop();
    ioThread.join();
    handlerThread.join();
    blockingThread.join();
  }
  // 3) Runtime::adopt() over a 1-thread boost::asio::thread_pool: self-stop inside handler and ~Router() after pool.stop().
  {
    boost::asio::thread_pool pool(1);
    auto rt = mcp::runtime::Runtime::adopt(pool.get_executor(), pool.get_executor(), pool.get_executor());
    RouterOptions opts;
    opts.runtime = rt;
    auto router = std::make_shared<Router>(opts);
    router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
    // Weak for the same invariant as block 1b: the handler must not be the Router's last
    // holder, or the registry cycle survives to process exit.
    const std::weak_ptr<Router> routerWeak = router;
    router->registerAsyncRequestHandler("cm/pool-self-stop",
                                        [routerWeak](const RequestContext &, const Request &req, Responder responder) -> void
                                        {
                                          if (const auto self = routerWeak.lock())
                                          {
                                            self->stop("self-stop on adopted 1-thread thread_pool");
                                          }
                                          static_cast<void>(responder.respond(makeSuccess(req.id, 1)));
                                        });

    std::promise<Response> done;
    auto doneFuture = done.get_future();
    router->dispatchInbound(
      RequestContext {},
      makeRequest(30, "cm/pool-self-stop"),
      mcp::detail::Completion<Response>([&done](mcp::detail::Completion<Response>::Result res) -> void { done.set_value(std::get<Response>(std::move(res))); }));
    REQUIRE(doneFuture.wait_for(kBound) == std::future_status::ready);
    router.reset();
    pool.stop();
    pool.join();
  }
  {
    boost::asio::thread_pool pool(1);
    auto rt = mcp::runtime::Runtime::adopt(pool.get_executor(), pool.get_executor(), pool.get_executor());
    RouterOptions opts;
    opts.runtime = rt;
    auto router = std::make_unique<Router>(opts);
    router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
    auto pending = router->sendRequest(RequestContext {}, makeRequest(31, "cm/pool-stopped"));

    pool.stop();
    pool.join();

    router.reset();
    REQUIRE(pending.wait_for(kBound) == std::future_status::ready);
    REQUIRE(std::holds_alternative<ErrorResponse>(pending.get()));
  }
  // 4) sendRequest(..., ResponseCallback) racing Router::stop() delivers every callback once (0 dropped, 0 duplicates).
  {
    for (int round = 0; round < 30; ++round)
    {
      Router router;
      router.setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

      constexpr int kSenders = 4;
      constexpr int kPerSender = 25;
      constexpr int kTotal = kSenders * kPerSender;
      auto counts = std::make_shared<std::vector<std::atomic<int>>>(kTotal);

      std::mutex m;
      std::condition_variable cv;
      int arrived = 0;
      bool go = false;

      std::vector<std::thread> senders;
      for (int s = 0; s < kSenders; ++s)
      {
        senders.emplace_back(
          [&, s]() -> void
          {
            {
              std::unique_lock<std::mutex> lock(m);
              ++arrived;
              cv.notify_all();
              cv.wait(lock, [&]() -> bool { return go; });
            }
            for (int i = 0; i < kPerSender; ++i)
            {
              const int idx = (s * kPerSender) + i;
              router.sendRequest(RequestContext {},
                                 makeRequest(idx + 1, "cm/race-cb"),
                                 OutboundRequestOptions {},
                                 [counts, idx](Response) -> void { (*counts)[static_cast<std::size_t>(idx)].fetch_add(1, std::memory_order_acq_rel); });
            }
          });
      }

      std::thread stopper(
        [&]() -> void
        {
          {
            std::unique_lock<std::mutex> lock(m);
            ++arrived;
            cv.notify_all();
            cv.wait(lock, [&]() -> bool { return go; });
          }
          std::this_thread::yield();
          router.stop("race stop");
        });

      {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&]() -> bool { return arrived == kSenders + 1; });
        go = true;
      }
      cv.notify_all();

      for (auto &th : senders)
      {
        th.join();
      }
      stopper.join();
      router.waitForActiveCallbacks();

      int dropped = 0;
      int duplicates = 0;
      for (int i = 0; i < kTotal; ++i)
      {
        const int c = (*counts)[static_cast<std::size_t>(i)].load(std::memory_order_acquire);
        if (c == 0)
        {
          ++dropped;
        }
        else if (c > 1)
        {
          ++duplicates;
        }
      }
      REQUIRE(dropped == 0);
      REQUIRE(duplicates == 0);
    }
  }
}

TEST_CASE("router: sendRequest(callback) delivers stop errors when stop() is called from callbackStrand or manual runtime", "[concurrency][cm]")
{
  SECTION("threaded runtime: stop from onProgress delivers stop error to all in-flight callbacks")
  {
    mcp::runtime::RuntimeOptions rtOpts;
    rtOpts.ioThreads = 2;
    rtOpts.handlerThreads = 2;
    rtOpts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(rtOpts);

    mcp::jsonrpc::RouterOptions rOpts;
    rOpts.runtime = rt;
    mcp::jsonrpc::Router router(rOpts);
    router.setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});

    std::atomic<int> cb0 {0};
    std::atomic<int> cb1 {0};
    std::promise<void> stopFinished;
    auto stopFuture = stopFinished.get_future();

    mcp::jsonrpc::OutboundRequestOptions opts0;
    opts0.onProgress = [&router, &stopFinished](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::ProgressUpdate &) -> void
    {
      router.stop("self-stop-from-progress");
      stopFinished.set_value();
    };

    const mcp::jsonrpc::RequestContext ctx;
    mcp::jsonrpc::Request r0;
    r0.id = std::int64_t {1};
    r0.method = "tools/call";
    r0.params = mcp::jsonrpc::JsonValue::object();
    (*r0.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
    (*r0.params)["_meta"]["progressToken"] = "tok-r2";
    mcp::jsonrpc::Request r1;
    r1.id = std::int64_t {2};
    r1.method = "ping";

    router.sendRequest(ctx, std::move(r0), opts0, [&cb0](mcp::jsonrpc::Response) -> void { cb0.fetch_add(1, std::memory_order_acq_rel); });
    router.sendRequest(ctx, std::move(r1), {}, [&cb1](mcp::jsonrpc::Response) -> void { cb1.fetch_add(1, std::memory_order_acq_rel); });

    mcp::jsonrpc::Notification progress;
    progress.method = "notifications/progress";
    progress.params = mcp::jsonrpc::JsonValue::object();
    (*progress.params)["progressToken"] = "tok-r2";
    (*progress.params)["progress"] = 0.5;
    router.dispatchNotification(ctx, progress);

    REQUIRE(stopFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
    router.waitForActiveCallbacks();
    CHECK(cb0.load(std::memory_order_acquire) == 1);
    CHECK(cb1.load(std::memory_order_acquire) == 1);
  }

  SECTION("manual runtime: stop from onProgress delivers stop error to all in-flight callbacks")
  {
    auto rt = mcp::runtime::Runtime::manual();
    mcp::jsonrpc::RouterOptions rOpts;
    rOpts.runtime = rt;
    mcp::jsonrpc::Router router(rOpts);
    router.setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});

    std::atomic<int> cb0 {0};
    std::atomic<int> cb1 {0};
    mcp::jsonrpc::OutboundRequestOptions opts0;
    opts0.onProgress = [&router](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::ProgressUpdate &) -> void { router.stop("manual-self-stop"); };

    const mcp::jsonrpc::RequestContext ctx;
    mcp::jsonrpc::Request r0;
    r0.id = std::int64_t {1};
    r0.method = "tools/call";
    r0.params = mcp::jsonrpc::JsonValue::object();
    (*r0.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
    (*r0.params)["_meta"]["progressToken"] = "tok-manual";
    mcp::jsonrpc::Request r1;
    r1.id = std::int64_t {2};
    r1.method = "ping";

    router.sendRequest(ctx, std::move(r0), opts0, [&cb0](mcp::jsonrpc::Response) -> void { cb0.fetch_add(1, std::memory_order_acq_rel); });
    router.sendRequest(ctx, std::move(r1), {}, [&cb1](mcp::jsonrpc::Response) -> void { cb1.fetch_add(1, std::memory_order_acq_rel); });
    static_cast<void>(rt->poll());

    mcp::jsonrpc::Notification progress;
    progress.method = "notifications/progress";
    progress.params = mcp::jsonrpc::JsonValue::object();
    (*progress.params)["progressToken"] = "tok-manual";
    (*progress.params)["progress"] = 0.5;
    router.dispatchNotification(ctx, progress);
    static_cast<void>(rt->poll());

    CHECK(cb0.load(std::memory_order_acquire) == 1);
    CHECK(cb1.load(std::memory_order_acquire) == 1);
  }
}

TEST_CASE("router: callbackStrand self-stop, waitForActiveCallbacks, and destroy do not deadlock with queued progress or post-stop callbacks", "[concurrency][cm]")
{
  SECTION("ResponseCallback calls stop() and waitForActiveCallbacks() with queued onProgress")
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 2;
    opts.handlerThreads = 4;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    mcp::jsonrpc::RouterOptions rOpts;
    rOpts.runtime = rt;
    mcp::jsonrpc::Router router(rOpts);
    router.setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});

    std::promise<void> inCb;
    std::promise<void> releaseCb;
    auto releaseFuture = releaseCb.get_future().share();
    std::atomic<int> progressRuns {0};
    std::atomic<bool> stopFinished {false};

    mcp::jsonrpc::OutboundRequestOptions outOpts;
    outOpts.onProgress = [&progressRuns](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::ProgressUpdate &) -> void
    { progressRuns.fetch_add(1, std::memory_order_acq_rel); };

    const mcp::jsonrpc::RequestContext ctx;
    mcp::jsonrpc::Request req1;
    req1.id = std::int64_t {1};
    req1.method = "ping";
    mcp::jsonrpc::Request req2;
    req2.id = std::int64_t {2};
    req2.method = "tools/call";
    req2.params = mcp::jsonrpc::JsonValue::object();
    (*req2.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
    (*req2.params)["_meta"]["progressToken"] = "tok-r3-progress";

    router.sendRequest(ctx,
                       std::move(req1),
                       {},
                       [&](mcp::jsonrpc::Response) -> void
                       {
                         inCb.set_value();
                         releaseFuture.wait();
                         router.waitForActiveCallbacks();
                         router.stop("self-stop-with-queued-progress");
                         stopFinished.store(true, std::memory_order_release);
                       });
    router.sendRequest(ctx, std::move(req2), outOpts, [](mcp::jsonrpc::Response) -> void {});

    mcp::jsonrpc::SuccessResponse resp1;
    resp1.id = std::int64_t {1};
    resp1.result = mcp::jsonrpc::JsonValue::object();
    REQUIRE(router.dispatchResponse(ctx, mcp::jsonrpc::Response {resp1}));
    REQUIRE(inCb.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

    mcp::jsonrpc::Notification progress;
    progress.method = "notifications/progress";
    progress.params = mcp::jsonrpc::JsonValue::object();
    (*progress.params)["progressToken"] = "tok-r3-progress";
    (*progress.params)["progress"] = 0.5;
    router.dispatchNotification(ctx, progress);

    releaseCb.set_value();
    router.waitForActiveCallbacks();
    CHECK(stopFinished.load(std::memory_order_acquire));
    CHECK(progressRuns.load(std::memory_order_acquire) == 0);
    rt->shutdown();
  }

  SECTION("ResponseCallback destroys router with queued post-stop sendRequest callback")
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 2;
    opts.handlerThreads = 4;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    mcp::jsonrpc::RouterOptions rOpts;
    rOpts.runtime = rt;
    auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
    router->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});

    std::promise<void> inCb;
    std::promise<void> postStopDone;
    std::atomic<bool> dtorReturned {false};

    const mcp::jsonrpc::RequestContext ctx;
    mcp::jsonrpc::Request req1;
    req1.id = std::int64_t {1};
    req1.method = "ping";

    router->sendRequest(ctx,
                        std::move(req1),
                        {},
                        [&router, &inCb, &postStopDone, &dtorReturned, ctx](mcp::jsonrpc::Response) -> void
                        {
                          inCb.set_value();
                          router->stop("self-stop-before-destroy");
                          mcp::jsonrpc::Request reqPost;
                          reqPost.id = std::int64_t {2};
                          reqPost.method = "ping";
                          router->sendRequest(ctx, std::move(reqPost), {}, [&postStopDone](mcp::jsonrpc::Response) -> void { postStopDone.set_value(); });
                          router.reset();
                          dtorReturned.store(true, std::memory_order_release);
                        });

    mcp::jsonrpc::SuccessResponse resp1;
    resp1.id = std::int64_t {1};
    resp1.result = mcp::jsonrpc::JsonValue::object();
    REQUIRE(router->dispatchResponse(ctx, mcp::jsonrpc::Response {resp1}));
    REQUIRE(inCb.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);
    REQUIRE(postStopDone.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);
    CHECK(dtorReturned.load(std::memory_order_acquire));
    rt->shutdown();
  }
}

TEST_CASE("router: concurrent asyncSendRequest, Router::stop, and Runtime::shutdown have no UAF or data race", "[concurrency][cm]")
{
  for (int round = 0; round < 10; ++round)
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 2;
    opts.handlerThreads = 2;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    mcp::jsonrpc::RouterOptions rOpts;
    rOpts.runtime = rt;
    mcp::jsonrpc::Router router(rOpts);
    router.setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});

    std::atomic<bool> stopLoop {false};
    std::atomic<int> nextId {1};
    std::thread sender(
      [&]() -> void
      {
        const mcp::jsonrpc::RequestContext ctx;
        while (!stopLoop.load(std::memory_order_acquire))
        {
          mcp::jsonrpc::Request req;
          req.id = static_cast<std::int64_t>(nextId.fetch_add(1, std::memory_order_relaxed));
          req.method = "ping";
          mcp::detail::Completion<mcp::jsonrpc::Response> comp(rt->handlerExecutor(), [](mcp::detail::Completion<mcp::jsonrpc::Response>::Result) -> void {});
          router.asyncSendRequest(ctx, std::move(req), {}, std::move(comp));
        }
      });
    std::thread stopper(
      [&]() -> void
      {
        std::this_thread::sleep_for(std::chrono::milliseconds {1});
        router.stop(std::string(80, 'x'));
      });
    std::this_thread::sleep_for(std::chrono::milliseconds {1});
    rt->shutdown();
    stopLoop.store(true, std::memory_order_release);
    sender.join();
    stopper.join();
  }
}

TEST_CASE("router: stop after Runtime::shutdown delivers in-flight callbacks before stop returns and does not leak Core or Runtime", "[concurrency][cm]")
{
  SECTION("R4-1a: in-flight ResponseCallback delivers before stop() returns when Runtime::shutdown() ran first")
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    mcp::jsonrpc::RouterOptions rOpts;
    rOpts.runtime = rt;
    auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
    router->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});

    std::atomic<int> cbCount {0};
    {
      int localFlag = 0;
      const mcp::jsonrpc::RequestContext ctx;
      mcp::jsonrpc::Request req;
      req.id = std::int64_t {1};
      req.method = "ping";
      router->sendRequest(ctx,
                          std::move(req),
                          {},
                          [&cbCount, &localFlag](mcp::jsonrpc::Response) -> void
                          {
                            localFlag = 42;
                            cbCount.fetch_add(1, std::memory_order_acq_rel);
                          });
      rt->shutdown();
      router->stop("post-runtime-shutdown");
      CHECK(cbCount.load(std::memory_order_acquire) == 1);
      CHECK(localFlag == 42);
    }
    router.reset();
    CHECK(cbCount.load(std::memory_order_acquire) == 1);
  }

  SECTION("R4-1b: abandoned invokeOnProtocolStrandSync during Runtime::shutdown does not leak Runtime or Router")
  {
    for (int round = 0; round < 10; ++round)
    {
      std::weak_ptr<mcp::runtime::Runtime> weakRt;
      {
        mcp::runtime::RuntimeOptions opts;
        opts.ioThreads = 2;
        opts.handlerThreads = 2;
        opts.blockingThreads = 1;
        auto rt = mcp::runtime::Runtime::create(opts);
        weakRt = rt;
        mcp::jsonrpc::RouterOptions rOpts;
        rOpts.runtime = rt;
        mcp::jsonrpc::Router router(rOpts);
        router.setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});

        std::atomic<bool> stopLoop {false};
        std::atomic<int> nextId {1};
        std::thread sender(
          [&]() -> void
          {
            const mcp::jsonrpc::RequestContext ctx;
            while (!stopLoop.load(std::memory_order_acquire))
            {
              mcp::jsonrpc::Request req;
              req.id = static_cast<std::int64_t>(nextId.fetch_add(1, std::memory_order_relaxed));
              req.method = "ping";
              mcp::detail::Completion<mcp::jsonrpc::Response> comp(rt->handlerExecutor(), [](mcp::detail::Completion<mcp::jsonrpc::Response>::Result) -> void {});
              router.asyncSendRequest(ctx, std::move(req), {}, std::move(comp));
            }
          });
        std::thread stopper([&]() -> void { router.stop("race-stop"); });
        rt->shutdown();
        stopLoop.store(true, std::memory_order_release);
        sender.join();
        stopper.join();
      }
      CHECK(weakRt.expired());
    }
  }

  SECTION("R4-4: post-stop sendRequest callback is not silently dropped if Runtime::shutdown runs first")
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 2;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    mcp::jsonrpc::RouterOptions rOpts;
    rOpts.runtime = rt;
    auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
    router->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});

    std::promise<void> inCb;
    std::promise<void> releaseCb;
    auto releaseFuture = releaseCb.get_future().share();
    std::atomic<int> cbPostStop {0};

    const mcp::jsonrpc::RequestContext ctx;
    mcp::jsonrpc::Request req1;
    req1.id = std::int64_t {1};
    req1.method = "ping";
    router->sendRequest(ctx,
                        std::move(req1),
                        {},
                        [&inCb, releaseFuture](mcp::jsonrpc::Response) -> void
                        {
                          inCb.set_value();
                          releaseFuture.wait();
                        });
    mcp::jsonrpc::SuccessResponse resp1;
    resp1.id = std::int64_t {1};
    resp1.result = mcp::jsonrpc::JsonValue::object();
    REQUIRE(router->dispatchResponse(ctx, mcp::jsonrpc::Response {resp1}));
    REQUIRE(inCb.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

    std::thread stopper([&router]() -> void { router->stop("stop-while-cb-active"); });
    std::this_thread::sleep_for(std::chrono::milliseconds {10});

    mcp::jsonrpc::Request req2;
    req2.id = std::int64_t {2};
    req2.method = "ping";
    router->sendRequest(ctx, std::move(req2), {}, [&cbPostStop](mcp::jsonrpc::Response) -> void { cbPostStop.fetch_add(1, std::memory_order_acq_rel); });

    releaseCb.set_value();
    stopper.join();
    rt->shutdown();
    router.reset();
    CHECK(cbPostStop.load(std::memory_order_acquire) == 1);
  }

  SECTION("R5-2b/R5-3: queued ResponseCallback delivers before stop returns after shutdown and reports throw")
  {
    auto rt = mcp::runtime::Runtime::manual();
    std::atomic<int> errorReports {0};
    mcp::jsonrpc::RouterOptions rOpts;
    rOpts.runtime = rt;
    rOpts.errorReporter = [&errorReports](const mcp::sdk::ErrorEvent &) -> void { errorReports.fetch_add(1, std::memory_order_acq_rel); };
    auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
    router->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});

    std::atomic<int> cbCount {0};
    std::atomic<bool> stopReturned {false};
    std::atomic<int> lateFires {0};
    const mcp::jsonrpc::RequestContext ctx {};

    {
      volatile int localFlag = 0;
      mcp::jsonrpc::Request req1;
      req1.id = std::int64_t {1};
      req1.method = "ping";
      router->sendRequest(ctx,
                          std::move(req1),
                          {},
                          [&cbCount, &stopReturned, &lateFires, &localFlag](mcp::jsonrpc::Response) -> void
                          {
                            localFlag = 42;
                            cbCount.fetch_add(1, std::memory_order_acq_rel);
                            if (stopReturned.load(std::memory_order_acquire))
                            {
                              lateFires.fetch_add(1, std::memory_order_acq_rel);
                            }
                            throw std::runtime_error("cb-boom");
                          });
      static_cast<void>(rt->poll());
      mcp::jsonrpc::SuccessResponse resp1;
      resp1.id = std::int64_t {1};
      resp1.result = mcp::jsonrpc::JsonValue::object();
      REQUIRE(router->dispatchResponse(ctx, mcp::jsonrpc::Response {resp1}));
      rt->shutdown();
      router->stop("stop-after-shutdown");
      stopReturned.store(true, std::memory_order_release);
      CHECK(cbCount.load(std::memory_order_acquire) == 1);
      CHECK(errorReports.load(std::memory_order_acquire) == 1);
    }
    router.reset();
    CHECK(lateFires.load(std::memory_order_acquire) == 0);
  }

  SECTION("R5-2c: post-stop ResponseCallback trapped across shutdown delivers before waitForActiveCallbacks returns")
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 2;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    mcp::jsonrpc::RouterOptions rOpts;
    rOpts.runtime = rt;
    auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
    router->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});

    const mcp::jsonrpc::RequestContext ctx {};
    std::promise<void> inCb1;
    std::promise<void> releaseCb1;
    auto releaseCb1Fut = releaseCb1.get_future().share();
    mcp::jsonrpc::Request req1;
    req1.id = std::int64_t {1};
    req1.method = "ping";
    router->sendRequest(ctx,
                        std::move(req1),
                        {},
                        [&inCb1, releaseCb1Fut](mcp::jsonrpc::Response) -> void
                        {
                          inCb1.set_value();
                          releaseCb1Fut.wait();
                        });
    mcp::jsonrpc::SuccessResponse resp1;
    resp1.id = std::int64_t {1};
    resp1.result = mcp::jsonrpc::JsonValue::object();
    REQUIRE(router->dispatchResponse(ctx, mcp::jsonrpc::Response {resp1}));
    REQUIRE(inCb1.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

    std::thread stopper([&router]() -> void { router->stop("stop-1"); });
    std::this_thread::sleep_for(std::chrono::milliseconds {10});

    std::atomic<int> cb2Count {0};
    std::atomic<bool> waitReturned {false};
    std::atomic<int> lateFires {0};
    {
      volatile int localFlag = 0;
      mcp::jsonrpc::Request req2;
      req2.id = std::int64_t {2};
      req2.method = "ping";
      router->sendRequest(ctx,
                          std::move(req2),
                          {},
                          [&cb2Count, &waitReturned, &lateFires, &localFlag](mcp::jsonrpc::Response) -> void
                          {
                            localFlag = 55;
                            cb2Count.fetch_add(1, std::memory_order_acq_rel);
                            if (waitReturned.load(std::memory_order_acquire))
                            {
                              lateFires.fetch_add(1, std::memory_order_acq_rel);
                            }
                          });
      std::thread sd([&rt]() -> void { rt->shutdown(); });
      std::this_thread::sleep_for(std::chrono::milliseconds {5});
      releaseCb1.set_value();
      sd.join();
      stopper.join();
      router->waitForActiveCallbacks();
      router->stop("stop-2");
      waitReturned.store(true, std::memory_order_release);
      CHECK(cb2Count.load(std::memory_order_acquire) == 1);
    }
    router.reset();
    CHECK(lateFires.load(std::memory_order_acquire) == 0);
  }

  SECTION("R6-1: onProgress and ResponseCallback do not overlap across shutdown and stop")
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 2;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    mcp::jsonrpc::RouterOptions rOpts;
    rOpts.runtime = rt;
    auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
    router->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});

    const mcp::jsonrpc::RequestContext ctx {};
    std::promise<void> inProgress;
    std::promise<void> releaseProgress;
    auto releaseProgressFut = releaseProgress.get_future().share();
    std::atomic<int> active {0};
    std::atomic<int> overlaps {0};
    std::atomic<int> cbCount {0};

    mcp::jsonrpc::OutboundRequestOptions reqOpts;
    reqOpts.onProgress = [&inProgress, releaseProgressFut, &active, &overlaps](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::ProgressUpdate &) -> void
    {
      if (active.fetch_add(1, std::memory_order_acq_rel) != 0)
      {
        overlaps.fetch_add(1, std::memory_order_acq_rel);
      }
      inProgress.set_value();
      releaseProgressFut.wait();
      active.fetch_sub(1, std::memory_order_acq_rel);
    };

    mcp::jsonrpc::Request req1;
    req1.id = std::int64_t {1};
    req1.method = "ping";
    mcp::jsonrpc::JsonValue reqParams = mcp::jsonrpc::JsonValue::object();
    mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
    meta["progressToken"] = "tok-r6-1";
    reqParams["_meta"] = std::move(meta);
    req1.params = std::move(reqParams);

    router->sendRequest(ctx,
                        std::move(req1),
                        std::move(reqOpts),
                        [&active, &overlaps, &cbCount](mcp::jsonrpc::Response) -> void
                        {
                          if (active.fetch_add(1, std::memory_order_acq_rel) != 0)
                          {
                            overlaps.fetch_add(1, std::memory_order_acq_rel);
                          }
                          cbCount.fetch_add(1, std::memory_order_acq_rel);
                          active.fetch_sub(1, std::memory_order_acq_rel);
                        });

    mcp::jsonrpc::Notification prog;
    prog.method = "notifications/progress";
    mcp::jsonrpc::JsonValue progParams = mcp::jsonrpc::JsonValue::object();
    progParams["progressToken"] = "tok-r6-1";
    progParams["progress"] = 1.0;
    prog.params = std::move(progParams);
    router->dispatchNotification(ctx, prog);
    REQUIRE(inProgress.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

    mcp::jsonrpc::SuccessResponse resp1;
    resp1.id = std::int64_t {1};
    resp1.result = mcp::jsonrpc::JsonValue::object();
    REQUIRE(router->dispatchResponse(ctx, mcp::jsonrpc::Response {resp1}));

    std::thread sd([&rt]() -> void { rt->shutdown(); });
    std::this_thread::sleep_for(std::chrono::milliseconds {5});
    std::thread stopper([&router]() -> void { router->stop("r6-1-stop"); });
    std::this_thread::sleep_for(std::chrono::milliseconds {10});
    releaseProgress.set_value();
    stopper.join();
    sd.join();
    router.reset();
    CHECK(cbCount.load(std::memory_order_acquire) == 1);
    CHECK(overlaps.load(std::memory_order_acquire) == 0);
  }

  SECTION("R6-2: manual pre-poll sendRequest and threaded dispatchInbound complete before stop returns after shutdown")
  {
    {
      auto rt = mcp::runtime::Runtime::manual();
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      router->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
      const mcp::jsonrpc::RequestContext ctx {};

      std::atomic<int> cbCount {0};
      std::atomic<bool> stopReturned {false};
      std::atomic<int> lateFires {0};
      {
        volatile int localFlag = 0;
        mcp::jsonrpc::Request req1;
        req1.id = std::int64_t {1};
        req1.method = "ping";
        router->sendRequest(ctx,
                            std::move(req1),
                            {},
                            [&cbCount, &stopReturned, &lateFires, &localFlag](mcp::jsonrpc::Response) -> void
                            {
                              localFlag = 7;
                              cbCount.fetch_add(1, std::memory_order_acq_rel);
                              if (stopReturned.load(std::memory_order_acquire))
                              {
                                lateFires.fetch_add(1, std::memory_order_acq_rel);
                              }
                            });
        mcp::jsonrpc::Request req2;
        req2.id = std::int64_t {2};
        req2.method = "ping";
        auto fut = router->sendRequest(ctx, std::move(req2));
        rt->shutdown();
        router->stop("r6-2-manual-stop");
        stopReturned.store(true, std::memory_order_release);
        CHECK(cbCount.load(std::memory_order_acquire) == 1);
        CHECK(fut.wait_for(std::chrono::seconds {0}) == std::future_status::ready);
      }
      router.reset();
      CHECK(lateFires.load(std::memory_order_acquire) == 0);
    }

    {
      mcp::runtime::RuntimeOptions opts;
      opts.ioThreads = 1;
      opts.handlerThreads = 1;
      opts.blockingThreads = 1;
      auto rt = mcp::runtime::Runtime::create(opts);
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      const mcp::jsonrpc::RequestContext ctx {};
      rt->shutdown();

      std::atomic<int> compCount {0};
      std::atomic<bool> stopReturned {false};
      std::atomic<int> lateFires {0};
      {
        volatile int localFlag = 0;
        mcp::jsonrpc::Request req;
        req.id = std::int64_t {99};
        req.method = "ping";
        mcp::detail::Completion<mcp::jsonrpc::Response> comp(boost::asio::any_io_executor {},
                                                             [&compCount, &stopReturned, &lateFires, &localFlag](mcp::detail::Completion<mcp::jsonrpc::Response>::Result) -> void
                                                             {
                                                               localFlag = 11;
                                                               compCount.fetch_add(1, std::memory_order_acq_rel);
                                                               if (stopReturned.load(std::memory_order_acquire))
                                                               {
                                                                 lateFires.fetch_add(1, std::memory_order_acq_rel);
                                                               }
                                                             });
        router->dispatchInbound(ctx, req, std::move(comp));
        router->stop("r6-2-inbound-stop");
        stopReturned.store(true, std::memory_order_release);
        CHECK(compCount.load(std::memory_order_acquire) == 1);
      }
      router.reset();
      CHECK(lateFires.load(std::memory_order_acquire) == 0);
    }
  }

  SECTION("R6-3: post-shutdown throwing ResponseCallback reports to ErrorReporter on threaded runtime")
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    std::atomic<int> reports {0};
    mcp::jsonrpc::RouterOptions rOpts;
    rOpts.runtime = rt;
    rOpts.errorReporter = [&reports](const mcp::sdk::ErrorEvent &) -> void { reports.fetch_add(1, std::memory_order_acq_rel); };
    auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
    router->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
    const mcp::jsonrpc::RequestContext ctx {};

    rt->shutdown();
    mcp::jsonrpc::Request req1;
    req1.id = std::int64_t {1};
    req1.method = "ping";
    router->sendRequest(ctx, std::move(req1), {}, [](mcp::jsonrpc::Response) -> void { throw std::runtime_error("r6-3-boom-1"); });
    router->stop("r6-3-stop");
    mcp::jsonrpc::Request req2;
    req2.id = std::int64_t {2};
    req2.method = "ping";
    router->sendRequest(ctx, std::move(req2), {}, [](mcp::jsonrpc::Response) -> void { throw std::runtime_error("r6-3-boom-2"); });
    router.reset();
    CHECK(reports.load(std::memory_order_acquire) == 2);
  }

  SECTION("R7-1/R7-3: a second stop waits for the first stop's deliveries, and errorReporter is immutable")
  {
    {
      auto rt = mcp::runtime::Runtime::manual();
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      const mcp::jsonrpc::RequestContext ctx {};

      std::promise<void> inFirst;
      std::promise<void> releaseFirst;
      auto releaseFirstFut = releaseFirst.get_future().share();
      std::atomic<int> comp2Done {0};

      mcp::jsonrpc::Request req1;
      req1.id = std::int64_t {1};
      req1.method = "ping";
      mcp::detail::Completion<mcp::jsonrpc::Response> c1(boost::asio::any_io_executor {},
                                                         [&inFirst, releaseFirstFut](mcp::detail::Completion<mcp::jsonrpc::Response>::Result) -> void
                                                         {
                                                           inFirst.set_value();
                                                           releaseFirstFut.wait();
                                                         });
      mcp::jsonrpc::Request req2;
      req2.id = std::int64_t {2};
      req2.method = "ping";
      mcp::detail::Completion<mcp::jsonrpc::Response> c2(
        boost::asio::any_io_executor {}, [&comp2Done](mcp::detail::Completion<mcp::jsonrpc::Response>::Result) -> void { comp2Done.fetch_add(1, std::memory_order_acq_rel); });

      // Two outbound requests stay in flight: the sender only runs when the runtime is polled.
      // stop() then fails both, running these completions on the stopping thread.
      router->asyncSendRequest(ctx, req1, {}, std::move(c1));
      router->asyncSendRequest(ctx, req2, {}, std::move(c2));
      rt->shutdown();

      std::thread s1([&router]() -> void { router->stop("s1"); });
      REQUIRE(inFirst.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);
      std::atomic<int> comp2SeenByS2 {-1};
      std::thread s2(
        [&router, &comp2Done, &comp2SeenByS2]() -> void
        {
          router->stop("s2");
          comp2SeenByS2.store(comp2Done.load(std::memory_order_acquire), std::memory_order_release);
        });
      std::this_thread::sleep_for(std::chrono::milliseconds {10});
      releaseFirst.set_value();
      s1.join();
      s2.join();
      CHECK(comp2SeenByS2.load(std::memory_order_acquire) == 1);
      router.reset();
    }

    {
      mcp::runtime::RuntimeOptions opts;
      opts.ioThreads = 1;
      opts.handlerThreads = 1;
      opts.blockingThreads = 1;
      auto rt = mcp::runtime::Runtime::create(opts);
      std::atomic<int> reports {0};
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      rOpts.errorReporter = [&reports](const mcp::sdk::ErrorEvent &) -> void { reports.fetch_add(1, std::memory_order_acq_rel); };
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      auto adapted = router->adaptRequestHandler([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> std::future<mcp::jsonrpc::Response>
                                                 { throw std::runtime_error("adapted-boom"); });
      rt->shutdown();
      std::thread destroyer([&router]() -> void { router.reset(); });
      mcp::jsonrpc::Request req;
      req.id = std::int64_t {7};
      req.method = "boom";
      adapted(mcp::jsonrpc::RequestContext {}, req, mcp::jsonrpc::Responder {});
      destroyer.join();
      // The handler throws once; the report is lost only when the router was destroyed first.
      CHECK(reports.load(std::memory_order_acquire) <= 1);
    }
  }

  SECTION("R8-1: live manual runtime remains usable across multiple poll cycles")
  {
    auto rt = mcp::runtime::Runtime::manual();
    static_cast<void>(rt->poll());
    mcp::jsonrpc::RouterOptions rOpts;
    rOpts.runtime = rt;
    auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
    std::atomic<int> sentCount {0};
    router->setOutboundMessageSender([&sentCount](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void
                                     { sentCount.fetch_add(1, std::memory_order_acq_rel); });
    std::atomic<int> echoCalls {0};
    router->registerAsyncRequestHandler("echo",
                                        [&echoCalls](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &req, mcp::jsonrpc::Responder responder) -> void
                                        {
                                          echoCalls.fetch_add(1, std::memory_order_acq_rel);
                                          mcp::jsonrpc::SuccessResponse resp;
                                          resp.id = req.id;
                                          resp.result = mcp::jsonrpc::JsonValue::object();
                                          responder.respond(mcp::jsonrpc::Response {std::move(resp)});
                                        });

    const mcp::jsonrpc::RequestContext ctx {};
    std::atomic<int> cb1Runs {0};
    mcp::jsonrpc::Request req1;
    req1.id = std::int64_t {1};
    req1.method = "ping";
    router->sendRequest(ctx, std::move(req1), {}, [&cb1Runs](mcp::jsonrpc::Response) -> void { cb1Runs.fetch_add(1, std::memory_order_acq_rel); });
    static_cast<void>(rt->poll());
    REQUIRE(sentCount.load(std::memory_order_acquire) == 1);
    mcp::jsonrpc::SuccessResponse ok1;
    ok1.id = std::int64_t {1};
    ok1.result = mcp::jsonrpc::JsonValue::object();
    REQUIRE(router->dispatchResponse(ctx, mcp::jsonrpc::Response {ok1}));
    CHECK(cb1Runs.load(std::memory_order_acquire) == 0);
    static_cast<void>(rt->poll());
    CHECK(cb1Runs.load(std::memory_order_acquire) == 1);

    std::atomic<int> inDone {0};
    mcp::jsonrpc::Request inReq;
    inReq.id = std::int64_t {2};
    inReq.method = "echo";
    mcp::detail::Completion<mcp::jsonrpc::Response> inComp(
      boost::asio::any_io_executor {},
      [&inDone](mcp::detail::Completion<mcp::jsonrpc::Response>::Result result) -> void
      {
        if (std::holds_alternative<mcp::jsonrpc::Response>(result) && std::holds_alternative<mcp::jsonrpc::SuccessResponse>(std::get<mcp::jsonrpc::Response>(result)))
        {
          inDone.fetch_add(1, std::memory_order_acq_rel);
        }
      });
    router->dispatchInbound(ctx, inReq, std::move(inComp));
    static_cast<void>(rt->poll());
    CHECK(echoCalls.load(std::memory_order_acquire) == 1);
    CHECK(inDone.load(std::memory_order_acquire) == 1);

    mcp::jsonrpc::Request req3;
    req3.id = std::int64_t {3};
    req3.method = "ping";
    auto fut3 = router->sendRequest(ctx, std::move(req3));
    static_cast<void>(rt->poll());
    CHECK(sentCount.load(std::memory_order_acquire) == 2);
    CHECK(fut3.wait_for(std::chrono::seconds {0}) == std::future_status::timeout);
    router->stop("done");
    rt->shutdown();
    router.reset();
  }

  SECTION("R8-2/R9-1/R9-2: acyclic callback-to-protocol lock order prevents AB-BA deadlocks and premature stop return")
  {
    // (a) Owned runtime post-shutdown: cb1->stop() waits for in-progress rejected inbound Completion (R9-2)
    //     while concurrent stop() from another thread draining outbound batch does not deadlock (R9-1b).
    {
      mcp::runtime::RuntimeOptions rtOpts;
      rtOpts.ioThreads = 1;
      rtOpts.handlerThreads = 1;
      rtOpts.blockingThreads = 1;
      auto rt = mcp::runtime::Runtime::create(rtOpts);
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      std::atomic<int> sentCount {0};
      router->setOutboundMessageSender([&sentCount](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void
                                       { sentCount.fetch_add(1, std::memory_order_acq_rel); });
      const mcp::jsonrpc::RequestContext ctx {};

      std::promise<void> inCb1;
      std::promise<void> goCb1Stop;
      auto goCb1StopFut = goCb1Stop.get_future().share();
      std::promise<void> inComp2;
      std::atomic<bool> comp2Finished {false};
      std::atomic<bool> finishedAtStopReturn {false};
      std::atomic<int> cb2Count {0};

      mcp::jsonrpc::Request req1;
      req1.id = std::int64_t {1};
      req1.method = "ping";
      router->sendRequest(ctx,
                          std::move(req1),
                          {},
                          [&](mcp::jsonrpc::Response) -> void
                          {
                            inCb1.set_value();
                            goCb1StopFut.wait();
                            router->stop("from-cb1");
                            finishedAtStopReturn.store(comp2Finished.load(std::memory_order_acquire), std::memory_order_release);
                          });
      mcp::jsonrpc::Request req2;
      req2.id = std::int64_t {2};
      req2.method = "ping";
      router->sendRequest(ctx, std::move(req2), {}, [&](mcp::jsonrpc::Response) -> void { cb2Count.fetch_add(1, std::memory_order_acq_rel); });

      while (sentCount.load(std::memory_order_acquire) < 2)
      {
        std::this_thread::yield();
      }
      mcp::jsonrpc::SuccessResponse ok1;
      ok1.id = std::int64_t {1};
      ok1.result = mcp::jsonrpc::JsonValue::object();
      REQUIRE(router->dispatchResponse(ctx, mcp::jsonrpc::Response {ok1}));
      REQUIRE(inCb1.get_future().wait_for(std::chrono::seconds {3}) == std::future_status::ready);

      mcp::jsonrpc::Request unknownReq;
      unknownReq.id = std::int64_t {3};
      unknownReq.method = "unknown_r9_2";
      mcp::detail::Completion<mcp::jsonrpc::Response> c2(boost::asio::any_io_executor {},
                                                         [&](mcp::detail::Completion<mcp::jsonrpc::Response>::Result) -> void
                                                         {
                                                           inComp2.set_value();
                                                           std::this_thread::sleep_for(std::chrono::milliseconds {40});
                                                           comp2Finished.store(true, std::memory_order_release);
                                                         });
      router->dispatchInbound(ctx, unknownReq, std::move(c2));
      REQUIRE(inComp2.get_future().wait_for(std::chrono::seconds {3}) == std::future_status::ready);

      std::thread shutThread([&]() -> void { rt->shutdown(); });
      while (!rt->isShutdown())
      {
        std::this_thread::yield();
      }
      std::thread stopThread([&]() -> void { router->stop("external-stop"); });
      std::this_thread::sleep_for(std::chrono::milliseconds {15});
      goCb1Stop.set_value();
      stopThread.join();
      shutThread.join();

      CHECK(finishedAtStopReturn.load(std::memory_order_acquire));
      CHECK(comp2Finished.load(std::memory_order_acquire));
      CHECK(cb2Count.load(std::memory_order_acquire) == 1);
      router.reset();
    }

    // (b) Live owned runtime: rejected inbound Completion calling waitForActiveCallbacks()
    //     while cb1 calls stop() does not deadlock (R9-1e / R8-2).
    {
      mcp::runtime::RuntimeOptions rtOpts;
      rtOpts.ioThreads = 1;
      rtOpts.handlerThreads = 1;
      rtOpts.blockingThreads = 1;
      auto rt = mcp::runtime::Runtime::create(rtOpts);
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      std::atomic<int> sentCount {0};
      router->setOutboundMessageSender([&sentCount](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void
                                       { sentCount.fetch_add(1, std::memory_order_acq_rel); });
      const mcp::jsonrpc::RequestContext ctx {};

      std::promise<void> inCb1;
      std::promise<void> inComp2;
      auto inComp2Fut = inComp2.get_future();
      std::atomic<bool> cb1StopDone {false};
      std::atomic<bool> comp2Done {false};

      mcp::jsonrpc::Request req1;
      req1.id = std::int64_t {1};
      req1.method = "ping";
      router->sendRequest(ctx,
                          std::move(req1),
                          {},
                          [&](mcp::jsonrpc::Response) -> void
                          {
                            inCb1.set_value();
                            REQUIRE(inComp2Fut.wait_for(std::chrono::seconds {2}) == std::future_status::ready);
                            router->stop("from-cb1-live");
                            cb1StopDone.store(true, std::memory_order_release);
                          });
      while (sentCount.load(std::memory_order_acquire) < 1)
      {
        std::this_thread::yield();
      }
      mcp::jsonrpc::SuccessResponse ok1;
      ok1.id = std::int64_t {1};
      ok1.result = mcp::jsonrpc::JsonValue::object();
      REQUIRE(router->dispatchResponse(ctx, mcp::jsonrpc::Response {ok1}));
      REQUIRE(inCb1.get_future().wait_for(std::chrono::seconds {2}) == std::future_status::ready);

      mcp::jsonrpc::Request unknownReq;
      unknownReq.id = std::int64_t {2};
      unknownReq.method = "unknown_live";
      mcp::detail::Completion<mcp::jsonrpc::Response> c2(boost::asio::any_io_executor {},
                                                         [&](mcp::detail::Completion<mcp::jsonrpc::Response>::Result) -> void
                                                         {
                                                           inComp2.set_value();
                                                           router->waitForActiveCallbacks();
                                                           comp2Done.store(true, std::memory_order_release);
                                                         });
      router->dispatchInbound(ctx, unknownReq, std::move(c2));

      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {3};
      while ((!cb1StopDone.load(std::memory_order_acquire) || !comp2Done.load(std::memory_order_acquire)) && std::chrono::steady_clock::now() < deadline)
      {
        std::this_thread::sleep_for(std::chrono::milliseconds {5});
      }
      REQUIRE(cb1StopDone.load(std::memory_order_acquire));
      REQUIRE(comp2Done.load(std::memory_order_acquire));
      router->stop("cleanup");
      router.reset();
      rt->shutdown();
    }
  }

  SECTION("R8-3/R8-4/R9-4/R9-5: waitForActiveCallbacks drains queued onProgress and manual post-shutdown notifications are dropped")
  {
    // (a) Live owned runtime: waitForActiveCallbacks() waits for onProgress queued behind cb1 by an in-flight handler (R8-3/R9-4).
    {
      mcp::runtime::RuntimeOptions rtOpts;
      rtOpts.ioThreads = 1;
      rtOpts.handlerThreads = 2;
      rtOpts.blockingThreads = 1;
      auto rt = mcp::runtime::Runtime::create(rtOpts);
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      std::atomic<int> sent {0};
      router->setOutboundMessageSender([&sent](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void { sent.fetch_add(1, std::memory_order_acq_rel); });
      const mcp::jsonrpc::RequestContext ctx {};

      std::atomic<bool> waitReturned {false};
      std::atomic<int> lateProg {0};
      std::atomic<int> progRuns {0};
      std::promise<void> slowEntered;
      std::promise<void> releaseSlow;
      auto releaseSlowFut = releaseSlow.get_future().share();
      std::promise<void> cb1Entered;
      auto cb1EnteredFut = cb1Entered.get_future();

      router->registerAsyncRequestHandler("slow",
                                          [&](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &req, mcp::jsonrpc::Responder resp) -> void
                                          {
                                            slowEntered.set_value();
                                            releaseSlowFut.wait();
                                            mcp::jsonrpc::SuccessResponse ok1;
                                            ok1.id = std::int64_t {1};
                                            ok1.result = mcp::jsonrpc::JsonValue::object();
                                            static_cast<void>(router->dispatchResponse(ctx, mcp::jsonrpc::Response {ok1}));
                                            REQUIRE(cb1EnteredFut.wait_for(std::chrono::seconds {2}) == std::future_status::ready);
                                            mcp::jsonrpc::Notification progressNotif;
                                            progressNotif.method = "notifications/progress";
                                            mcp::jsonrpc::JsonValue progressParams(jsoncons::json_object_arg);
                                            progressParams.insert_or_assign("progressToken", "pt_r9_4");
                                            progressParams.insert_or_assign("progress", 1.0);
                                            progressNotif.params = std::move(progressParams);
                                            router->dispatchNotification(ctx, progressNotif);
                                            mcp::jsonrpc::SuccessResponse okSlow;
                                            okSlow.id = req.id;
                                            okSlow.result = mcp::jsonrpc::JsonValue::object();
                                            static_cast<void>(resp.respond(mcp::jsonrpc::Response {std::move(okSlow)}));
                                          });

      mcp::jsonrpc::Request req1;
      req1.id = std::int64_t {1};
      req1.method = "ping";
      router->sendRequest(ctx,
                          std::move(req1),
                          {},
                          [&](mcp::jsonrpc::Response) -> void
                          {
                            cb1Entered.set_value();
                            std::this_thread::sleep_for(std::chrono::milliseconds {25});
                          });

      mcp::jsonrpc::Request req2;
      req2.id = std::int64_t {2};
      req2.method = "ping";
      mcp::jsonrpc::JsonValue req2Params(jsoncons::json_object_arg);
      mcp::jsonrpc::JsonValue req2Meta(jsoncons::json_object_arg);
      req2Meta.insert_or_assign("progressToken", "pt_r9_4");
      req2Params.insert_or_assign("_meta", std::move(req2Meta));
      req2.params = std::move(req2Params);
      mcp::jsonrpc::OutboundRequestOptions progOpts;
      progOpts.onProgress = [&](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::ProgressUpdate &) -> void
      {
        std::this_thread::sleep_for(std::chrono::milliseconds {15});
        if (waitReturned.load(std::memory_order_acquire))
        {
          lateProg.fetch_add(1, std::memory_order_acq_rel);
        }
        progRuns.fetch_add(1, std::memory_order_acq_rel);
      };
      router->sendRequest(ctx, std::move(req2), std::move(progOpts), [](mcp::jsonrpc::Response) -> void {});

      while (sent.load(std::memory_order_acquire) < 2)
      {
        std::this_thread::yield();
      }

      mcp::jsonrpc::Request slowReq;
      slowReq.id = std::int64_t {3};
      slowReq.method = "slow";
      router->dispatchInbound(ctx, slowReq, mcp::detail::Completion<mcp::jsonrpc::Response>([](mcp::detail::Completion<mcp::jsonrpc::Response>::Result) -> void {}));
      REQUIRE(slowEntered.get_future().wait_for(std::chrono::seconds {2}) == std::future_status::ready);

      std::thread releaseThread(
        [&]() -> void
        {
          std::this_thread::sleep_for(std::chrono::milliseconds {10});
          releaseSlow.set_value();
        });
      router->waitForActiveCallbacks();
      waitReturned.store(true, std::memory_order_release);
      releaseThread.join();

      CHECK(lateProg.load(std::memory_order_acquire) == 0);
      CHECK(progRuns.load(std::memory_order_acquire) == 1);
      router->stop("done");
      router.reset();
      rt->shutdown();
    }

    // (b) Manual runtime: dispatchNotification() after rt->shutdown() invokes neither progress nor method handler (R9-5).
    {
      auto rt = mcp::runtime::Runtime::manual();
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      router->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
      const mcp::jsonrpc::RequestContext ctx {};
      std::atomic<int> progRuns {0};
      std::atomic<int> methodRuns {0};
      router->registerNotificationHandler(
        "notifications/progress", [&](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { methodRuns.fetch_add(1, std::memory_order_acq_rel); });
      mcp::jsonrpc::Request req1;
      req1.id = std::int64_t {1};
      req1.method = "ping";
      mcp::jsonrpc::JsonValue req1Params(jsoncons::json_object_arg);
      mcp::jsonrpc::JsonValue req1Meta(jsoncons::json_object_arg);
      req1Meta.insert_or_assign("progressToken", "pt_r9_5");
      req1Params.insert_or_assign("_meta", std::move(req1Meta));
      req1.params = std::move(req1Params);
      mcp::jsonrpc::OutboundRequestOptions opts;
      opts.onProgress = [&](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::ProgressUpdate &) -> void { progRuns.fetch_add(1, std::memory_order_acq_rel); };
      router->sendRequest(ctx, std::move(req1), std::move(opts), [](mcp::jsonrpc::Response) -> void {});
      static_cast<void>(rt->poll());
      rt->shutdown();

      mcp::jsonrpc::Notification progressNotif;
      progressNotif.method = "notifications/progress";
      mcp::jsonrpc::JsonValue progressParams(jsoncons::json_object_arg);
      progressParams.insert_or_assign("progressToken", "pt_r9_5");
      progressParams.insert_or_assign("progress", 1.0);
      progressNotif.params = std::move(progressParams);
      router->dispatchNotification(ctx, progressNotif);
      CHECK(progRuns.load(std::memory_order_acquire) == 0);
      CHECK(methodRuns.load(std::memory_order_acquire) == 0);
      router->stop("done");
      router.reset();
    }
  }

  SECTION("R8-4/R9-3/R10-1/R10-2/R10-3: non-re-entrant pump, manual stop drain, cross-scope wait, capture dtor, and throwing-executor catch")
  {
    // (a) R10-3: single-threaded post-shutdown follow-up sendRequest inside cb1 does not nest cb2 inside cb1.
    {
      auto rt = mcp::runtime::Runtime::manual();
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      router->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
      const mcp::jsonrpc::RequestContext ctx {};

      int inCb1 = 0;
      int overlap = 0;
      int cb2Runs = 0;
      mcp::jsonrpc::Request req1;
      req1.id = std::int64_t {1};
      req1.method = "ping";
      router->sendRequest(ctx,
                          std::move(req1),
                          {},
                          [&](mcp::jsonrpc::Response) -> void
                          {
                            ++inCb1;
                            mcp::jsonrpc::Request req2;
                            req2.id = std::int64_t {2};
                            req2.method = "ping";
                            router->sendRequest(ctx,
                                                std::move(req2),
                                                {},
                                                [&](mcp::jsonrpc::Response) -> void
                                                {
                                                  if (inCb1 > 0)
                                                  {
                                                    ++overlap;
                                                  }
                                                  ++cb2Runs;
                                                });
                            --inCb1;
                          });
      static_cast<void>(rt->poll());
      rt->shutdown();
      router->stop("done");
      CHECK(overlap == 0);
      CHECK(cb2Runs == 1);
      router.reset();
    }

    // (b) R10-2: live manual Router::stop() waits for concurrent poll() draining cb1+cb2 before returning.
    {
      auto rt = mcp::runtime::Runtime::manual();
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      router->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
      const mcp::jsonrpc::RequestContext ctx {};

      std::promise<void> inCb1;
      std::atomic<bool> stopDone {false};
      std::atomic<bool> cb2RanAfterStop {false};
      std::atomic<int> cb2Ran {0};

      mcp::jsonrpc::Request req1;
      req1.id = std::int64_t {1};
      req1.method = "ping";
      router->sendRequest(ctx,
                          std::move(req1),
                          {},
                          [&](mcp::jsonrpc::Response) -> void
                          {
                            inCb1.set_value();
                            std::this_thread::sleep_for(std::chrono::milliseconds {40});
                          });
      mcp::jsonrpc::Request req2;
      req2.id = std::int64_t {2};
      req2.method = "ping";
      router->sendRequest(ctx,
                          std::move(req2),
                          {},
                          [&](mcp::jsonrpc::Response) -> void
                          {
                            std::this_thread::sleep_for(std::chrono::milliseconds {20});
                            if (stopDone.load(std::memory_order_acquire))
                            {
                              cb2RanAfterStop.store(true, std::memory_order_release);
                            }
                            cb2Ran.fetch_add(1, std::memory_order_acq_rel);
                          });
      static_cast<void>(rt->poll());
      mcp::jsonrpc::SuccessResponse ok1;
      ok1.id = std::int64_t {1};
      ok1.result = mcp::jsonrpc::JsonValue::object();
      mcp::jsonrpc::SuccessResponse ok2;
      ok2.id = std::int64_t {2};
      ok2.result = mcp::jsonrpc::JsonValue::object();
      REQUIRE(router->dispatchResponse(ctx, mcp::jsonrpc::Response {ok1}));
      REQUIRE(router->dispatchResponse(ctx, mcp::jsonrpc::Response {ok2}));

      std::thread pollThread([&]() -> void { static_cast<void>(rt->poll()); });
      REQUIRE(inCb1.get_future().wait_for(std::chrono::seconds {2}) == std::future_status::ready);
      router->stop("done");
      stopDone.store(true, std::memory_order_release);
      pollThread.join();
      CHECK(cb2Ran.load(std::memory_order_acquire) == 1);
      CHECK_FALSE(cb2RanAfterStop.load(std::memory_order_acquire));
      router.reset();
      rt->shutdown();
    }

    // (c) R10-1d: live owned AsyncRequestHandler calling waitForActiveCallbacks() vs ResponseCallback calling stop().
    {
      mcp::runtime::RuntimeOptions rtOpts;
      rtOpts.ioThreads = 1;
      rtOpts.handlerThreads = 2;
      rtOpts.blockingThreads = 1;
      auto rt = mcp::runtime::Runtime::create(rtOpts);
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      std::atomic<int> sent {0};
      router->setOutboundMessageSender([&sent](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void { sent.fetch_add(1, std::memory_order_acq_rel); });
      const mcp::jsonrpc::RequestContext ctx {};

      std::promise<void> inH1;
      std::promise<void> inCb1;
      auto inCb1Fut = inCb1.get_future();
      std::atomic<bool> h1Done {false};
      std::atomic<bool> cb1Done {false};

      router->registerAsyncRequestHandler("h1",
                                          [&](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &req, mcp::jsonrpc::Responder resp) -> void
                                          {
                                            inH1.set_value();
                                            REQUIRE(inCb1Fut.wait_for(std::chrono::seconds {2}) == std::future_status::ready);
                                            router->waitForActiveCallbacks();
                                            h1Done.store(true, std::memory_order_release);
                                            mcp::jsonrpc::SuccessResponse ok;
                                            ok.id = req.id;
                                            ok.result = mcp::jsonrpc::JsonValue::object();
                                            static_cast<void>(resp.respond(mcp::jsonrpc::Response {std::move(ok)}));
                                          });

      mcp::jsonrpc::Request req1;
      req1.id = std::int64_t {1};
      req1.method = "ping";
      router->sendRequest(ctx,
                          std::move(req1),
                          {},
                          [&](mcp::jsonrpc::Response) -> void
                          {
                            inCb1.set_value();
                            std::this_thread::sleep_for(std::chrono::milliseconds {20});
                            router->stop("from-cb1");
                            cb1Done.store(true, std::memory_order_release);
                          });
      while (sent.load(std::memory_order_acquire) < 1)
      {
        std::this_thread::yield();
      }
      mcp::jsonrpc::Request inReq;
      inReq.id = std::int64_t {2};
      inReq.method = "h1";
      router->dispatchInbound(ctx, inReq, mcp::detail::Completion<mcp::jsonrpc::Response>([](mcp::detail::Completion<mcp::jsonrpc::Response>::Result) -> void {}));
      REQUIRE(inH1.get_future().wait_for(std::chrono::seconds {2}) == std::future_status::ready);
      mcp::jsonrpc::SuccessResponse ok1;
      ok1.id = std::int64_t {1};
      ok1.result = mcp::jsonrpc::JsonValue::object();
      REQUIRE(router->dispatchResponse(ctx, mcp::jsonrpc::Response {ok1}));

      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {3};
      while ((!h1Done.load(std::memory_order_acquire) || !cb1Done.load(std::memory_order_acquire)) && std::chrono::steady_clock::now() < deadline)
      {
        std::this_thread::sleep_for(std::chrono::milliseconds {5});
      }
      REQUIRE(h1Done.load(std::memory_order_acquire));
      REQUIRE(cb1Done.load(std::memory_order_acquire));
      router->stop("cleanup");
      router.reset();
      rt->shutdown();
    }

    // (d) R8-4: onProgress capture is destroyed before Router::stop() and ~Router() return.
    {
      mcp::runtime::RuntimeOptions rtOpts;
      rtOpts.ioThreads = 1;
      rtOpts.handlerThreads = 1;
      rtOpts.blockingThreads = 1;
      auto rt = mcp::runtime::Runtime::create(rtOpts);
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      std::atomic<int> sent {0};
      router->setOutboundMessageSender([&sent](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void { sent.fetch_add(1, std::memory_order_acq_rel); });
      const mcp::jsonrpc::RequestContext ctx {};
      std::atomic<int> alive {0};
      struct Probe
      {
        std::atomic<int> *counter;
        explicit Probe(std::atomic<int> *c)
          : counter(c)
        {
          counter->fetch_add(1, std::memory_order_acq_rel);
        }
        ~Probe() { counter->fetch_sub(1, std::memory_order_acq_rel); }
      };
      auto probe = std::make_shared<Probe>(&alive);
      {
        mcp::jsonrpc::Request req1;
        req1.id = std::int64_t {1};
        req1.method = "ping";
        mcp::jsonrpc::JsonValue req1Params(jsoncons::json_object_arg);
        mcp::jsonrpc::JsonValue req1Meta(jsoncons::json_object_arg);
        req1Meta.insert_or_assign("progressToken", "pt_r8_4");
        req1Params.insert_or_assign("_meta", std::move(req1Meta));
        req1.params = std::move(req1Params);
        mcp::jsonrpc::OutboundRequestOptions opts;
        opts.onProgress = [probe](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::ProgressUpdate &) -> void { static_cast<void>(probe); };
        router->sendRequest(ctx, std::move(req1), std::move(opts), [](mcp::jsonrpc::Response) -> void {});
      }
      probe.reset();
      while (sent.load(std::memory_order_acquire) < 1)
      {
        std::this_thread::yield();
      }
      mcp::jsonrpc::Notification progressNotif;
      progressNotif.method = "notifications/progress";
      mcp::jsonrpc::JsonValue progressParams(jsoncons::json_object_arg);
      progressParams.insert_or_assign("progressToken", "pt_r8_4");
      progressParams.insert_or_assign("progress", 1.0);
      progressNotif.params = std::move(progressParams);
      router->dispatchNotification(ctx, progressNotif);
      router->stop("done");
      CHECK(alive.load(std::memory_order_acquire) == 0);
      router.reset();
      CHECK(alive.load(std::memory_order_acquire) == 0);
      rt->shutdown();
    }

    // (e) R9-3: a handlerExecutor that throws while dispatchInbound() posts the handler: every request is answered once and no handler runs.
    {
      for (int round = 0; round < 5; ++round)
      {
        boost::asio::io_context ioCtx;
        boost::asio::io_context handlerCtx;
        boost::asio::io_context blockingCtx;
        auto ioGuard = boost::asio::make_work_guard(ioCtx);
        auto handlerGuard = boost::asio::make_work_guard(handlerCtx);
        auto blockingGuard = boost::asio::make_work_guard(blockingCtx);
        auto shouldThrow = std::make_shared<std::atomic<bool>>(false);
        // The handler is posted on the thread that calls dispatchInbound(): only that post throws.
        auto throwOnThread = std::make_shared<std::atomic<std::thread::id>>(std::this_thread::get_id());
        std::thread ioWorker([&]() -> void { ioCtx.run(); });
        std::thread handlerWorker([&]() -> void { handlerCtx.run(); });
        std::thread blockingWorker([&]() -> void { blockingCtx.run(); });
        auto rt = mcp::runtime::Runtime::adopt(
          ioCtx.get_executor(), boost::asio::any_io_executor(ThrowingExec {handlerCtx.get_executor(), shouldThrow, throwOnThread}), blockingCtx.get_executor());
        mcp::jsonrpc::RouterOptions rOpts;
        rOpts.runtime = rt;
        auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
        std::atomic<int> handlerCalls {0};
        router->registerAsyncRequestHandler("echo",
                                            [&handlerCalls](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &req, mcp::jsonrpc::Responder resp) -> void
                                            {
                                              handlerCalls.fetch_add(1, std::memory_order_acq_rel);
                                              mcp::jsonrpc::SuccessResponse ok;
                                              ok.id = req.id;
                                              ok.result = mcp::jsonrpc::JsonValue::object();
                                              static_cast<void>(resp.respond(mcp::jsonrpc::Response {std::move(ok)}));
                                            });
        const mcp::jsonrpc::RequestContext ctx {};
        shouldThrow->store(true, std::memory_order_release);
        std::atomic<int> completed {0};
        for (int i = 1; i <= 16; ++i)
        {
          mcp::jsonrpc::Request req;
          req.id = std::int64_t {i};
          req.method = "echo";
          router->dispatchInbound(ctx,
                                  req,
                                  mcp::detail::Completion<mcp::jsonrpc::Response>([&completed](mcp::detail::Completion<mcp::jsonrpc::Response>::Result) -> void
                                                                                  { completed.fetch_add(1, std::memory_order_acq_rel); }));
        }
        std::thread stopThread([&]() -> void { router->stop("r9-3"); });
        stopThread.join();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {2};
        while (completed.load(std::memory_order_acquire) < 16 && std::chrono::steady_clock::now() < deadline)
        {
          std::this_thread::sleep_for(std::chrono::milliseconds {2});
        }
        CHECK(completed.load(std::memory_order_acquire) == 16);
        CHECK(handlerCalls.load(std::memory_order_acquire) == 0);
        router.reset();
        rt->shutdown();
        ioGuard.reset();
        handlerGuard.reset();
        blockingGuard.reset();
        ioWorker.join();
        handlerWorker.join();
        blockingWorker.join();
      }
    }
  }

  SECTION("R11-1..R11-5: Level-1 tail guards, manual stop drain loop, and manual protocol serialization")
  {
    // (a) R11-1/R11-2: external dispatchRequest handler calling stop() vs handler-thread ResponseCallback calling waitForActiveCallbacks() on 1-handler-thread runtime.
    {
      mcp::runtime::RuntimeOptions rtOpts;
      rtOpts.ioThreads = 1;
      rtOpts.handlerThreads = 1;
      rtOpts.blockingThreads = 1;
      auto rt = mcp::runtime::Runtime::create(rtOpts);
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      std::atomic<int> sent {0};
      router->setOutboundMessageSender([&sent](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void { sent.fetch_add(1, std::memory_order_acq_rel); });
      const mcp::jsonrpc::RequestContext ctx {};

      std::promise<void> inCb1;
      std::promise<void> inH1;
      auto inH1Fut = inH1.get_future();
      std::atomic<bool> cb1Done {false};
      std::atomic<bool> h1Done {false};

      router->registerAsyncRequestHandler("h1",
                                          [&](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &req, mcp::jsonrpc::Responder resp) -> void
                                          {
                                            inH1.set_value();
                                            std::this_thread::sleep_for(std::chrono::milliseconds {20});
                                            router->stop("from-h1");
                                            h1Done.store(true, std::memory_order_release);
                                            mcp::jsonrpc::SuccessResponse ok;
                                            ok.id = req.id;
                                            ok.result = mcp::jsonrpc::JsonValue::object();
                                            static_cast<void>(resp.respond(mcp::jsonrpc::Response {std::move(ok)}));
                                          });
      router->registerAsyncRequestHandler("queued",
                                          [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &req, mcp::jsonrpc::Responder resp) -> void
                                          {
                                            mcp::jsonrpc::SuccessResponse ok;
                                            ok.id = req.id;
                                            ok.result = mcp::jsonrpc::JsonValue::object();
                                            static_cast<void>(resp.respond(mcp::jsonrpc::Response {std::move(ok)}));
                                          });

      mcp::jsonrpc::Request req1;
      req1.id = std::int64_t {1};
      req1.method = "ping";
      router->sendRequest(ctx,
                          std::move(req1),
                          {},
                          [&](mcp::jsonrpc::Response) -> void
                          {
                            inCb1.set_value();
                            REQUIRE(inH1Fut.wait_for(std::chrono::seconds {2}) == std::future_status::ready);
                            router->waitForActiveCallbacks();
                            cb1Done.store(true, std::memory_order_release);
                          });
      while (sent.load(std::memory_order_acquire) < 1)
      {
        std::this_thread::yield();
      }
      mcp::jsonrpc::SuccessResponse ok1;
      ok1.id = std::int64_t {1};
      ok1.result = mcp::jsonrpc::JsonValue::object();
      REQUIRE(router->dispatchResponse(ctx, mcp::jsonrpc::Response {ok1}));
      REQUIRE(inCb1.get_future().wait_for(std::chrono::seconds {2}) == std::future_status::ready);

      mcp::jsonrpc::Request qReq;
      qReq.id = std::int64_t {2};
      qReq.method = "queued";
      router->dispatchInbound(ctx, qReq, mcp::detail::Completion<mcp::jsonrpc::Response>([](mcp::detail::Completion<mcp::jsonrpc::Response>::Result) -> void {}));

      mcp::jsonrpc::Request h1Req;
      h1Req.id = std::int64_t {3};
      h1Req.method = "h1";
      auto h1Fut = router->dispatchRequest(ctx, h1Req);
      REQUIRE(h1Fut.wait_for(std::chrono::seconds {2}) == std::future_status::ready);
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {3};
      while ((!h1Done.load(std::memory_order_acquire) || !cb1Done.load(std::memory_order_acquire)) && std::chrono::steady_clock::now() < deadline)
      {
        std::this_thread::sleep_for(std::chrono::milliseconds {5});
      }
      CHECK(h1Done.load(std::memory_order_acquire));
      CHECK(cb1Done.load(std::memory_order_acquire));
      router.reset();
      rt->shutdown();
    }

    // (b) R11-4/R11-5: live manual runtime concurrent poll() + stop() drains callbacks completely and serializes protocol state.
    for (int round = 0; round < 10; ++round)
    {
      auto rt = mcp::runtime::Runtime::manual();
      mcp::jsonrpc::RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<mcp::jsonrpc::Router>(rOpts);
      router->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
      router->registerAsyncRequestHandler("echo",
                                          [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &req, mcp::jsonrpc::Responder resp) -> void
                                          {
                                            mcp::jsonrpc::SuccessResponse ok;
                                            ok.id = req.id;
                                            ok.result = mcp::jsonrpc::JsonValue::object();
                                            static_cast<void>(resp.respond(mcp::jsonrpc::Response {std::move(ok)}));
                                          });
      const mcp::jsonrpc::RequestContext ctx {};
      std::atomic<bool> stopDone {false};
      std::atomic<int> lateAfterStop {0};
      for (int i = 1; i <= 8; ++i)
      {
        mcp::jsonrpc::Request req;
        req.id = std::int64_t {i};
        req.method = "ping";
        router->sendRequest(ctx,
                            std::move(req),
                            {},
                            [&](mcp::jsonrpc::Response) -> void
                            {
                              if (stopDone.load(std::memory_order_acquire))
                              {
                                lateAfterStop.fetch_add(1, std::memory_order_acq_rel);
                              }
                            });
      }
      static_cast<void>(rt->poll());
      for (int i = 1; i <= 8; ++i)
      {
        mcp::jsonrpc::SuccessResponse ok;
        ok.id = std::int64_t {i};
        ok.result = mcp::jsonrpc::JsonValue::object();
        REQUIRE(router->dispatchResponse(ctx, mcp::jsonrpc::Response {ok}));
        mcp::jsonrpc::Request inReq;
        inReq.id = std::int64_t {100 + i};
        inReq.method = "echo";
        router->dispatchInbound(ctx, inReq, mcp::detail::Completion<mcp::jsonrpc::Response>([](mcp::detail::Completion<mcp::jsonrpc::Response>::Result) -> void {}));
      }
      std::thread pollThread([&]() -> void { static_cast<void>(rt->poll()); });
      router->stop("r11-manual");
      stopDone.store(true, std::memory_order_release);
      pollThread.join();
      CHECK(lateAfterStop.load(std::memory_order_acquire) == 0);
      router.reset();
      rt->shutdown();
    }
  }

  SECTION("a completion that another thread delivers is waited for by stop, and two stopping deliveries do not wait for each other")
  {
    const RequestContext ctx {};

    // (a) stop() does not return while another thread is still inside a completion the router delivers.
    {
      mcp::runtime::RuntimeOptions rtOpts;
      rtOpts.ioThreads = 1;
      rtOpts.handlerThreads = 1;
      rtOpts.blockingThreads = 1;
      auto rt = mcp::runtime::Runtime::create(rtOpts);
      RouterOptions rOpts;
      rOpts.runtime = rt;
      Router router(rOpts);
      router.setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

      std::promise<void> inCompletion;
      std::promise<void> release;
      auto releaseFut = release.get_future().share();
      std::atomic<bool> completionDone {false};
      std::atomic<bool> doneAtStopReturn {false};

      router.asyncSendRequest(ctx,
                              makeRequest(1, "ping"),
                              {},
                              mcp::detail::Completion<Response>(
                                [&inCompletion, releaseFut, &completionDone](mcp::detail::Completion<Response>::Result) -> void
                                {
                                  inCompletion.set_value();
                                  releaseFut.wait();
                                  completionDone.store(true, std::memory_order_release);
                                }));
      std::thread responder([&router, &ctx]() -> void { static_cast<void>(router.dispatchResponse(ctx, makeSuccess(RequestId {std::int64_t {1}}))); });
      REQUIRE(inCompletion.get_future().wait_for(kBound) == std::future_status::ready);

      std::thread stopper(
        [&router, &completionDone, &doneAtStopReturn]() -> void
        {
          router.stop("stop-during-delivery");
          doneAtStopReturn.store(completionDone.load(std::memory_order_acquire), std::memory_order_release);
        });
      std::this_thread::sleep_for(std::chrono::milliseconds {20});
      release.set_value();
      stopper.join();
      responder.join();
      CHECK(doneAtStopReturn.load(std::memory_order_acquire));
      rt->shutdown();
    }

    // (b) A completion on one thread and a response callback on the handler thread both stop the
    //     router: neither stop waits for the other, while the runtime runs and after its shutdown.
    for (const bool shutdownFirst : {false, true})
    {
      for (const bool completionStopsOutboundOnly : {false, true})
      {
        mcp::runtime::RuntimeOptions rtOpts;
        rtOpts.ioThreads = 1;
        rtOpts.handlerThreads = 1;
        rtOpts.blockingThreads = 1;
        auto rt = mcp::runtime::Runtime::create(rtOpts);
        RouterOptions rOpts;
        rOpts.runtime = rt;
        auto router = std::make_shared<Router>(rOpts);
        std::atomic<int> sent {0};
        router->setOutboundMessageSender([&sent](const RequestContext &, const Message &) -> void { sent.fetch_add(1, std::memory_order_acq_rel); });

        std::promise<void> inCallback;
        std::promise<void> inCompletion;
        std::promise<void> go;
        auto goFut = go.get_future().share();
        std::atomic<bool> callbackDone {false};
        std::atomic<bool> completionDone {false};

        router->sendRequest(ctx,
                            makeRequest(1, "ping"),
                            OutboundRequestOptions {},
                            [&router, &inCallback, goFut, &callbackDone](Response) -> void
                            {
                              inCallback.set_value();
                              goFut.wait();
                              router->stop("from-callback");
                              callbackDone.store(true, std::memory_order_release);
                            });
        router->asyncSendRequest(ctx,
                                 makeRequest(2, "ping"),
                                 {},
                                 mcp::detail::Completion<Response>(
                                   [&router, &inCompletion, goFut, &completionDone, completionStopsOutboundOnly](mcp::detail::Completion<Response>::Result) -> void
                                   {
                                     inCompletion.set_value();
                                     goFut.wait();
                                     if (completionStopsOutboundOnly)
                                     {
                                       router->stopOutboundRequests("from-completion");
                                     }
                                     else
                                     {
                                       router->stop("from-completion");
                                     }
                                     completionDone.store(true, std::memory_order_release);
                                   }));
        while (sent.load(std::memory_order_acquire) < 2)
        {
          std::this_thread::yield();
        }

        REQUIRE(router->dispatchResponse(ctx, makeSuccess(RequestId {std::int64_t {1}})));
        REQUIRE(inCallback.get_future().wait_for(kBound) == std::future_status::ready);
        std::thread responder([&router, &ctx]() -> void { static_cast<void>(router->dispatchResponse(ctx, makeSuccess(RequestId {std::int64_t {2}}))); });
        REQUIRE(inCompletion.get_future().wait_for(kBound) == std::future_status::ready);

        std::thread shutdownThread;
        if (shutdownFirst)
        {
          shutdownThread = std::thread([&rt]() -> void { rt->shutdown(); });
          while (!rt->isShutdown())
          {
            std::this_thread::yield();
          }
        }
        go.set_value();
        responder.join();
        if (shutdownThread.joinable())
        {
          shutdownThread.join();
        }
        const auto deadline = std::chrono::steady_clock::now() + kBound;
        while (!callbackDone.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
        {
          std::this_thread::sleep_for(std::chrono::milliseconds {1});
        }
        CHECK(callbackDone.load(std::memory_order_acquire));
        CHECK(completionDone.load(std::memory_order_acquire));
        router->stop("cleanup");
        router.reset();
        rt->shutdown();
      }
    }
  }
}

TEST_CASE("router: stop waits for a completion delivered through a Responder or for a refused request", "[concurrency][cm]")
{
  const RequestContext ctx {};
  mcp::runtime::RuntimeOptions rtOpts;
  rtOpts.ioThreads = 1;
  rtOpts.handlerThreads = 1;
  rtOpts.blockingThreads = 1;
  auto rt = mcp::runtime::Runtime::create(rtOpts);
  RouterOptions rOpts;
  rOpts.runtime = rt;
  Router router(rOpts);

  std::promise<void> inCompletion;
  std::promise<void> release;
  auto releaseFut = release.get_future().share();
  std::atomic<bool> completionDone {false};
  std::atomic<bool> doneAtStopReturn {false};
  mcp::detail::Completion<Response> completion(
    [&inCompletion, releaseFut, &completionDone](const mcp::detail::Completion<Response>::Result &) -> void
    {
      inCompletion.set_value();
      releaseFut.wait();
      completionDone.store(true, std::memory_order_release);
    });

  std::thread deliverer;
  SECTION("a Responder used on a user thread")
  {
    std::promise<Responder> parked;
    router.registerAsyncRequestHandler("park", [&parked](const RequestContext &, const Request &, Responder responder) -> void { parked.set_value(std::move(responder)); });
    router.dispatchInbound(ctx, makeRequest(1, "park"), std::move(completion));
    auto parkedFut = parked.get_future();
    REQUIRE(parkedFut.wait_for(kBound) == std::future_status::ready);
    deliverer = std::thread([responder = parkedFut.get()]() mutable -> void { static_cast<void>(responder.respond(makeSuccess(RequestId {std::int64_t {1}}))); });
  }
  SECTION("a request for an unknown method")
  {
    deliverer = std::thread([&router, &ctx, refused = std::move(completion)]() mutable -> void { router.dispatchInbound(ctx, makeRequest(1, "unknown"), std::move(refused)); });
  }
  REQUIRE(inCompletion.get_future().wait_for(kBound) == std::future_status::ready);

  std::thread stopper(
    [&router, &completionDone, &doneAtStopReturn]() -> void
    {
      router.stop("stop-during-delivery");
      doneAtStopReturn.store(completionDone.load(std::memory_order_acquire), std::memory_order_release);
    });
  std::this_thread::sleep_for(std::chrono::milliseconds {20});
  release.set_value();
  stopper.join();
  deliverer.join();
  CHECK(doneAtStopReturn.load(std::memory_order_acquire));
  rt->shutdown();
}

TEST_CASE("router: an outbound request id that is still in flight is refused however many ids were used since", "[concurrency][cm]")
{
  const RequestContext ctx {};
  mcp::runtime::RuntimeOptions rtOpts;
  rtOpts.ioThreads = 1;
  rtOpts.handlerThreads = 1;
  rtOpts.blockingThreads = 1;
  auto rt = mcp::runtime::Runtime::create(rtOpts);
  RouterOptions rOpts;
  rOpts.runtime = rt;
  Router router(rOpts);
  router.setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

  auto first = router.sendRequest(ctx, makeRequest(1, "ping"));

  // More ids than the router remembers as used in a session (65,536).
  constexpr std::int64_t kLastId = 70000;
  std::int64_t answered = 0;
  for (std::int64_t id = 2; id <= kLastId; ++id)
  {
    const auto pending = router.sendRequest(ctx, makeRequest(id, "ping"));
    answered += router.dispatchResponse(ctx, makeSuccess(RequestId {id})) ? 1 : 0;
  }
  REQUIRE(answered == kLastId - 1);

  auto duplicate = router.sendRequest(ctx, makeRequest(1, "ping"));
  REQUIRE(duplicate.wait_for(kBound) == std::future_status::ready);
  CHECK(errorMessageOf(duplicate.get()).find("Duplicate outbound request id") != std::string::npos);
  CHECK(first.wait_for(std::chrono::seconds {0}) == std::future_status::timeout);

  REQUIRE(router.dispatchResponse(ctx, makeSuccess(RequestId {std::int64_t {1}})));
  REQUIRE(first.wait_for(kBound) == std::future_status::ready);
  CHECK(std::holds_alternative<SuccessResponse>(first.get()));

  router.stop("done");
  rt->shutdown();
}

TEST_CASE("router: a legacy handler's deferred future is answered", "[concurrency][cm]")
{
  const RequestContext ctx {};
  std::shared_ptr<mcp::runtime::Runtime> rt;
  SECTION("threaded runtime")
  {
    mcp::runtime::RuntimeOptions rtOpts;
    rtOpts.ioThreads = 1;
    rtOpts.handlerThreads = 1;
    rtOpts.blockingThreads = 1;
    rt = mcp::runtime::Runtime::create(rtOpts);
  }
  SECTION("manual runtime")
  {
    rt = mcp::runtime::Runtime::manual();
  }
  RouterOptions rOpts;
  rOpts.runtime = rt;
  Router router(rOpts);

  // The function of a deferred future runs only when someone asks for its value.
  router.registerRequestHandler("deferred",
                                [](const RequestContext &, const Request &request) -> std::future<Response>
                                { return std::async(std::launch::deferred, [id = request.id]() -> Response { return makeSuccess(id); }); });

  // 1 = success, 2 = anything else.
  std::atomic<int> outcome {0};
  router.dispatchInbound(ctx,
                         makeRequest(1, "deferred"),
                         mcp::detail::Completion<Response>(
                           [&outcome](const mcp::detail::Completion<Response>::Result &result) -> void
                           {
                             const auto *response = std::get_if<Response>(&result);
                             outcome.store(response != nullptr && std::holds_alternative<SuccessResponse>(*response) ? 1 : 2, std::memory_order_release);
                           }));

  const auto deadline = std::chrono::steady_clock::now() + kBound;
  while (outcome.load(std::memory_order_acquire) == 0 && std::chrono::steady_clock::now() < deadline)
  {
    if (rt->isManual())
    {
      static_cast<void>(rt->poll());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds {1});
  }
  CHECK(outcome.load(std::memory_order_acquire) == 1);

  router.stop("done");
  rt->shutdown();
}

TEST_CASE("router: on a manual runtime handlers that wait for the router's callbacks run one after the other", "[concurrency][cm]")
{
  const RequestContext ctx {};
  auto rt = mcp::runtime::Runtime::manual();
  RouterOptions rOpts;
  rOpts.runtime = rt;
  Router router(rOpts);

  // Only the polling thread touches these.
  constexpr int kHandlers = 200;
  int depth = 0;
  int maxDepth = 0;
  int completed = 0;
  router.registerAsyncRequestHandler("wait",
                                     [&router, &depth, &maxDepth](const RequestContext &, const Request &request, Responder responder) -> void
                                     {
                                       ++depth;
                                       maxDepth = depth > maxDepth ? depth : maxDepth;
                                       router.waitForActiveCallbacks();
                                       static_cast<void>(responder.respond(makeSuccess(request.id)));
                                       --depth;
                                     });
  for (int id = 1; id <= kHandlers; ++id)
  {
    router.dispatchInbound(
      ctx, makeRequest(id, "wait"), mcp::detail::Completion<Response>([&completed](const mcp::detail::Completion<Response>::Result &) -> void { ++completed; }));
  }

  const auto deadline = std::chrono::steady_clock::now() + kBound;
  while (completed < kHandlers && std::chrono::steady_clock::now() < deadline)
  {
    static_cast<void>(rt->poll());
  }
  CHECK(completed == kHandlers);
  CHECK(maxDepth == 1);

  router.stop("done");
  rt->shutdown();
}

TEST_CASE("router: a Responder that outlives the router does not keep the runtime alive", "[concurrency][cm]")
{
  const RequestContext ctx {};
  mcp::runtime::RuntimeOptions rtOpts;
  rtOpts.ioThreads = 1;
  rtOpts.handlerThreads = 1;
  rtOpts.blockingThreads = 1;
  auto rt = mcp::runtime::Runtime::create(rtOpts);
  const std::weak_ptr<mcp::runtime::Runtime> weakRuntime = rt;
  RouterOptions rOpts;
  rOpts.runtime = rt;
  auto router = std::make_unique<Router>(std::move(rOpts));

  std::promise<Responder> parked;
  router->registerAsyncRequestHandler("park", [&parked](const RequestContext &, const Request &, Responder responder) -> void { parked.set_value(std::move(responder)); });
  std::atomic<int> completions {0};
  router->dispatchInbound(
    ctx,
    makeRequest(1, "park"),
    mcp::detail::Completion<Response>([&completions](const mcp::detail::Completion<Response>::Result &) -> void { completions.fetch_add(1, std::memory_order_acq_rel); }));
  auto parkedFut = parked.get_future();
  REQUIRE(parkedFut.wait_for(kBound) == std::future_status::ready);
  Responder kept = parkedFut.get();

  // The destructor answers the request; the handler thread lets go of the router a moment later.
  router.reset();
  CHECK(completions.load(std::memory_order_acquire) == 1);
  rt.reset();
  const auto deadline = std::chrono::steady_clock::now() + kBound;
  while (!weakRuntime.expired() && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds {1});
  }
  CHECK(weakRuntime.expired());

  static_cast<void>(kept.respond(makeSuccess(RequestId {std::int64_t {1}})));
  CHECK(completions.load(std::memory_order_acquire) == 1);
}

TEST_CASE("router: sendRequestInline calls the sender inside the call and delivers one completion", "[concurrency][cm]")
{
  using Result = mcp::detail::Completion<Response>::Result;
  const RequestContext ctx {};

  SECTION("threaded runtime")
  {
    mcp::runtime::RuntimeOptions rtOpts;
    rtOpts.ioThreads = 1;
    rtOpts.handlerThreads = 1;
    rtOpts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(rtOpts);
    RouterOptions rOpts;
    rOpts.runtime = rt;
    Router router(rOpts);

    std::atomic<int> sent {0};
    std::atomic<bool> sentOnCallingThread {false};
    router.setOutboundMessageSender(
      [&sent, &sentOnCallingThread, caller = std::this_thread::get_id()](const RequestContext &, const Message &) -> void
      {
        sentOnCallingThread.store(std::this_thread::get_id() == caller, std::memory_order_release);
        sent.fetch_add(1, std::memory_order_acq_rel);
      });

    std::atomic<int> completions {0};
    std::atomic<bool> answeredWithSuccess {false};
    router.sendRequestInline(ctx,
                             makeRequest(1, "ping"),
                             {},
                             mcp::detail::Completion<Response>(
                               [&completions, &answeredWithSuccess](const Result &result) -> void
                               {
                                 answeredWithSuccess.store(std::holds_alternative<Response>(result) && std::holds_alternative<SuccessResponse>(std::get<Response>(result)),
                                                           std::memory_order_release);
                                 completions.fetch_add(1, std::memory_order_acq_rel);
                               }));
    CHECK(sent.load(std::memory_order_acquire) == 1);
    CHECK(sentOnCallingThread.load(std::memory_order_acquire));
    CHECK(completions.load(std::memory_order_acquire) == 0);

    REQUIRE(router.dispatchResponse(ctx, makeSuccess(RequestId {std::int64_t {1}})));
    CHECK(completions.load(std::memory_order_acquire) == 1);
    CHECK(answeredWithSuccess.load(std::memory_order_acquire));

    // A stopped router refuses the request inside the call and writes nothing.
    router.stop("stopped for the test");
    std::atomic<int> refusals {0};
    std::string refusal;
    router.sendRequestInline(ctx,
                             makeRequest(2, "ping"),
                             {},
                             mcp::detail::Completion<Response>(
                               [&refusals, &refusal](const Result &result) -> void
                               {
                                 if (std::holds_alternative<Response>(result))
                                 {
                                   refusal = errorMessageOf(std::get<Response>(result));
                                 }
                                 refusals.fetch_add(1, std::memory_order_acq_rel);
                               }));
    CHECK(refusals.load(std::memory_order_acquire) == 1);
    CHECK(refusal == "stopped for the test");
    CHECK(sent.load(std::memory_order_acquire) == 1);
    CHECK(completions.load(std::memory_order_acquire) == 1);
    rt->shutdown();
  }

  SECTION("manual runtime: the send waits for poll()")
  {
    auto rt = mcp::runtime::Runtime::manual();
    RouterOptions rOpts;
    rOpts.runtime = rt;
    Router router(rOpts);

    std::atomic<int> sent {0};
    router.setOutboundMessageSender([&sent](const RequestContext &, const Message &) -> void { sent.fetch_add(1, std::memory_order_acq_rel); });
    std::atomic<int> completions {0};
    router.sendRequestInline(
      ctx, makeRequest(1, "ping"), {}, mcp::detail::Completion<Response>([&completions](const Result &) -> void { completions.fetch_add(1, std::memory_order_acq_rel); }));
    CHECK(sent.load(std::memory_order_acquire) == 0);
    static_cast<void>(rt->poll());
    CHECK(sent.load(std::memory_order_acquire) == 1);

    REQUIRE(router.dispatchResponse(ctx, makeSuccess(RequestId {std::int64_t {1}})));
    static_cast<void>(rt->poll());
    CHECK(completions.load(std::memory_order_acquire) == 1);
    router.stop("done");
    rt->shutdown();
  }
}

TEST_CASE("router: queueCallback runs callbacks in order, one at a time, and stop waits for them", "[concurrency][cm]")
{
  const RequestContext ctx {};
  mcp::runtime::RuntimeOptions rtOpts;
  rtOpts.ioThreads = 1;
  rtOpts.handlerThreads = 2;
  rtOpts.blockingThreads = 1;
  auto rt = mcp::runtime::Runtime::create(rtOpts);
  std::atomic<int> reports {0};
  RouterOptions rOpts;
  rOpts.runtime = rt;
  rOpts.errorReporter = [&reports](const mcp::sdk::ErrorEvent &) -> void { reports.fetch_add(1, std::memory_order_acq_rel); };
  Router router(rOpts);
  router.setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

  std::mutex orderMutex;
  std::vector<int> order;
  std::atomic<int> active {0};
  std::atomic<bool> overlapped {false};
  const auto record = [&orderMutex, &order, &active, &overlapped](int value) -> void
  {
    if (active.fetch_add(1, std::memory_order_acq_rel) != 0)
    {
      overlapped.store(true, std::memory_order_release);
    }
    {
      const std::scoped_lock lock(orderMutex);
      order.push_back(value);
    }
    active.fetch_sub(1, std::memory_order_acq_rel);
  };

  std::promise<void> firstEntered;
  std::promise<void> releaseFirst;
  auto releaseFut = releaseFirst.get_future().share();
  router.queueCallback(
    [&firstEntered, releaseFut, &record]() -> void
    {
      firstEntered.set_value();
      releaseFut.wait();
      record(1);
    });
  // A response callback and a second generic callback queue behind the first.
  router.sendRequest(ctx, makeRequest(1, "ping"), {}, [&record](const Response &) -> void { record(2); });
  REQUIRE(router.dispatchResponse(ctx, makeSuccess(RequestId {std::int64_t {1}})));
  router.queueCallback([&record]() -> void { record(3); });
  REQUIRE(firstEntered.get_future().wait_for(kBound) == std::future_status::ready);

  std::size_t ranAtStopReturn = 0;
  std::thread stopper(
    [&router, &orderMutex, &order, &ranAtStopReturn]() -> void
    {
      router.stop("stop-with-queued-callbacks");
      const std::scoped_lock lock(orderMutex);
      ranAtStopReturn = order.size();
    });
  std::this_thread::sleep_for(std::chrono::milliseconds {20});
  releaseFirst.set_value();
  stopper.join();
  CHECK(ranAtStopReturn == 3);
  {
    const std::scoped_lock lock(orderMutex);
    CHECK(order == std::vector<int> {1, 2, 3});
  }
  CHECK_FALSE(overlapped.load(std::memory_order_acquire));

  // A callback queued after stop() still runs; what it throws goes to the error reporter.
  std::promise<void> late;
  router.queueCallback(
    [&late]() -> void
    {
      late.set_value();
      throw std::runtime_error("queued-callback-boom");
    });
  CHECK(late.get_future().wait_for(kBound) == std::future_status::ready);
  router.waitForActiveCallbacks();
  CHECK(reports.load(std::memory_order_acquire) == 1);
  rt->shutdown();
}

TEST_CASE("router: stopInboundRequests fails what has not started and refuses what arrives later and leaves a running handler alone", "[concurrency][cm]")
{
  mcp::runtime::RuntimeOptions rtOpts;
  rtOpts.ioThreads = 1;
  rtOpts.handlerThreads = 1;
  rtOpts.blockingThreads = 1;
  const auto rt = mcp::runtime::Runtime::create(rtOpts);

  RouterOptions opts;
  opts.runtime = rt;
  Router router(opts);

  struct Held
  {
    std::promise<void> enteredPromise;
    std::promise<void> releasePromise;
    std::shared_future<void> released = releasePromise.get_future().share();
    std::atomic<int> calls {0};
  };
  const auto held = std::make_shared<Held>();
  std::future<void> entered = held->enteredPromise.get_future();
  router.registerAsyncRequestHandler("cm/hold",
                                     [held](const RequestContext &, const Request &request, Responder responder) -> void
                                     {
                                       if (held->calls.fetch_add(1) == 0)
                                       {
                                         held->enteredPromise.set_value();
                                         static_cast<void>(held->released.wait_for(kBound));
                                       }
                                       static_cast<void>(responder.respond(makeSuccess(request.id)));
                                     });

  struct Answers
  {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::pair<std::int64_t, Response>> all;
  };
  const auto answers = std::make_shared<Answers>();
  const auto dispatch = [&router, answers](std::int64_t id) -> void
  {
    router.dispatchInbound(RequestContext {},
                           makeRequest(id, "cm/hold"),
                           mcp::detail::Completion<Response>(
                             [answers, id](mcp::detail::Completion<Response>::Result result) -> void
                             {
                               if (auto *response = std::get_if<Response>(&result))
                               {
                                 const std::scoped_lock lock(answers->mutex);
                                 answers->all.emplace_back(id, std::move(*response));
                               }
                               answers->changed.notify_all();
                             }));
  };
  const auto waitForAnswers = [answers](std::size_t count) -> bool
  {
    std::unique_lock<std::mutex> lock(answers->mutex);
    return answers->changed.wait_for(lock, kBound, [&answers, count]() -> bool { return answers->all.size() >= count; });
  };
  const auto answerOf = [answers](std::int64_t id) -> std::optional<Response>
  {
    const std::scoped_lock lock(answers->mutex);
    for (const auto &answer : answers->all)
    {
      if (answer.first == id)
      {
        return answer.second;
      }
    }
    return std::nullopt;
  };

  dispatch(1);
  REQUIRE(entered.wait_for(kBound) == std::future_status::ready);
  dispatch(2);
  dispatch(3);

  // The handler of 1 runs; 2 and 3 wait for the one handler thread.
  CHECK(router.stopInboundRequests("inbound stopped") == 2U);
  REQUIRE(waitForAnswers(2));
  dispatch(4);
  REQUIRE(waitForAnswers(3));
  std::future<Response> direct = router.dispatchRequest(RequestContext {}, makeRequest(5, "cm/hold"));
  REQUIRE(direct.wait_for(kBound) == std::future_status::ready);
  CHECK(errorMessageOf(direct.get()) == "inbound stopped");
  // The refusal names the reason whatever else is wrong with the request: a method nobody
  // handles, the id of a request refused before, the id of the request whose handler runs.
  for (const std::pair<std::int64_t, std::string> &request : std::vector<std::pair<std::int64_t, std::string>> {{6, "cm/unknown"}, {5, "cm/hold"}, {1, "cm/hold"}})
  {
    CAPTURE(request.first, request.second);
    std::future<Response> refused = router.dispatchRequest(RequestContext {}, makeRequest(request.first, request.second));
    REQUIRE(refused.wait_for(kBound) == std::future_status::ready);
    CHECK(errorMessageOf(refused.get()) == "inbound stopped");
  }
  for (const std::int64_t id : {std::int64_t {2}, std::int64_t {3}, std::int64_t {4}})
  {
    CAPTURE(id);
    const std::optional<Response> answer = answerOf(id);
    REQUIRE(answer.has_value());
    CHECK(errorMessageOf(*answer) == "inbound stopped");
  }
  CHECK_FALSE(answerOf(1).has_value());

  // The handler that had started answers its request as before.
  held->releasePromise.set_value();
  REQUIRE(waitForAnswers(4));
  const std::optional<Response> first = answerOf(1);
  REQUIRE(first.has_value());
  CHECK(std::holds_alternative<SuccessResponse>(*first));
  router.waitForActiveCallbacks();
  CHECK(held->calls.load() == 1);
  rt->shutdown();
}
