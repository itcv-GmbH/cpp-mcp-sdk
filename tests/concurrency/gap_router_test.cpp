// Regressions for the router rows of the gap inventory
// (.mydocs/plans/plan-concurrency-model.md, Appendix A; registry
// tests/extensions/registry/gap_router.json).
//
// Every case asserts the behaviour the plan wants after its fix. A case tagged
// [cm-prefix] does not pass on the code it was written against.

#include <algorithm>
#include <atomic>
#include <cerrno>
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
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if !defined(_WIN32)
#  include <fcntl.h>
#  include <sys/resource.h>
#  include <unistd.h>
#endif

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/thread_pool.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/detail/completion.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/jsonrpc/detail/router_sync_hook.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>

#include "cm_support.hpp"

namespace
{

using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Message;
using mcp::jsonrpc::Request;
using mcp::jsonrpc::RequestContext;
using mcp::jsonrpc::RequestId;
using mcp::jsonrpc::Response;

/// Bound for an effect that must happen.
constexpr std::chrono::milliseconds kMustHappen {3000};
/// Workers of a router's completion pool, dedicated (src/jsonrpc/router.cpp:57) or
/// shared by the HTTP runner (src/server/streamable_http_runner.cpp:175).
constexpr std::size_t kCompletionWorkers = 4;
/// Twice the workers: every worker blocks and as many handler futures again wait in the queue.
constexpr std::int64_t kPendingHandlers = 2 * static_cast<std::int64_t>(kCompletionWorkers);

auto makeRequest(std::int64_t id, std::string method) -> Request
{
  Request request;
  request.id = id;
  request.method = std::move(method);
  return request;
}

auto makeSuccess(const RequestId &id) -> Response
{
  mcp::jsonrpc::SuccessResponse success;
  success.id = id;
  success.result = JsonValue::object();
  return Response {std::move(success)};
}

auto makeReadyFuture(Response response) -> std::future<Response>
{
  std::promise<Response> promise;
  promise.set_value(std::move(response));
  return promise.get_future();
}

auto isReady(const std::future<Response> &future, std::chrono::milliseconds limit) -> bool
{
  return future.wait_for(limit) == std::future_status::ready;
}

auto isSuccess(const Response &response) -> bool
{
  return std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response);
}

/// The message of an error response; empty for a success.
auto errorMessage(const Response &response) -> std::string
{
  if (const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&response))
  {
    return error->error.message;
  }
  return {};
}

/// What a router handed to its outbound sender.
class SentMessages
{
public:
  auto record(const Message &message) -> void
  {
    const std::scoped_lock lock(mutex_);
    messages_.push_back(message);
  }

  /// Requests with this id and, when @p method is not empty, this method.
  [[nodiscard]] auto requestCount(const RequestId &id, std::string_view method = {}) const -> std::size_t
  {
    const std::scoped_lock lock(mutex_);
    return static_cast<std::size_t>(std::count_if(messages_.begin(),
                                                  messages_.end(),
                                                  [&id, method](const Message &message) -> bool
                                                  {
                                                    const auto *request = std::get_if<Request>(&message);
                                                    return request != nullptr && request->id == id && (method.empty() || request->method == method);
                                                  }));
  }

private:
  mutable std::mutex mutex_;
  std::vector<Message> messages_;
};

auto recordingSender(const std::shared_ptr<SentMessages> &sent) -> mcp::jsonrpc::OutboundMessageSender
{
  return [sent](const RequestContext &, Message message) -> void { sent->record(message); };
}

/// Handler futures that the test completes. Whatever is still pending when this
/// goes out of scope is answered, so a failed REQUIRE never leaves a completion
/// worker blocked in handlerFuture.get(). Declare it after the router or server
/// it serves: it must be destroyed first.
class PendingReplies
{
public:
  PendingReplies() = default;
  ~PendingReplies() { releaseAll(); }

  PendingReplies(const PendingReplies &) = delete;
  PendingReplies(PendingReplies &&) = delete;
  auto operator=(const PendingReplies &) -> PendingReplies & = delete;
  auto operator=(PendingReplies &&) -> PendingReplies & = delete;

  auto next(const RequestId &id) -> std::future<Response>
  {
    const std::scoped_lock lock(mutex_);
    auto &entry = entries_.emplace_back(id, std::promise<Response> {});
    return entry.second.get_future();
  }

  [[nodiscard]] auto size() const -> std::size_t
  {
    const std::scoped_lock lock(mutex_);
    return entries_.size() + released_;
  }

  auto releaseAll() -> void
  {
    std::vector<std::pair<RequestId, std::promise<Response>>> entries;
    {
      const std::scoped_lock lock(mutex_);
      entries.swap(entries_);
      released_ += entries.size();
    }
    for (auto &entry : entries)
    {
      entry.second.set_value(makeSuccess(entry.first));
    }
  }

private:
  mutable std::mutex mutex_;
  std::vector<std::pair<RequestId, std::promise<Response>>> entries_;
  std::size_t released_ = 0;
};

auto pendingHandler(PendingReplies &pending) -> mcp::jsonrpc::RequestHandler
{
  return [&pending](const RequestContext &, const Request &request) -> std::future<Response> { return pending.next(request.id); };
}

auto readyHandler() -> mcp::jsonrpc::RequestHandler
{
  return [](const RequestContext &, const Request &request) -> std::future<Response> { return makeReadyFuture(makeSuccess(request.id)); };
}

/// Legacy initialize handshake, so that the server serves legacy requests.
auto initializeServer(mcp::server::Server &server) -> bool
{
  Request initialize = makeRequest(1, "initialize");
  initialize.params = JsonValue::object();
  (*initialize.params)["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  (*initialize.params)["capabilities"] = JsonValue::object();
  (*initialize.params)["clientInfo"] = JsonValue::object();
  (*initialize.params)["clientInfo"]["name"] = "gap-router-client";
  (*initialize.params)["clientInfo"]["version"] = "1.0.0";

  std::future<Response> response = server.handleRequest(RequestContext {}, initialize);
  if (!isReady(response, kMustHappen) || !isSuccess(response.get()))
  {
    return false;
  }

  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server.handleNotification(RequestContext {}, initialized);
  return true;
}

#if !defined(_WIN32)
/// Uses up every free file descriptor of the process, so that the next one a
/// library call asks for fails with EMFILE. The soft limit is lowered first so
/// that the number of descriptors held stays small; both are undone by release().
class DescriptorExhaustion
{
public:
  DescriptorExhaustion()
  {
    if (::getrlimit(RLIMIT_NOFILE, &saved_) != 0)
    {
      return;
    }
    struct rlimit lowered = saved_;
    lowered.rlim_cur = std::min<rlim_t>(saved_.rlim_cur, kSoftLimitCap);
    if (::setrlimit(RLIMIT_NOFILE, &lowered) != 0)
    {
      return;
    }
    lowered_ = true;

    while (descriptors_.size() <= kSoftLimitCap)
    {
      const int descriptor = ::open("/dev/null", O_RDONLY | O_CLOEXEC);  // NOLINT(cppcoreguidelines-pro-type-vararg)
      if (descriptor < 0)
      {
        exhausted_ = errno == EMFILE;
        return;
      }
      descriptors_.push_back(descriptor);
    }
  }

  ~DescriptorExhaustion() { release(); }

  DescriptorExhaustion(const DescriptorExhaustion &) = delete;
  DescriptorExhaustion(DescriptorExhaustion &&) = delete;
  auto operator=(const DescriptorExhaustion &) -> DescriptorExhaustion & = delete;
  auto operator=(DescriptorExhaustion &&) -> DescriptorExhaustion & = delete;

  [[nodiscard]] auto exhausted() const -> bool { return exhausted_; }

  auto release() -> void
  {
    for (const int descriptor : descriptors_)
    {
      static_cast<void>(::close(descriptor));
    }
    descriptors_.clear();
    if (lowered_)
    {
      static_cast<void>(::setrlimit(RLIMIT_NOFILE, &saved_));
      lowered_ = false;
    }
  }

private:
  static constexpr rlim_t kSoftLimitCap = 512;

  struct rlimit saved_ {};
  bool lowered_ = false;
  bool exhausted_ = false;
  std::vector<int> descriptors_;
};
#endif

/// Where an injected pool was destroyed. The deleter never destroys the pool on
/// its own worker: that would join the running thread from itself and free the
/// pool under it (src/jsonrpc/router.cpp:98-101), so it hands the pool to a
/// helper thread and records the event instead.
struct PoolDestruction
{
  std::mutex mutex;
  std::condition_variable changed;
  std::thread::id workerId;
  bool destroyed = false;
  bool onOwnWorker = false;
  std::thread helper;
};

auto makeObservedPool(const std::shared_ptr<PoolDestruction> &destruction) -> std::shared_ptr<boost::asio::thread_pool>
{
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  return std::shared_ptr<boost::asio::thread_pool>(new boost::asio::thread_pool(1),
                                                   [destruction](boost::asio::thread_pool *pool) -> void
                                                   {
                                                     std::unique_lock<std::mutex> lock(destruction->mutex);
                                                     const bool onOwnWorker = std::this_thread::get_id() == destruction->workerId;
                                                     if (onOwnWorker)
                                                     {
                                                       // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
                                                       destruction->helper = std::thread([pool]() -> void { delete pool; });
                                                     }
                                                     destruction->destroyed = true;
                                                     destruction->onOwnWorker = onOwnWorker;
                                                     lock.unlock();
                                                     destruction->changed.notify_all();
                                                     if (!onOwnWorker)
                                                     {
                                                       // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
                                                       delete pool;
                                                     }
                                                   });
}

}  // namespace

// G-05: a pending handler future pins a completion worker in handlerFuture.get()
// (src/jsonrpc/router.cpp:698); with four workers, four of them stall every
// later request of the router.
TEST_CASE("router: a ready request is answered while eight handler futures are pending", "[concurrency][gap][GAP-P-101]")
{
  mcp::jsonrpc::Router router;
  PendingReplies pending;
  router.registerRequestHandler("gap/slow", pendingHandler(pending));
  router.registerRequestHandler("ping", readyHandler());

  const RequestContext context;
  std::vector<std::future<Response>> slow;
  for (std::int64_t id = 1; id <= kPendingHandlers; ++id)
  {
    slow.push_back(router.dispatchRequest(context, makeRequest(id, "gap/slow")));
  }
  REQUIRE(pending.size() == static_cast<std::size_t>(kPendingHandlers));

  std::future<Response> ping = router.dispatchRequest(context, makeRequest(kPendingHandlers + 1, "ping"));
  const bool answeredWhilePending = isReady(ping, kMustHappen);
  pending.releaseAll();

  REQUIRE(answeredWhilePending);
  REQUIRE(isSuccess(ping.get()));
  for (auto &future : slow)
  {
    REQUIRE(isReady(future, kMustHappen));
    REQUIRE(isSuccess(future.get()));
  }
}

// G-05, across sessions: the HTTP runner gives every per-session router the same
// four-worker completion pool, so pending handler futures of one session stall
// the requests of every other session.
TEST_CASE("router: a ready request is answered while another router on the same completion pool has eight pending handler futures", "[concurrency][gap][GAP-P-102]")
{
  const auto completionPool = std::make_shared<boost::asio::thread_pool>(kCompletionWorkers);
  mcp::jsonrpc::RouterOptions options;
#if defined(_MSC_VER)
#  pragma warning(push)
#  pragma warning(disable : 4996)
#else
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
  options.completionPool = completionPool;
#if defined(_MSC_VER)
#  pragma warning(pop)
#else
#  pragma GCC diagnostic pop
#endif
  mcp::jsonrpc::Router busy(options);
  mcp::jsonrpc::Router idle(options);
  PendingReplies pending;
  busy.registerRequestHandler("gap/slow", pendingHandler(pending));
  idle.registerRequestHandler("ping", readyHandler());

  RequestContext busyContext;
  busyContext.sessionId = "gap-busy-session";
  RequestContext idleContext;
  idleContext.sessionId = "gap-idle-session";

  std::vector<std::future<Response>> slow;
  for (std::int64_t id = 1; id <= kPendingHandlers; ++id)
  {
    slow.push_back(busy.dispatchRequest(busyContext, makeRequest(id, "gap/slow")));
  }
  REQUIRE(pending.size() == static_cast<std::size_t>(kPendingHandlers));

  std::future<Response> ping = idle.dispatchRequest(idleContext, makeRequest(1, "ping"));
  const bool answeredWhilePending = isReady(ping, kMustHappen);
  pending.releaseAll();

  REQUIRE(answeredWhilePending);
  REQUIRE(isSuccess(ping.get()));
  for (auto &future : slow)
  {
    REQUIRE(isReady(future, kMustHappen));
    REQUIRE(isSuccess(future.get()));
  }
}

// G-33: Server::stop() completes no inbound promise (src/server/server.cpp:350-398);
// only ~Router does (src/jsonrpc/router.cpp:425-436).
TEST_CASE("server: stop() answers an inbound request whose handler future is still pending", "[concurrency][gap][GAP-P-103]")
{
  const std::shared_ptr<mcp::server::Server> server = mcp::server::Server::create(mcp::server::ServerConfiguration {});
  PendingReplies pending;
  server->registerRequestHandler("gap/pending", pendingHandler(pending));
  REQUIRE(initializeServer(*server));

  std::future<Response> inbound = server->handleRequest(RequestContext {}, makeRequest(2, "gap/pending"));
  REQUIRE(pending.size() == 1);
  REQUIRE_FALSE(isReady(inbound, std::chrono::milliseconds {0}));

  server->stop();
  const bool answeredByStop = isReady(inbound, kMustHappen);
  pending.releaseAll();

  REQUIRE(answeredByStop);
  REQUIRE_FALSE(errorMessage(inbound.get()).empty());
}

// G-18, the dangling timer: stopTimeoutWorker() stops, joins and destroys the
// dedicated timeout pool (src/jsonrpc/router.cpp:1170-1190) without touching the
// timers that requests still in flight have armed on it (src/jsonrpc/router.cpp:890-892).
// Completing such a request cancels a timer whose pool, and with it the timer
// service, is gone. The use of freed memory crashes a Release build and is
// reported by AddressSanitizer.
TEST_CASE("router: a late response after stop does not touch a cancelled timeout timer", "[concurrency][gap][GAP-N-103]")
{
  mcp::jsonrpc::Router router;
  const auto sent = std::make_shared<SentMessages>();
  router.setOutboundMessageSender(recordingSender(sent));

  mcp::jsonrpc::OutboundRequestOptions options;
  options.timeout = std::chrono::seconds {60};
  std::future<Response> future = router.sendRequest(RequestContext {}, makeRequest(1, "gap/answered"), options);
  REQUIRE(sent->requestCount(RequestId {std::int64_t {1}}) == 1);

  router.stop();

  REQUIRE(isReady(future, kMustHappen));
  REQUIRE_FALSE(isSuccess(future.get()));
  REQUIRE_FALSE(router.dispatchResponse(RequestContext {}, makeSuccess(RequestId {std::int64_t {1}})));
}

// G-16: dispatchResponse calls options_.errorReporter without checking it
// (src/jsonrpc/router.cpp:1086); an unset reporter is allowed
// (include/mcp/jsonrpc/router_options.hpp:19-21).
TEST_CASE("router: a late task result whose cancel cannot be sent does not throw without an error reporter", "[concurrency][gap][GAP-N-101]")
{
  mcp::jsonrpc::Router router;
  const auto sent = std::make_shared<SentMessages>();
  router.setOutboundMessageSender(
    [sent](const RequestContext &, Message message) -> void
    {
      const auto *request = std::get_if<Request>(&message);
      const bool isCancel = request != nullptr && request->method == "tasks/cancel";
      sent->record(message);
      if (isCancel)
      {
        throw std::runtime_error("gap: the peer is gone");
      }
    });

  Request call = makeRequest(1, "tools/call");
  call.params = JsonValue::object();
  (*call.params)["name"] = "gap-tool";
  (*call.params)["task"] = JsonValue::object();
  mcp::jsonrpc::OutboundRequestOptions options;
  options.timeout = std::chrono::milliseconds {20};
  std::future<Response> future = router.sendRequest(RequestContext {}, call, options);

  // The timeout publishes the pending task cancellation before it completes the future.
  REQUIRE(isReady(future, kMustHappen));
  REQUIRE(errorMessage(future.get()) == "Request timed out.");

  mcp::jsonrpc::SuccessResponse lateResult;
  lateResult.id = std::int64_t {1};
  lateResult.result = JsonValue::object();
  lateResult.result["task"] = JsonValue::object();
  lateResult.result["task"]["taskId"] = "gap-task";
  lateResult.result["task"]["status"] = "working";

  bool delivered = true;
  std::string escaped;
  try
  {
    delivered = router.dispatchResponse(RequestContext {}, Response {lateResult});
  }
  catch (const std::exception &error)
  {
    escaped = std::string("std::exception: ") + error.what();
  }
  catch (...)
  {
    escaped = "an exception not derived from std::exception";
  }

  REQUIRE(sent->requestCount(RequestId {std::string("cancel:1")}, "tasks/cancel") == 1);
  INFO("escaped from dispatchResponse: " << escaped);
  REQUIRE(escaped.empty());
  REQUIRE_FALSE(delivered);
}

// G-17: sendRequest registers the request (src/jsonrpc/router.cpp:984) and then
// arms its timeout (:991). When arming throws, the registration stays and counts
// against maxConcurrentInFlightRequests. Arming is made to throw by leaving no
// file descriptor for the reactor that the first timer of a fresh timeout pool
// creates (src/jsonrpc/router.cpp:890).
TEST_CASE("router: a request whose timeout cannot be armed leaves no in-flight entry behind", "[concurrency][gap][GAP-N-102]")
{
#if defined(_WIN32)
  SUCCEED("POSIX only: forcing the failure needs POSIX descriptor limits");
#else
  boost::asio::thread_pool freshPool(1);
  mcp::jsonrpc::RouterOptions routerOptions;
  routerOptions.maxConcurrentInFlightRequests = 1;
  routerOptions.runtime = mcp::runtime::Runtime::adopt(freshPool.get_executor(), freshPool.get_executor(), freshPool.get_executor());
  mcp::jsonrpc::Router router(routerOptions);
  const auto sent = std::make_shared<SentMessages>();
  router.setOutboundMessageSender(recordingSender(sent));
  const RequestContext context;

  mcp::jsonrpc::OutboundRequestOptions armed;
  armed.timeout = std::chrono::seconds {30};
  bool exhausted = false;
  bool firstThrew = false;
  std::string firstThrow;
  std::future<Response> first;
  {
    DescriptorExhaustion exhaustion;
    exhausted = exhaustion.exhausted();
    try
    {
      first = router.sendRequest(context, makeRequest(1, "gap/unarmed"), armed);
    }
    catch (const std::exception &error)
    {
      firstThrew = true;
      firstThrow = error.what();
    }
  }
  REQUIRE(exhausted);

  // The arming failed: the call threw, or its future holds an error.
  INFO("sendRequest threw: " << firstThrow);
  const bool firstFailed = firstThrew || (first.valid() && isReady(first, std::chrono::milliseconds {0}) && !isSuccess(first.get()));
  REQUIRE(firstFailed);

  const std::shared_future<Response> second = router.sendRequest(context, makeRequest(2, "gap/next")).share();
  const bool secondCompletedAtOnce = second.wait_for(std::chrono::milliseconds {0}) == std::future_status::ready;
  INFO("the next request completed at once with: " << (secondCompletedAtOnce ? errorMessage(second.get()) : std::string("nothing")));
  REQUIRE(sent->requestCount(RequestId {std::int64_t {2}}) == 1);
  REQUIRE_FALSE(secondCompletedAtOnce);
  REQUIRE(router.dispatchResponse(context, makeSuccess(RequestId {std::int64_t {2}})));
  REQUIRE(second.wait_for(kMustHappen) == std::future_status::ready);
  REQUIRE(isSuccess(second.get()));
#endif
}

// G-30: seenOutboundRequestIds_ keeps every outbound id for the router's life
// (src/jsonrpc/router.cpp:830). Under 2026-07-28 only ids still awaiting a
// response are forbidden (the rule dispatchRequest applies inbound,
// src/jsonrpc/router.cpp:609-613), so an answered id may be used again.
TEST_CASE("router: an outbound id is accepted again once its response arrived under the 2026-07-28 revision", "[concurrency][gap][GAP-P-105]")
{
  mcp::jsonrpc::Router router;
  const auto sent = std::make_shared<SentMessages>();
  router.setOutboundMessageSender(recordingSender(sent));
  RequestContext context;
  context.protocolVersion = std::string(mcp::sdk::kProtocolVersion20260728);
  const RequestId reusedId = std::int64_t {7};

  std::future<Response> first = router.sendRequest(context, makeRequest(7, "gap/first"));
  REQUIRE(router.dispatchResponse(context, makeSuccess(reusedId)));
  REQUIRE(isReady(first, kMustHappen));
  REQUIRE(isSuccess(first.get()));

  const std::shared_future<Response> second = router.sendRequest(context, makeRequest(7, "gap/again")).share();
  const bool secondCompletedAtOnce = second.wait_for(std::chrono::milliseconds {0}) == std::future_status::ready;
  INFO("the reused id completed at once with: " << (secondCompletedAtOnce ? errorMessage(second.get()) : std::string("nothing")));
  REQUIRE(sent->requestCount(reusedId, "gap/again") == 1);
  REQUIRE_FALSE(secondCompletedAtOnce);
  REQUIRE(router.dispatchResponse(context, makeSuccess(reusedId)));
  REQUIRE(second.wait_for(kMustHappen) == std::future_status::ready);
  REQUIRE(isSuccess(second.get()));

  // G-30 FIFO order hygiene: erasing an id (e.g. via failed timeout arming or late ignored
  // response) must also remove its FIFO order node so re-inserting that id is not prematurely
  // evicted when the 65536-entry bound fills.
#if !defined(_WIN32)
  {
    boost::asio::thread_pool singlePool(1);
    mcp::jsonrpc::RouterOptions opts;
    opts.runtime = mcp::runtime::Runtime::adopt(singlePool.get_executor(), singlePool.get_executor(), singlePool.get_executor());
    mcp::jsonrpc::Router legacyRouter(opts);
    legacyRouter.setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
    const RequestContext legacyCtx;

    // Force id 1 to be inserted into seenOutboundRequestIds_ and then erased via arming failure.
    {
      DescriptorExhaustion exhaustion;
      REQUIRE(exhaustion.exhausted());
      mcp::jsonrpc::OutboundRequestOptions armed;
      armed.timeout = std::chrono::seconds {30};
      auto failedFirst = legacyRouter.sendRequest(legacyCtx, makeRequest(1, "gap/arm-fail"), armed);
      REQUIRE(isReady(failedFirst, kMustHappen));
      REQUIRE_FALSE(isSuccess(failedFirst.get()));
    }

    // Fill 65535 distinct legacy ids (2..65536), then re-insert id 1 as the 65536th entry,
    // then insert id 65537 (which must evict id 2 — the oldest live entry — NOT id 1!).
    for (std::int64_t id = 2; id <= 65536; ++id)
    {
      auto f = legacyRouter.sendRequest(legacyCtx, makeRequest(id, "gap/fill"));
      REQUIRE(legacyRouter.dispatchResponse(legacyCtx, makeSuccess(RequestId {id})));
      REQUIRE(isReady(f, kMustHappen));
    }
    {
      auto reinsertOne = legacyRouter.sendRequest(legacyCtx, makeRequest(1, "gap/reinsert-1"));
      REQUIRE(legacyRouter.dispatchResponse(legacyCtx, makeSuccess(RequestId {std::int64_t {1}})));
      REQUIRE(isReady(reinsertOne, kMustHappen));
      REQUIRE(isSuccess(reinsertOne.get()));
    }
    {
      auto evictOldest = legacyRouter.sendRequest(legacyCtx, makeRequest(65537, "gap/evict-2"));
      REQUIRE(legacyRouter.dispatchResponse(legacyCtx, makeSuccess(RequestId {std::int64_t {65537}})));
      REQUIRE(isReady(evictOldest, kMustHappen));
      REQUIRE(isSuccess(evictOldest.get()));
    }
    // Id 1 is the second-newest entry and MUST still be rejected as a duplicate in legacy mode!
    auto duplicateOne = legacyRouter.sendRequest(legacyCtx, makeRequest(1, "gap/dup-1"));
    REQUIRE(isReady(duplicateOne, kMustHappen));
    REQUIRE_FALSE(isSuccess(duplicateOne.get()));

    singlePool.stop();
    singlePool.join();
  }
#endif
}

// G-20: a router keeps its injected timeout pool in options_ until its members
// are destroyed (src/jsonrpc/router.cpp:504-505); only a destruction inside its
// own timer handler hands its pools to a helper thread, and that handoff takes
// timeoutPool_ but not options_.timeoutPool (:451-466). Here the router is the
// pool's last owner and is destroyed by a task on that pool's worker. Inside a
// timer handler the handoff turns the last release into a race that the helper
// thread nearly always wins, so that path cannot be forced from a test.
TEST_CASE("router: an injected timeout pool whose last owner is the router is not destroyed on its own worker", "[concurrency][gap][GAP-N-104]")
{
  const auto destruction = std::make_shared<PoolDestruction>();
  std::shared_ptr<boost::asio::thread_pool> pool = makeObservedPool(destruction);
  const auto executor = pool->get_executor();

  mcp::jsonrpc::RouterOptions options;
#if defined(_MSC_VER)
#  pragma warning(push)
#  pragma warning(disable : 4996)
#else
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
  options.timeoutPool = pool;
  auto router = std::make_unique<mcp::jsonrpc::Router>(options);
  options.timeoutPool.reset();
#if defined(_MSC_VER)
#  pragma warning(pop)
#else
#  pragma GCC diagnostic pop
#endif
  // RouterOptions::timeoutPool is a deprecated no-op (D7), so Router retains zero reference to it.
  REQUIRE(pool.use_count() == 1L);

  const auto sent = std::make_shared<SentMessages>();
  router->setOutboundMessageSender(recordingSender(sent));

  mcp::jsonrpc::OutboundRequestOptions armed;
  armed.timeout = std::chrono::seconds {60};
  std::future<Response> pendingRequest = router->sendRequest(RequestContext {}, makeRequest(1, "gap/pending"), armed);
  REQUIRE(sent->requestCount(RequestId {std::int64_t {1}}) == 1);

  const auto routerDestroyed = std::make_shared<std::promise<void>>();
  std::future<void> routerDestroyedFuture = routerDestroyed->get_future();
  boost::asio::post(executor,
                    [destruction, routerDestroyed, owned = std::move(router)]() mutable -> void
                    {
                      {
                        const std::scoped_lock lock(destruction->mutex);
                        destruction->workerId = std::this_thread::get_id();
                      }
                      owned.reset();
                      routerDestroyed->set_value();
                    });

  const bool destroyedRouter = routerDestroyedFuture.wait_for(kMustHappen) == std::future_status::ready;
  pool.reset();

  bool destroyedPool = false;
  bool onOwnWorker = false;
  {
    std::unique_lock<std::mutex> lock(destruction->mutex);
    destroyedPool = destruction->changed.wait_for(lock, kMustHappen, [&destruction]() -> bool { return destruction->destroyed; });
    onOwnWorker = destruction->onOwnWorker;
  }
  if (destruction->helper.joinable())
  {
    destruction->helper.join();
  }

  REQUIRE(destroyedRouter);
  REQUIRE(isReady(pendingRequest, std::chrono::milliseconds {0}));
  REQUIRE_FALSE(isSuccess(pendingRequest.get()));
  REQUIRE(destroyedPool);
  REQUIRE_FALSE(onOwnWorker);
}

// G-19: a request issued after or concurrently with stop() / stopOutboundRequests()
// never writes to the sender after stop returns or after its future is completed.
TEST_CASE("router: a request sent after stop writes nothing to the sender", "[concurrency][gap][GAP-N-105]")
{
  {
    mcp::jsonrpc::Router router;
    const auto sent = std::make_shared<SentMessages>();
    router.setOutboundMessageSender(recordingSender(sent));

    router.stop("router stopped for GAP-N-105");

    std::future<Response> afterStop = router.sendRequest(RequestContext {}, makeRequest(99, "gap/after-stop"));
    REQUIRE(isReady(afterStop, kMustHappen));
    REQUIRE(errorMessage(afterStop.get()) == "router stopped for GAP-N-105");
    REQUIRE(sent->requestCount(RequestId {std::int64_t {99}}) == 0);
  }

  // Deterministic handoff: while an in-flight sendRequest is inside OutboundMessageSender,
  // stopOutboundRequests() must wait for that sender call to finish rather than completing
  // the future and returning while the sender is still writing.
  {
    struct InFlightSendGate
    {
      std::mutex mutex;
      std::condition_variable cv;
      bool senderEntered = false;
      bool allowSenderExit = false;
      bool stopReturned = false;
      bool stopReturnedDuringSend = false;
    };
    const auto gate = std::make_shared<InFlightSendGate>();
    mcp::jsonrpc::Router router;
    router.setOutboundMessageSender(
      [gate](const RequestContext &, const Message &) -> void
      {
        std::unique_lock<std::mutex> lock(gate->mutex);
        gate->senderEntered = true;
        gate->cv.notify_all();
        gate->cv.wait(lock, [&gate]() -> bool { return gate->allowSenderExit; });
        gate->stopReturnedDuringSend = gate->stopReturned;
      });

    std::future<Response> sendResultFuture;
    std::thread senderThread([&router, &sendResultFuture]() -> void { sendResultFuture = router.sendRequest(RequestContext {}, makeRequest(1, "gap/in-flight-send")); });

    {
      std::unique_lock<std::mutex> lock(gate->mutex);
      REQUIRE(gate->cv.wait_for(lock, kMustHappen, [&gate]() -> bool { return gate->senderEntered; }));
    }

    std::thread stopperThread(
      [&router, gate]() -> void
      {
        router.stopOutboundRequests("router stopped for GAP-N-105");
        const std::scoped_lock lock(gate->mutex);
        gate->stopReturned = true;
        gate->cv.notify_all();
      });

    bool prematureStopReturn = false;
    {
      std::unique_lock<std::mutex> lock(gate->mutex);
      prematureStopReturn = gate->cv.wait_for(lock, std::chrono::milliseconds {25}, [&gate]() -> bool { return gate->stopReturned; });
      gate->allowSenderExit = true;
    }
    gate->cv.notify_all();

    senderThread.join();
    stopperThread.join();

    REQUIRE_FALSE(prematureStopReturn);
    {
      const std::scoped_lock lock(gate->mutex);
      REQUIRE_FALSE(gate->stopReturnedDuringSend);
    }
    REQUIRE(sendResultFuture.valid());
    REQUIRE(isReady(sendResultFuture, std::chrono::milliseconds {0}));
    REQUIRE(errorMessage(sendResultFuture.get()) == "router stopped for GAP-N-105");
  }

  // Concurrent multi-sender stress: 4 sender threads race against stopOutboundRequests().
  for (int round = 0; round < 32; ++round)
  {
    mcp::jsonrpc::Router router;
    std::atomic<bool> stopReturned {false};
    std::atomic<std::size_t> postStopWrites {0};
    router.setOutboundMessageSender(
      [&stopReturned, &postStopWrites](const RequestContext &, const Message &) -> void
      {
        std::this_thread::yield();
        if (stopReturned.load(std::memory_order_acquire))
        {
          postStopWrites.fetch_add(1, std::memory_order_relaxed);
        }
      });

    std::mutex startMutex;
    std::condition_variable startCv;
    std::size_t readyThreads = 0;
    bool start = false;
    constexpr std::size_t kSenderThreads = 4;
    constexpr std::int64_t kPerThread = 24;

    std::vector<std::thread> senders;
    senders.reserve(kSenderThreads);
    for (std::size_t t = 0; t < kSenderThreads; ++t)
    {
      senders.emplace_back(
        [&, t]() -> void
        {
          {
            std::unique_lock<std::mutex> lock(startMutex);
            ++readyThreads;
            startCv.notify_all();
            startCv.wait(lock, [&]() -> bool { return start; });
          }
          const std::int64_t base = static_cast<std::int64_t>(t + 1) * 1000;
          for (std::int64_t i = 0; i < kPerThread; ++i)
          {
            std::future<Response> fut = router.sendRequest(RequestContext {}, makeRequest(base + i, "gap/stress"));
            static_cast<void>(fut);
          }
        });
    }

    std::thread stopper(
      [&]() -> void
      {
        {
          std::unique_lock<std::mutex> lock(startMutex);
          ++readyThreads;
          startCv.notify_all();
          startCv.wait(lock, [&]() -> bool { return start; });
        }
        std::this_thread::yield();
        router.stopOutboundRequests("router stopped for GAP-N-105");
        stopReturned.store(true, std::memory_order_release);
      });

    {
      std::unique_lock<std::mutex> lock(startMutex);
      startCv.wait(lock, [&]() -> bool { return readyThreads == kSenderThreads + 1; });
      start = true;
    }
    startCv.notify_all();

    for (auto &th : senders)
    {
      th.join();
    }
    stopper.join();
    REQUIRE(postStopWrites.load(std::memory_order_acquire) == 0U);
  }
}

namespace
{

/// The router of the G-75 case, its only owner, and what its dropping request handler saw.
struct DroppingHandlerRig
{
  std::mutex mutex;
  std::shared_ptr<mcp::jsonrpc::Router> owner;
  std::future<Response> answer;
  bool handlerRan = false;
  bool destroyedInHandler = false;
  std::vector<std::string> reportedErrors;
};

/// The id a response answers; empty when an error response carries none.
auto answeredId(const Response &response) -> std::optional<RequestId>
{
  if (const auto *success = std::get_if<mcp::jsonrpc::SuccessResponse>(&response))
  {
    return success->id;
  }
  return std::get<mcp::jsonrpc::ErrorResponse>(response).id;
}

}  // namespace

// G-75: dispatchRequest goes on using the router after its request handler
// returned (src/jsonrpc/router.cpp:658, then ensureCompletionPool at :660, which
// locks inboundState_->mutex at :528 and copies options_.errorReporter at :539).
// The handler releases the last owner, so ~Router has run when it returns. Plan
// 6.5: dropping the last handle inside one of the object's own callbacks is legal.
// The router is idle (its completion pool does not exist yet), like the matrix
// cell router/idle/request-handler/drop.
TEST_CASE("router: a request handler that releases the last owner of the router returns and its request is answered", "[concurrency][gap][GAP-P-110]")
{
  const auto rig = std::make_shared<DroppingHandlerRig>();
  mcp::jsonrpc::RouterOptions options;
  options.errorReporter = [rig](const mcp::sdk::ErrorEvent &event) -> void
  {
    const std::scoped_lock lock(rig->mutex);
    rig->reportedErrors.emplace_back(std::string(event.component()) + ": " + std::string(event.message()));
  };
  rig->owner = std::make_shared<mcp::jsonrpc::Router>(std::move(options));
  mcp::jsonrpc::Router *const router = rig->owner.get();

  // Only the router holds this witness: it expires when ~Router has destroyed the handlers.
  auto witness = std::make_shared<int>(0);
  const std::weak_ptr<int> routerAlive = witness;
  router->registerRequestHandler(
    "gap/witness", [witness = std::move(witness)](const RequestContext &, const Request &request) -> std::future<Response> { return makeReadyFuture(makeSuccess(request.id)); });
  router->registerRequestHandler("gap/drop",
                                 [rig, routerAlive](const RequestContext &, const Request &request) -> std::future<Response>
                                 {
                                   std::shared_ptr<mcp::jsonrpc::Router> last;
                                   {
                                     const std::scoped_lock lock(rig->mutex);
                                     last = std::move(rig->owner);
                                     rig->handlerRan = true;
                                   }
                                   last.reset();  // ~Router runs here, inside the router's own callback.
                                   {
                                     const std::scoped_lock lock(rig->mutex);
                                     rig->destroyedInHandler = routerAlive.expired();
                                   }
                                   return makeReadyFuture(makeSuccess(request.id));
                                 });

  // A transport thread delivers the request, as an I/O thread would.
  const bool returned = cm_support::completesWithin(kMustHappen,
                                                    [router, rig]() -> void
                                                    {
                                                      std::future<Response> answer = router->dispatchRequest(RequestContext {}, makeRequest(1, "gap/drop"));
                                                      const std::scoped_lock lock(rig->mutex);
                                                      rig->answer = std::move(answer);
                                                    });
  if (!returned)
  {
    cm_support::failAndAbandon("dispatchRequest did not return after its request handler released the last owner of the router");
  }

  bool handlerRan = false;
  bool destroyedInHandler = false;
  std::future<Response> answer;
  {
    const std::scoped_lock lock(rig->mutex);
    handlerRan = rig->handlerRan;
    destroyedInHandler = rig->destroyedInHandler;
    answer = std::move(rig->answer);
  }
  REQUIRE(handlerRan);
  REQUIRE(destroyedInHandler);
  REQUIRE(answer.valid());
  REQUIRE(isReady(answer, kMustHappen));
  const Response response = answer.get();
  std::size_t reportedErrors = 0;
  {
    const std::scoped_lock lock(rig->mutex);
    reportedErrors = rig->reportedErrors.size();
  }
  INFO("error response: " << errorMessage(response) << "; reported errors: " << reportedErrors);
  REQUIRE((isSuccess(response) || !errorMessage(response).empty()));
  REQUIRE(answeredId(response) == std::optional<RequestId> {RequestId {std::int64_t {1}}});
}

// G-78: two concurrent stops in Router::stopOutboundRequests used to empty the in-flight table
// under the lock and complete promises after releasing it, allowing the second caller to return
// before every outbound future was ready.
TEST_CASE("router: two concurrent stopOutboundRequests callers both return only after every outbound future is ready", "[concurrency][gap][GAP-P-111]")
{
  constexpr std::int64_t kRequestCount = 64;
  for (int round = 0; round < 20; ++round)
  {
    mcp::jsonrpc::Router router;
    router.setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

    std::vector<std::shared_future<Response>> futures;
    futures.reserve(static_cast<std::size_t>(kRequestCount));
    for (std::int64_t id = 1; id <= kRequestCount; ++id)
    {
      mcp::jsonrpc::OutboundRequestOptions opts;
      if ((id % 2) == 0)
      {
        opts.timeout = std::chrono::seconds {60};
      }
      futures.push_back(router.sendRequest(RequestContext {}, makeRequest(id, "gap/race"), opts).share());
    }

    std::mutex gateMutex;
    std::condition_variable gateCv;
    int arrived = 0;
    bool go = false;
    bool firstSawUnready = false;
    bool secondSawUnready = false;

    auto stopAndCheck = [&](bool &sawUnready, const char *reason) -> void
    {
      {
        std::unique_lock<std::mutex> lock(gateMutex);
        ++arrived;
        gateCv.notify_all();
        gateCv.wait(lock, [&]() -> bool { return go; });
      }
      router.stopOutboundRequests(reason);
      for (const auto &fut : futures)
      {
        if (fut.wait_for(std::chrono::seconds {0}) != std::future_status::ready)
        {
          sawUnready = true;
          break;
        }
      }
    };

    std::thread first([&]() -> void { stopAndCheck(firstSawUnready, "concurrent stop 1"); });
    std::thread second([&]() -> void { stopAndCheck(secondSawUnready, "concurrent stop 2"); });
    {
      std::unique_lock<std::mutex> lock(gateMutex);
      gateCv.wait(lock, [&]() -> bool { return arrived == 2; });
      go = true;
    }
    gateCv.notify_all();
    first.join();
    second.join();

    REQUIRE_FALSE(firstSawUnready);
    REQUIRE_FALSE(secondSawUnready);
  }
}

// ---- An inbound request whose handler is starting ---------------------------------------------

namespace
{

constexpr std::string_view kStartingMethod = "gap/starting";
constexpr std::string_view kShuttingDownReason = "Server is shutting down.";

/// Holds the thread that is about to call the handler of a kStartingMethod request at the
/// router's RouterSyncPoint::kInboundHandlerStarting until release(); the hook is installed while
/// this lives. Declare it after the router it observes.
class HeldHandlerStart
{
public:
  HeldHandlerStart()
  {
    const std::shared_ptr<State> state = state_;
    mcp::jsonrpc::detail::setRouterSyncHook(
      [state](mcp::jsonrpc::detail::RouterSyncPoint point, const Request &request) -> void
      {
        if (point != mcp::jsonrpc::detail::RouterSyncPoint::kInboundHandlerStarting || request.method != kStartingMethod)
        {
          return;
        }
        std::unique_lock<std::mutex> lock(state->mutex);
        state->starting = true;
        state->changed.notify_all();
        static_cast<void>(state->changed.wait_for(lock, kMustHappen, [&state]() -> bool { return state->released; }));
      });
  }

  ~HeldHandlerStart()
  {
    release();
    mcp::jsonrpc::detail::setRouterSyncHook({});
  }

  HeldHandlerStart(const HeldHandlerStart &) = delete;
  HeldHandlerStart(HeldHandlerStart &&) = delete;
  auto operator=(const HeldHandlerStart &) -> HeldHandlerStart & = delete;
  auto operator=(HeldHandlerStart &&) -> HeldHandlerStart & = delete;

  /// Waits (at most kMustHappen) until a thread is held before the handler call.
  [[nodiscard]] auto awaitStarting() const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->changed.wait_for(lock, kMustHappen, [this]() -> bool { return state_->starting; });
  }

  auto release() const -> void
  {
    {
      const std::scoped_lock lock(state_->mutex);
      state_->released = true;
    }
    state_->changed.notify_all();
  }

private:
  struct State
  {
    std::mutex mutex;
    std::condition_variable changed;
    bool starting = false;
    bool released = false;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

/// An asynchronous handler that answers at once with a success.
auto answeringAsyncHandler() -> mcp::jsonrpc::AsyncRequestHandler
{
  return [](const RequestContext &, const Request &request, mcp::jsonrpc::Responder responder) -> void { static_cast<void>(responder.respond(makeSuccess(request.id))); };
}

/// A completion that hands its outcome to @p answer: the response, or an error response that
/// carries the completion's error message.
auto completionInto(const std::shared_ptr<std::promise<Response>> &answer, const RequestId &id) -> mcp::detail::Completion<Response>
{
  return mcp::detail::Completion<Response>(
    [answer, id](mcp::detail::Completion<Response>::Result result) -> void
    {
      if (std::holds_alternative<Response>(result))
      {
        answer->set_value(std::get<Response>(result));
        return;
      }
      mcp::jsonrpc::ErrorResponse error;
      error.id = id;
      error.error.message = std::get<mcp::detail::Completion<Response>::Error>(result).message;
      answer->set_value(Response {std::move(error)});
    });
}

}  // namespace

// A runner's stop makes each server take no inbound request any more and then fails every
// request whose handler does not run. A request whose handler a thread is just starting counts
// as running from the moment the router handed it to that thread: the stop leaves it to its
// handler, whose answer is the one the peer gets.
TEST_CASE("router: a request whose handler is starting when the router stops taking inbound requests and fails the others gets its handler's answer", "[concurrency][gap]")
{
  bool queued = true;
  SECTION("the handler queued on the handler executor (dispatchInbound)") {}
  SECTION("the handler called on the dispatching thread (dispatchRequest)")
  {
    queued = false;
  }

  mcp::jsonrpc::Router router;
  router.registerAsyncRequestHandler(std::string(kStartingMethod), answeringAsyncHandler());
  const HeldHandlerStart held;
  const auto answer = std::make_shared<std::promise<Response>>();
  std::future<Response> answered = answer->get_future();
  std::thread dispatcher;
  if (queued)
  {
    router.dispatchInbound(RequestContext {}, makeRequest(7, std::string(kStartingMethod)), completionInto(answer, RequestId {std::int64_t {7}}));
  }
  else
  {
    dispatcher = std::thread([&router, answer]() -> void { answer->set_value(router.dispatchRequest(RequestContext {}, makeRequest(7, std::string(kStartingMethod))).get()); });
  }
  const bool starting = held.awaitStarting();

  // What a runner's stop does to each server before it stops the transport.
  static_cast<void>(router.stopInboundRequests(kShuttingDownReason));
  static_cast<void>(router.abortAllInboundRequests(kShuttingDownReason));
  held.release();

  const bool done = isReady(answered, kMustHappen);
  if (dispatcher.joinable())
  {
    dispatcher.join();
  }
  REQUIRE(starting);
  REQUIRE(done);
  const Response response = answered.get();
  INFO("error response: " << errorMessage(response));
  CHECK(isSuccess(response));
}

// The mark that a request's handler runs is set on the thread that runs the handler, when that
// thread takes the request: a queued handler start that never runs leaves the request unmarked,
// and the router's stop answers it.
TEST_CASE("router: a request whose queued handler start never runs is answered by the router's stop", "[concurrency][gap]")
{
  SECTION("on a manual runtime that is never polled")
  {
    mcp::jsonrpc::RouterOptions options;
    options.runtime = mcp::runtime::Runtime::manual();
    mcp::jsonrpc::Router router(options);
    router.registerAsyncRequestHandler(std::string(kStartingMethod), answeringAsyncHandler());
    const auto answer = std::make_shared<std::promise<Response>>();
    std::future<Response> answered = answer->get_future();
    router.dispatchInbound(RequestContext {}, makeRequest(8, std::string(kStartingMethod)), completionInto(answer, RequestId {std::int64_t {8}}));
    REQUIRE_FALSE(isReady(answered, std::chrono::milliseconds {0}));

    router.stop();
    REQUIRE(isReady(answered, kMustHappen));
    const Response response = answered.get();
    INFO("error response: " << errorMessage(response));
    CHECK_FALSE(isSuccess(response));
  }
  SECTION("on a runtime shut down while the handler start waits in its queue")
  {
    mcp::runtime::RuntimeOptions runtimeOptions;
    runtimeOptions.handlerThreads = 1;
    const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(runtimeOptions);
    mcp::jsonrpc::RouterOptions options;
    options.runtime = runtime;
    mcp::jsonrpc::Router router(options);
    router.registerAsyncRequestHandler(std::string(kStartingMethod), answeringAsyncHandler());

    // The only handler thread waits, so the handler start queues behind it.
    const auto blockerEntered = std::make_shared<std::promise<void>>();
    std::future<void> blockerRunning = blockerEntered->get_future();
    std::promise<void> releaseBlocker;
    const std::shared_future<void> blockerReleased = releaseBlocker.get_future().share();
    boost::asio::post(runtime->handlerExecutor(),
                      [blockerEntered, blockerReleased]() -> void
                      {
                        blockerEntered->set_value();
                        static_cast<void>(blockerReleased.wait_for(kMustHappen));
                      });
    REQUIRE(blockerRunning.wait_for(kMustHappen) == std::future_status::ready);
    const auto answer = std::make_shared<std::promise<Response>>();
    std::future<Response> answered = answer->get_future();
    router.dispatchInbound(RequestContext {}, makeRequest(9, std::string(kStartingMethod)), completionInto(answer, RequestId {std::int64_t {9}}));

    std::thread shutdown([&runtime]() -> void { runtime->shutdown(); });
    const auto deadline = std::chrono::steady_clock::now() + kMustHappen;
    while (!runtime->isShutdown() && std::chrono::steady_clock::now() < deadline)
    {
      std::this_thread::yield();
    }
    const bool shutDown = runtime->isShutdown();
    releaseBlocker.set_value();
    shutdown.join();
    REQUIRE(shutDown);
    REQUIRE_FALSE(isReady(answered, std::chrono::milliseconds {0}));

    router.stop();
    REQUIRE(isReady(answered, kMustHappen));
    const Response response = answered.get();
    INFO("error response: " << errorMessage(response));
    CHECK_FALSE(isSuccess(response));
  }
}

// ---- Outbound requests in flight when the runtime shuts down ----------------------------------

namespace
{

constexpr std::string_view kRuntimeShutdownMessage = "Runtime shut down before response was received.";
constexpr std::string_view kSilentMethod = "gap/silent";
/// A request timeout that does not expire while a case runs.
constexpr std::chrono::hours kNeverExpires {1};
/// Rounds of the race between a response and the runtime's shutdown.
constexpr int kResponseRaceRounds = 20;

/// The runtimes a case runs on.
enum class RuntimeKind : std::uint8_t
{
  kThreaded,
  kManual,
  kAdopted,
};

/// A runtime with one thread in each pool.
auto smallRuntime() -> std::shared_ptr<mcp::runtime::Runtime>
{
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = 1;
  options.handlerThreads = 1;
  options.blockingThreads = 1;
  return mcp::runtime::Runtime::create(options);
}

/// A runtime of @p kind; an adopted one runs on @p adopted, which the case never runs unless it
/// says so.
auto runtimeOf(RuntimeKind kind, boost::asio::io_context &adopted) -> std::shared_ptr<mcp::runtime::Runtime>
{
  switch (kind)
  {
    case RuntimeKind::kManual:
      return mcp::runtime::Runtime::manual();
    case RuntimeKind::kAdopted:
      return mcp::runtime::Runtime::adopt(adopted.get_executor(), adopted.get_executor(), adopted.get_executor());
    case RuntimeKind::kThreaded:
      break;
  }
  return smallRuntime();
}

auto routerOn(const std::shared_ptr<mcp::runtime::Runtime> &runtime) -> mcp::jsonrpc::RouterOptions
{
  mcp::jsonrpc::RouterOptions options;
  options.runtime = runtime;
  return options;
}

/// A sender that records what it is handed and tells when it was first called.
struct SignallingSender
{
  std::shared_ptr<SentMessages> sent = std::make_shared<SentMessages>();
  std::shared_ptr<std::promise<void>> called = std::make_shared<std::promise<void>>();
  std::future<void> firstCall = called->get_future();
  std::shared_ptr<std::once_flag> once = std::make_shared<std::once_flag>();

  [[nodiscard]] auto sender() const -> mcp::jsonrpc::OutboundMessageSender
  {
    return [sent = sent, called = called, once = once](const RequestContext &, Message message) -> void
    {
      sent->record(message);
      std::call_once(*once, [&called]() -> void { called->set_value(); });
    };
  }
};

/// What a response callback saw.
struct CallbackRecord
{
  std::mutex mutex;
  int calls = 0;
  std::thread::id thread;
  std::string message;
};

auto recordingCallback(const std::shared_ptr<CallbackRecord> &record) -> mcp::jsonrpc::Router::ResponseCallback
{
  return [record](const Response &response) -> void
  {
    const std::scoped_lock lock(record->mutex);
    ++record->calls;
    record->thread = std::this_thread::get_id();
    record->message = errorMessage(response);
  };
}

/// Keeps the only handler thread of a runtime busy until release(), so that what is posted to
/// the handler executor afterwards waits in its queue. Released at the latest when destroyed.
class OccupiedHandlerThread
{
public:
  explicit OccupiedHandlerThread(const std::shared_ptr<mcp::runtime::Runtime> &runtime)
  {
    const auto entered = std::make_shared<std::promise<void>>();
    std::future<void> running = entered->get_future();
    boost::asio::post(runtime->handlerExecutor(),
                      [entered, released = released_]() -> void
                      {
                        entered->set_value();
                        static_cast<void>(released.wait_for(kMustHappen));
                      });
    occupied_ = running.wait_for(kMustHappen) == std::future_status::ready;
  }

  ~OccupiedHandlerThread() { release(); }

  OccupiedHandlerThread(const OccupiedHandlerThread &) = delete;
  OccupiedHandlerThread(OccupiedHandlerThread &&) = delete;
  auto operator=(const OccupiedHandlerThread &) -> OccupiedHandlerThread & = delete;
  auto operator=(OccupiedHandlerThread &&) -> OccupiedHandlerThread & = delete;

  [[nodiscard]] auto occupied() const -> bool { return occupied_; }

  auto release() -> void
  {
    std::call_once(releaseOnce_, [this]() -> void { release_.set_value(); });
  }

private:
  std::promise<void> release_;
  std::shared_future<void> released_ = release_.get_future().share();
  std::once_flag releaseOnce_;
  bool occupied_ = false;
};

}  // namespace

// A request in flight when its runtime shuts down has nobody left to answer it or to time it
// out: the shutdown ends it, and its future is ready when shutdown() returns.
TEST_CASE("router: a request in flight when its runtime shuts down is answered with the shutdown error when shutdown() returns", "[concurrency][gap]")
{
  RuntimeKind kind = RuntimeKind::kThreaded;
  mcp::jsonrpc::OutboundRequestOptions options;
  SECTION("a runtime with threads, no timeout") {}
  SECTION("a runtime with threads, a timeout that has not expired")
  {
    options.timeout = kNeverExpires;
  }
  SECTION("a manual runtime, a timeout that has not expired")
  {
    kind = RuntimeKind::kManual;
    options.timeout = kNeverExpires;
  }
  SECTION("an adopted runtime, a timeout that has not expired")
  {
    kind = RuntimeKind::kAdopted;
    options.timeout = kNeverExpires;
  }

  boost::asio::io_context adopted;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = runtimeOf(kind, adopted);
  mcp::jsonrpc::Router router(routerOn(runtime));
  const SignallingSender sender;
  router.setOutboundMessageSender(sender.sender());

  std::future<Response> answered = router.sendRequest(RequestContext {}, makeRequest(41, std::string(kSilentMethod)), options);
  if (kind == RuntimeKind::kManual)
  {
    // The send waits for the thread that drives the runtime.
    static_cast<void>(runtime->poll());
  }
  REQUIRE(sender.sent->requestCount(RequestId {std::int64_t {41}}) == 1U);
  REQUIRE_FALSE(isReady(answered, std::chrono::milliseconds {0}));

  runtime->shutdown();

  REQUIRE(isReady(answered, std::chrono::milliseconds {0}));
  CHECK(errorMessage(answered.get()) == kRuntimeShutdownMessage);
  router.stop();
}

// A request whose send still waits in a queue when the runtime shuts down is ended by the
// shutdown and never sent: on a manual runtime that is never polled, behind the only handler
// thread, and in the queue of an adopted runtime's executor, which the application runs later.
TEST_CASE("router: a request whose send is still queued when its runtime shuts down is answered with the shutdown error and never sent", "[concurrency][gap]")
{
  RuntimeKind kind = RuntimeKind::kThreaded;
  SECTION("behind the only handler thread of a runtime with threads") {}
  SECTION("on a manual runtime that is never polled")
  {
    kind = RuntimeKind::kManual;
  }
  SECTION("in the queue of an adopted runtime's executor")
  {
    kind = RuntimeKind::kAdopted;
  }

  boost::asio::io_context adopted;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = runtimeOf(kind, adopted);
  mcp::jsonrpc::Router router(routerOn(runtime));
  const SignallingSender sender;
  router.setOutboundMessageSender(sender.sender());
  std::optional<OccupiedHandlerThread> occupied;
  if (kind == RuntimeKind::kThreaded)
  {
    occupied.emplace(runtime);
    REQUIRE(occupied->occupied());
  }

  const auto answer = std::make_shared<std::promise<Response>>();
  std::future<Response> answered = answer->get_future();
  mcp::jsonrpc::OutboundRequestOptions options;
  options.timeout = kNeverExpires;
  router.asyncSendRequest(RequestContext {}, makeRequest(42, std::string(kSilentMethod)), options, completionInto(answer, RequestId {std::int64_t {42}}));
  REQUIRE_FALSE(isReady(answered, std::chrono::milliseconds {0}));

  bool ended = false;
  if (occupied.has_value())
  {
    // The shutdown joins the occupied thread: the request must end while it still waits.
    std::thread shutdown([&runtime]() -> void { runtime->shutdown(); });
    ended = isReady(answered, kMustHappen);
    occupied->release();
    shutdown.join();
  }
  else
  {
    runtime->shutdown();
    ended = isReady(answered, std::chrono::milliseconds {0});
  }
  REQUIRE(ended);
  CHECK(errorMessage(answered.get()) == kRuntimeShutdownMessage);

  if (kind == RuntimeKind::kAdopted)
  {
    // The application's executor still runs the send it holds; the send does nothing.
    static_cast<void>(adopted.poll());
  }
  router.stop();
  CHECK(sender.sent->requestCount(RequestId {std::int64_t {42}}) == 0U);
}

// The response callback of a request that the runtime's shutdown ends is not called on the
// thread inside shutdown(): it runs once, on the next thread that drains the router's callback
// queue - its stop(), its destructor or the next callback queued - with the shutdown error.
TEST_CASE("router: the response callback of a request its runtime's shutdown ends runs once, later, not on the thread that shut the runtime down", "[concurrency][gap]")
{
  enum class Drain : std::uint8_t
  {
    kStop,
    kDestructor,
    kNextCallback,
  };
  Drain drain = Drain::kStop;
  SECTION("the router's stop() runs it") {}
  SECTION("the router's destructor runs it")
  {
    drain = Drain::kDestructor;
  }
  SECTION("the next callback queued runs it first")
  {
    drain = Drain::kNextCallback;
  }

  const std::shared_ptr<mcp::runtime::Runtime> runtime = smallRuntime();
  auto router = std::make_unique<mcp::jsonrpc::Router>(routerOn(runtime));
  SignallingSender sender;
  router->setOutboundMessageSender(sender.sender());
  const auto record = std::make_shared<CallbackRecord>();
  router->sendRequest(RequestContext {}, makeRequest(43, std::string(kSilentMethod)), mcp::jsonrpc::OutboundRequestOptions {}, recordingCallback(record));
  // The send runs on the handler executor.
  REQUIRE(sender.firstCall.wait_for(kMustHappen) == std::future_status::ready);

  // The thread stays alive until the case ends: a thread that ran the callback carries its id only
  // if it is that thread (see cm_support::ParkedThread).
  const cm_support::ParkedThread shutdown([&runtime]() -> void { runtime->shutdown(); });
  shutdown.awaitReturned();
  {
    // shutdown() has returned and the runtime has no thread left that could run the callback.
    const std::scoped_lock lock(record->mutex);
    CHECK(record->calls == 0);
  }

  bool nextCallbackRan = false;
  switch (drain)
  {
    case Drain::kStop:
      router->stop();
      break;
    case Drain::kDestructor:
      router.reset();
      break;
    case Drain::kNextCallback:
    {
      // Queued behind the callback the shutdown left: that one has run when this one runs.
      int callsBeforeNext = -1;
      router->queueCallback(
        [&nextCallbackRan, &callsBeforeNext, record]() -> void
        {
          nextCallbackRan = true;
          const std::scoped_lock lock(record->mutex);
          callsBeforeNext = record->calls;
        });
      CHECK(nextCallbackRan);
      CHECK(callsBeforeNext == 1);
      break;
    }
  }

  const std::scoped_lock lock(record->mutex);
  CHECK(record->calls == 1);
  CHECK(record->message == kRuntimeShutdownMessage);
  CHECK(record->thread == std::this_thread::get_id());
  CHECK(record->thread != shutdown.id());
}

// What the shutdown lets go of is destroyed on the thread inside shutdown(), and that can be the
// last reference to a router: here a function posted to a manual runtime that never ran holds it,
// and the shutdown's drain destroys that function. The router's destructor stops it there, and the
// stop runs the response callback the shutdown queued on that thread: once, with the shutdown
// error. An application that keeps the callbacks off that thread holds its routers, clients and
// servers past the shutdown, or stops them first.
TEST_CASE("router: the response callback of a router whose last reference its runtime's shutdown lets go of runs once, on the thread inside shutdown()", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::manual();
  auto router = std::make_shared<mcp::jsonrpc::Router>(routerOn(runtime));
  const SignallingSender sender;
  router->setOutboundMessageSender(sender.sender());
  const auto record = std::make_shared<CallbackRecord>();
  router->sendRequest(RequestContext {}, makeRequest(53, std::string(kSilentMethod)), mcp::jsonrpc::OutboundRequestOptions {}, recordingCallback(record));
  // The send waits for the thread that drives the runtime.
  static_cast<void>(runtime->poll());
  REQUIRE(sender.sent->requestCount(RequestId {std::int64_t {53}}) == 1U);
  // The router's last reference waits on the handler executor, which nothing polls any more.
  boost::asio::post(runtime->handlerExecutor(), [lastReference = std::move(router)]() -> void { static_cast<void>(lastReference); });

  // The thread stays alive until the case ends (see cm_support::ParkedThread).
  const cm_support::ParkedThread shutdown([&runtime]() -> void { runtime->shutdown(); });
  shutdown.awaitReturned();

  const std::scoped_lock lock(record->mutex);
  CHECK(record->calls == 1);
  CHECK(record->message == kRuntimeShutdownMessage);
  CHECK(record->thread == shutdown.id());
}

// The shutdown of a runtime ends a router's request that has only a future. What waits for the
// router to have no work left does not run on the thread inside shutdown(): that thread leaves
// the end of its work to the next thread that drains the router. Each call that waits for the
// router is such a thread: it returns, a bounded wait finds the router idle, and a callback queued
// afterwards runs at once, on the thread that queues it.
TEST_CASE("router: every call that waits for a router returns after its runtime's shutdown ended a request of it", "[concurrency][gap]")
{
  enum class Drain : std::uint8_t
  {
    kStop,
    kWait,
    kBoundedWait,
    kDestructor,
    kNextCallback,
  };
  Drain drain = Drain::kStop;
  SECTION("stop()") {}
  SECTION("waitForActiveCallbacks()")
  {
    drain = Drain::kWait;
  }
  SECTION("waitForActiveCallbacks() with a timeout")
  {
    drain = Drain::kBoundedWait;
  }
  SECTION("the destructor")
  {
    drain = Drain::kDestructor;
  }
  SECTION("a callback queued afterwards")
  {
    drain = Drain::kNextCallback;
  }

  const std::shared_ptr<mcp::runtime::Runtime> runtime = smallRuntime();
  auto router = std::make_unique<mcp::jsonrpc::Router>(routerOn(runtime));
  router->setOutboundMessageSender(recordingSender(std::make_shared<SentMessages>()));
  std::future<Response> answered = router->sendRequest(RequestContext {}, makeRequest(53, std::string(kSilentMethod)));
  REQUIRE_FALSE(isReady(answered, std::chrono::milliseconds {0}));
  std::thread shutdown([&runtime]() -> void { runtime->shutdown(); });
  shutdown.join();
  REQUIRE(isReady(answered, std::chrono::milliseconds {0}));
  CHECK(errorMessage(answered.get()) == kRuntimeShutdownMessage);

  bool idle = false;
  std::thread::id ranOn;
  bool ranOnQueuer = false;
  const bool returned = cm_support::completesWithin(kMustHappen,
                                                    [&router, drain, &idle, &ranOn, &ranOnQueuer]() -> void
                                                    {
                                                      switch (drain)
                                                      {
                                                        case Drain::kStop:
                                                          router->stop();
                                                          break;
                                                        case Drain::kWait:
                                                          router->waitForActiveCallbacks();
                                                          break;
                                                        case Drain::kBoundedWait:
                                                          idle = router->waitForActiveCallbacks(kMustHappen);
                                                          break;
                                                        case Drain::kDestructor:
                                                          router.reset();
                                                          break;
                                                        case Drain::kNextCallback:
                                                        {
                                                          router->queueCallback([&ranOn]() -> void { ranOn = std::this_thread::get_id(); });
                                                          // Compared while the queuing thread exists: a later thread may carry its id.
                                                          ranOnQueuer = ranOn == std::this_thread::get_id();
                                                          break;
                                                        }
                                                      }
                                                    });
  if (!returned)
  {
    cm_support::failAndAbandon("a call that waits for a router whose runtime's shutdown ended a request did not return");
  }

  if (drain == Drain::kBoundedWait)
  {
    CHECK(idle);
  }
  if (drain == Drain::kNextCallback)
  {
    CHECK(ranOnQueuer);
  }
}

// A response and the runtime's shutdown that race end the request once: dispatchResponse()
// reports that it took the request exactly when the future holds that response, and otherwise
// the future holds the shutdown error.
TEST_CASE("router: a response and the runtime's shutdown that race end the request once", "[concurrency][gap]")
{
  enum class Order : std::uint8_t
  {
    kResponseFirst,
    kShutdownFirst,
    kTogether,
  };
  Order order = Order::kResponseFirst;
  int rounds = 1;
  SECTION("the response arrives before the shutdown") {}
  SECTION("the response arrives after the shutdown")
  {
    order = Order::kShutdownFirst;
  }
  SECTION("both at once")
  {
    order = Order::kTogether;
    rounds = kResponseRaceRounds;
  }

  for (int round = 0; round < rounds; ++round)
  {
    const std::shared_ptr<mcp::runtime::Runtime> runtime = smallRuntime();
    mcp::jsonrpc::Router router(routerOn(runtime));
    const SignallingSender sender;
    router.setOutboundMessageSender(sender.sender());
    mcp::jsonrpc::OutboundRequestOptions options;
    options.timeout = kNeverExpires;
    const RequestId id {std::int64_t {44}};
    std::future<Response> answered = router.sendRequest(RequestContext {}, makeRequest(44, std::string(kSilentMethod)), options);
    REQUIRE(sender.sent->requestCount(id) == 1U);

    bool taken = false;
    switch (order)
    {
      case Order::kResponseFirst:
        taken = router.dispatchResponse(RequestContext {}, makeSuccess(id));
        runtime->shutdown();
        CHECK(taken);
        break;
      case Order::kShutdownFirst:
        runtime->shutdown();
        taken = router.dispatchResponse(RequestContext {}, makeSuccess(id));
        CHECK_FALSE(taken);
        break;
      case Order::kTogether:
      {
        std::promise<void> start;
        const std::shared_future<void> go = start.get_future().share();
        std::thread responder(
          [&router, &taken, &id, go]() -> void
          {
            go.wait();
            taken = router.dispatchResponse(RequestContext {}, makeSuccess(id));
          });
        std::thread shutdown(
          [&runtime, go]() -> void
          {
            go.wait();
            runtime->shutdown();
          });
        start.set_value();
        responder.join();
        shutdown.join();
        break;
      }
    }

    REQUIRE(isReady(answered, std::chrono::milliseconds {0}));
    const Response response = answered.get();
    CHECK(isSuccess(response) == taken);
    if (!taken)
    {
      CHECK(errorMessage(response) == kRuntimeShutdownMessage);
    }
    router.stop();
  }
}

namespace
{

/// How long a case lets a call that has to wait go on waiting before it releases what the call
/// waits for: a call that returned meanwhile did not wait.
constexpr std::chrono::milliseconds kWhileHeld {100};

/// Holds the thread that ends the requests at a shutdown inside the completion of one of them,
/// until release(); released at the latest when destroyed.
class DeliveryGate
{
public:
  DeliveryGate() = default;
  ~DeliveryGate() { release(); }

  DeliveryGate(const DeliveryGate &) = delete;
  DeliveryGate(DeliveryGate &&) = delete;
  auto operator=(const DeliveryGate &) -> DeliveryGate & = delete;
  auto operator=(DeliveryGate &&) -> DeliveryGate & = delete;

  /// Tells entered() and then waits for release(), at most kMustHappen.
  [[nodiscard]] auto completion() const -> mcp::detail::Completion<Response>
  {
    return mcp::detail::Completion<Response>(
      [entered = entered_, released = released_](mcp::detail::Completion<Response>::Result /*result*/) -> void
      {
        entered->set_value();
        static_cast<void>(released.wait_for(kMustHappen));
      });
  }

  /// True once a thread is held in the completion, within kMustHappen.
  [[nodiscard]] auto entered() -> bool { return enteredFuture_.wait_for(kMustHappen) == std::future_status::ready; }

  auto release() -> void
  {
    std::call_once(releaseOnce_, [this]() -> void { release_.set_value(); });
  }

private:
  std::shared_ptr<std::promise<void>> entered_ = std::make_shared<std::promise<void>>();
  std::future<void> enteredFuture_ = entered_->get_future();
  std::promise<void> release_;
  std::shared_future<void> released_ = release_.get_future().share();
  std::once_flag releaseOnce_;
};

/// The thread on which a LaterShutdown calls shutdown().
enum class ShutdownCaller : std::uint8_t
{
  kApplicationThread,
  kHandlerThread,
  kIoThread,
};

/// A shutdown() of a runtime that a thread calls once go() is called, and whether a future was
/// ready when that call returned. The thread is one of its own, or the handler or I/O thread of
/// the runtime, which it takes from the construction on.
class LaterShutdown
{
public:
  LaterShutdown(const std::shared_ptr<mcp::runtime::Runtime> &runtime, ShutdownCaller caller, const std::future<Response> &answered)
  {
    auto call = [runtime = runtime.get(), &answered, state = state_]() -> void
    {
      state->waiting.set_value();
      if (state->started.wait_for(kMustHappen) != std::future_status::ready)
      {
        state->returned.set_value(false);
        return;
      }
      runtime->shutdown();
      state->returned.set_value(isReady(answered, std::chrono::milliseconds {0}));
    };
    switch (caller)
    {
      case ShutdownCaller::kApplicationThread:
        thread_ = std::thread(std::move(call));
        break;
      case ShutdownCaller::kHandlerThread:
        boost::asio::post(runtime->handlerExecutor(), std::move(call));
        break;
      case ShutdownCaller::kIoThread:
        boost::asio::post(runtime->ioExecutor(), std::move(call));
        break;
    }
  }

  ~LaterShutdown()
  {
    go();
    if (thread_.joinable())
    {
      thread_.join();
    }
  }

  LaterShutdown(const LaterShutdown &) = delete;
  LaterShutdown(LaterShutdown &&) = delete;
  auto operator=(const LaterShutdown &) -> LaterShutdown & = delete;
  auto operator=(LaterShutdown &&) -> LaterShutdown & = delete;

  /// True once the thread waits for go(), within kMustHappen.
  [[nodiscard]] auto ready() -> bool { return waiting_.wait_for(kMustHappen) == std::future_status::ready; }

  auto go() -> void
  {
    std::call_once(goOnce_, [this]() -> void { state_->start.set_value(); });
  }

  /// True when shutdown() has returned within @p limit.
  [[nodiscard]] auto returnedWithin(std::chrono::milliseconds limit) -> bool { return returned_.wait_for(limit) == std::future_status::ready; }

  /// Whether the future was ready when shutdown() returned; only once returnedWithin() is true.
  [[nodiscard]] auto answeredAtReturn() -> bool { return returned_.get(); }

private:
  struct State
  {
    std::promise<void> waiting;
    std::promise<void> start;
    std::shared_future<void> started = start.get_future().share();
    std::promise<bool> returned;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
  std::future<void> waiting_ = state_->waiting.get_future();
  std::future<bool> returned_ = state_->returned.get_future();
  std::once_flag goOnce_;
  std::thread thread_;
};

}  // namespace

// Two threads shut a runtime down at once. Only the thread whose cancel comes first runs the
// shutdown's callbacks, which end the requests in flight; the other returns only once they have
// ended, so that for both a future is ready when shutdown() returns. The first caller is held
// inside that delivery by the completion of a request of the router that subscribed first. The
// second is a thread of the application or one of the runtime's own threads, which the first
// joins once the delivery has ended.
TEST_CASE("router: a shutdown() made while another thread's shutdown() ends the requests in flight returns once they have ended", "[concurrency][gap]")
{
  RuntimeKind kind = RuntimeKind::kThreaded;
  ShutdownCaller caller = ShutdownCaller::kApplicationThread;
  SECTION("a runtime with threads, the second call on a thread of the application") {}
  SECTION("a runtime with threads, the second call on its handler thread")
  {
    caller = ShutdownCaller::kHandlerThread;
  }
  SECTION("a runtime with threads, the second call on its I/O thread")
  {
    caller = ShutdownCaller::kIoThread;
  }
  SECTION("a manual runtime, the second call on a thread of the application")
  {
    kind = RuntimeKind::kManual;
  }

  boost::asio::io_context adopted;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = runtimeOf(kind, adopted);
  // A router subscribes to the shutdown with its first request, and the shutdown ends the
  // requests of the routers in that order: those of `held` before those of `later`.
  mcp::jsonrpc::Router held(routerOn(runtime));
  mcp::jsonrpc::Router later(routerOn(runtime));
  held.setOutboundMessageSender(recordingSender(std::make_shared<SentMessages>()));
  later.setOutboundMessageSender(recordingSender(std::make_shared<SentMessages>()));
  DeliveryGate gate;
  held.asyncSendRequest(RequestContext {}, makeRequest(45, std::string(kSilentMethod)), mcp::jsonrpc::OutboundRequestOptions {}, gate.completion());
  std::future<Response> answered = later.sendRequest(RequestContext {}, makeRequest(46, std::string(kSilentMethod)));
  if (kind == RuntimeKind::kManual)
  {
    static_cast<void>(runtime->poll());
  }
  REQUIRE_FALSE(isReady(answered, std::chrono::milliseconds {0}));
  LaterShutdown second(runtime, caller, answered);
  REQUIRE(second.ready());

  std::thread first([&runtime]() -> void { runtime->shutdown(); });
  const bool firstHeld = gate.entered();
  second.go();
  const bool returnedWhileHeld = second.returnedWithin(kWhileHeld);
  gate.release();
  const bool returned = second.returnedWithin(kMustHappen);
  first.join();

  REQUIRE(firstHeld);
  CHECK_FALSE(returnedWhileHeld);
  REQUIRE(returned);
  CHECK(second.answeredAtReturn());
  REQUIRE(isReady(answered, std::chrono::milliseconds {0}));
  CHECK(errorMessage(answered.get()) == kRuntimeShutdownMessage);
  held.stop();
  later.stop();
}

// A thread stops or destroys a router while the shutdown of its runtime is still ending the
// router's requests, held inside the completion of one of them. The stop waits for that delivery,
// and the response callback of the other request runs exactly once, on the thread that stops,
// with the shutdown error - whether the shutdown ended its request before or after the held one.
// A callback that the stop runs may call shutdown() itself: that call waits for the delivery
// too, which does not wait for it.
TEST_CASE("router: a stop() or destruction during the delivery of its runtime's shutdown runs the response callback exactly once", "[concurrency][gap]")
{
  bool destroy = false;
  bool callbackShutsDown = false;
  SECTION("stop()") {}
  SECTION("stop(), whose callback calls shutdown()")
  {
    callbackShutsDown = true;
  }
  SECTION("the destructor")
  {
    destroy = true;
  }

  const std::shared_ptr<mcp::runtime::Runtime> runtime = smallRuntime();
  auto router = std::make_unique<mcp::jsonrpc::Router>(routerOn(runtime));
  router->setOutboundMessageSender(recordingSender(std::make_shared<SentMessages>()));
  DeliveryGate gate;
  router->asyncSendRequest(RequestContext {}, makeRequest(47, std::string(kSilentMethod)), mcp::jsonrpc::OutboundRequestOptions {}, gate.completion());
  const auto record = std::make_shared<CallbackRecord>();
  mcp::jsonrpc::Router::ResponseCallback callback = recordingCallback(record);
  if (callbackShutsDown)
  {
    callback = [recorded = std::move(callback), runtimeOfCallback = runtime.get()](const Response &response) -> void
    {
      recorded(response);
      runtimeOfCallback->shutdown();
    };
  }
  router->sendRequest(RequestContext {}, makeRequest(48, std::string(kSilentMethod)), mcp::jsonrpc::OutboundRequestOptions {}, std::move(callback));

  // The stopper exists from before the shutdown begins and both threads stay alive until the
  // comparisons below: a thread that ran the callback carries the id of one of them only if it is
  // that one (see cm_support::ParkedThread).
  std::promise<void> startStop;
  const std::shared_future<void> stopStarted = startStop.get_future().share();
  const cm_support::ParkedThread stopper(
    [&router, destroy, stopStarted]() -> void
    {
      static_cast<void>(stopStarted.wait_for(kMustHappen));
      if (destroy)
      {
        router.reset();
      }
      else
      {
        router->stop();
      }
    });
  const cm_support::ParkedThread shutdown([&runtime]() -> void { runtime->shutdown(); });
  const bool held = gate.entered();

  startStop.set_value();
  const bool returnedWhileHeld = stopper.returnedWithin(kWhileHeld);
  gate.release();
  stopper.awaitReturned();
  shutdown.awaitReturned();

  REQUIRE(held);
  CHECK_FALSE(returnedWhileHeld);
  const std::scoped_lock lock(record->mutex);
  CHECK(record->calls == 1);
  CHECK(record->message == kRuntimeShutdownMessage);
  CHECK(record->thread == stopper.id());
  CHECK(record->thread != shutdown.id());
}

// A completion that the shutdown of runtime A runs shuts runtime B down, and a completion that
// one runs shuts A down again, on the same thread: a call nested in the delivery of a shutdown
// does not wait for that delivery, and every request of both runtimes ends with the shutdown
// error.
TEST_CASE("router: a shutdown() called from inside the delivery of a shutdown, of another runtime or of its own, returns", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> first = smallRuntime();
  const std::shared_ptr<mcp::runtime::Runtime> second = smallRuntime();
  mcp::jsonrpc::Router firstRouter(routerOn(first));
  mcp::jsonrpc::Router secondRouter(routerOn(second));
  firstRouter.setOutboundMessageSender(recordingSender(std::make_shared<SentMessages>()));
  secondRouter.setOutboundMessageSender(recordingSender(std::make_shared<SentMessages>()));
  mcp::runtime::Runtime *const firstRuntime = first.get();
  mcp::runtime::Runtime *const secondRuntime = second.get();
  firstRouter.asyncSendRequest(RequestContext {},
                               makeRequest(49, std::string(kSilentMethod)),
                               mcp::jsonrpc::OutboundRequestOptions {},
                               mcp::detail::Completion<Response>([secondRuntime](mcp::detail::Completion<Response>::Result /*result*/) -> void { secondRuntime->shutdown(); }));
  secondRouter.asyncSendRequest(RequestContext {},
                                makeRequest(50, std::string(kSilentMethod)),
                                mcp::jsonrpc::OutboundRequestOptions {},
                                mcp::detail::Completion<Response>([firstRuntime](mcp::detail::Completion<Response>::Result /*result*/) -> void { firstRuntime->shutdown(); }));
  std::future<Response> firstAnswered = firstRouter.sendRequest(RequestContext {}, makeRequest(51, std::string(kSilentMethod)));
  std::future<Response> secondAnswered = secondRouter.sendRequest(RequestContext {}, makeRequest(52, std::string(kSilentMethod)));

  if (!cm_support::completesWithin(kMustHappen, [&first]() -> void { first->shutdown(); }))
  {
    cm_support::failAndAbandon("a shutdown() nested in the delivery of a shutdown did not return");
  }

  CHECK(second->isShutdown());
  REQUIRE(isReady(firstAnswered, std::chrono::milliseconds {0}));
  REQUIRE(isReady(secondAnswered, std::chrono::milliseconds {0}));
  CHECK(errorMessage(firstAnswered.get()) == kRuntimeShutdownMessage);
  CHECK(errorMessage(secondAnswered.get()) == kRuntimeShutdownMessage);
  firstRouter.stop();
  secondRouter.stop();
}
