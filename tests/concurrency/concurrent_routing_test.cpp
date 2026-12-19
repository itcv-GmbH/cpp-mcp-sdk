#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/post.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/jsonrpc/router.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>

namespace
{

constexpr auto kWaitTimeout = std::chrono::seconds {2};
constexpr std::size_t kThreadCount = 8;
constexpr std::size_t kRequestsPerThread = 16;
constexpr std::size_t kTotalRequests = kThreadCount * kRequestsPerThread;

struct ConcurrentFailureCollector
{
  auto record(std::string failure) -> void
  {
    const std::scoped_lock lock(mutex);
    failures.push_back(std::move(failure));
  }

  [[nodiscard]] auto snapshot() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex);
    return failures;
  }

  mutable std::mutex mutex;
  std::vector<std::string> failures;
};

}  // namespace

TEST_CASE("Router deterministically routes responses for concurrent senders", "[concurrency][routing]")
{
  mcp::jsonrpc::Router router;

  std::vector<std::future<mcp::jsonrpc::Response>> responseFutures(kTotalRequests);

  std::promise<void> allOutboundPromise;
  std::future<void> allOutboundFuture = allOutboundPromise.get_future();
  std::once_flag allOutboundOnce;
  std::atomic<std::size_t> outboundCount {0};
  ConcurrentFailureCollector failureCollector;

  router.setOutboundMessageSender(
    [&allOutboundPromise, &allOutboundOnce, &outboundCount, &failureCollector](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message message) -> void
    {
      if (!std::holds_alternative<mcp::jsonrpc::Request>(message))
      {
        failureCollector.record("Outbound sender received non-request message.");
      }
      else
      {
        const auto &request = std::get<mcp::jsonrpc::Request>(message);
        if (!std::holds_alternative<std::int64_t>(request.id))
        {
          failureCollector.record("Outbound sender received request with non-int64 id.");
        }
      }

      const std::size_t sent = outboundCount.fetch_add(1, std::memory_order_relaxed) + 1;
      if (sent == kTotalRequests)
      {
        std::call_once(allOutboundOnce, [&allOutboundPromise]() -> void { allOutboundPromise.set_value(); });
      }
    });

  std::promise<void> releaseWorkersPromise;
  std::shared_future<void> releaseWorkers = releaseWorkersPromise.get_future().share();

  std::vector<std::thread> workers;
  workers.reserve(kThreadCount);

  for (std::size_t threadIndex = 0; threadIndex < kThreadCount; ++threadIndex)
  {
    workers.emplace_back(
      [&router, &releaseWorkers, &responseFutures, &failureCollector, threadIndex]() -> void
      {
        if (releaseWorkers.wait_for(kWaitTimeout) != std::future_status::ready)
        {
          failureCollector.record("Worker timed out waiting for release barrier.");
          return;
        }

        mcp::jsonrpc::RequestContext context;
        context.sessionId = std::string("sender-") + std::to_string(threadIndex);

        for (std::size_t localRequestIndex = 0; localRequestIndex < kRequestsPerThread; ++localRequestIndex)
        {
          const std::size_t globalRequestIndex = (threadIndex * kRequestsPerThread) + localRequestIndex;
          const auto requestId = static_cast<std::int64_t>(globalRequestIndex);

          mcp::jsonrpc::Request request;
          request.id = requestId;
          request.method = "tools/call";
          request.params = mcp::jsonrpc::JsonValue::object();
          (*request.params)["threadIndex"] = static_cast<std::int64_t>(threadIndex);
          (*request.params)["localRequestIndex"] = static_cast<std::int64_t>(localRequestIndex);

          responseFutures[globalRequestIndex] = router.sendRequest(context, std::move(request));
        }
      });
  }

  releaseWorkersPromise.set_value();

  for (auto &worker : workers)
  {
    worker.join();
  }

  REQUIRE(allOutboundFuture.wait_for(kWaitTimeout) == std::future_status::ready);
  allOutboundFuture.get();
  REQUIRE(outboundCount.load(std::memory_order_relaxed) == kTotalRequests);

  const std::vector<std::string> concurrentFailures = failureCollector.snapshot();
  for (const std::string &failure : concurrentFailures)
  {
    INFO(failure);
  }
  REQUIRE(concurrentFailures.empty());

  // Resolve responses in deterministic scrambled order (reverse, split by parity)
  const mcp::jsonrpc::RequestContext responseContext;
  for (std::size_t parity = 0; parity < 2; ++parity)
  {
    for (std::size_t offset = 0; offset < kTotalRequests; ++offset)
    {
      const std::size_t requestIndex = (kTotalRequests - 1) - offset;
      if ((requestIndex % 2) != parity)
      {
        continue;
      }

      mcp::jsonrpc::SuccessResponse response;
      response.id = static_cast<std::int64_t>(requestIndex);
      response.result = mcp::jsonrpc::JsonValue::object();
      response.result["requestIndex"] = static_cast<std::int64_t>(requestIndex);

      REQUIRE(router.dispatchResponse(responseContext, mcp::jsonrpc::Response {std::move(response)}));
    }
  }

  for (std::size_t requestIndex = 0; requestIndex < kTotalRequests; ++requestIndex)
  {
    REQUIRE(responseFutures[requestIndex].valid());
    REQUIRE(responseFutures[requestIndex].wait_for(kWaitTimeout) == std::future_status::ready);

    const mcp::jsonrpc::Response response = responseFutures[requestIndex].get();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));

    const auto &success = std::get<mcp::jsonrpc::SuccessResponse>(response);
    REQUIRE(std::holds_alternative<std::int64_t>(success.id));
    REQUIRE(std::get<std::int64_t>(success.id) == static_cast<std::int64_t>(requestIndex));
    REQUIRE(success.result["requestIndex"].as<std::int64_t>() == static_cast<std::int64_t>(requestIndex));
  }
}

namespace
{

/// Bound for something that must happen; generous for a loaded machine.
constexpr auto kMustHappen = std::chrono::seconds {10};

/// True when a callable posted to @p executor runs within the bound.
auto runsWithinBound(const boost::asio::any_io_executor &executor) -> bool
{
  const auto ran = std::make_shared<std::promise<void>>();
  std::future<void> done = ran->get_future();
  boost::asio::post(executor, [ran]() -> void { ran->set_value(); });
  return done.wait_for(kMustHappen) == std::future_status::ready;
}

}  // namespace

TEST_CASE("compatibility: a legacy RequestHandler whose future is pending occupies no I/O thread", "[concurrency][cm][CM-N-251]")
{
  // One thread per executor: a pending future that held the I/O thread or the handler thread
  // would keep the callable posted to it from running.
  mcp::runtime::RuntimeOptions runtimeOptions;
  runtimeOptions.ioThreads = 1;
  runtimeOptions.handlerThreads = 1;
  runtimeOptions.blockingThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(runtimeOptions);

  mcp::jsonrpc::RouterOptions routerOptions;
  routerOptions.runtime = runtime;
  mcp::jsonrpc::Router router(routerOptions);

  const auto pending = std::make_shared<std::promise<mcp::jsonrpc::Response>>();
  const auto entered = std::make_shared<std::promise<void>>();
  std::future<void> handlerEntered = entered->get_future();
  router.registerRequestHandler("test/legacy",
                                [pending, entered](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> std::future<mcp::jsonrpc::Response>
                                {
                                  entered->set_value();
                                  return pending->get_future();
                                });

  mcp::jsonrpc::Request request;
  request.id = std::int64_t {1};
  request.method = "test/legacy";
  std::future<mcp::jsonrpc::Response> answer = router.dispatchRequest(mcp::jsonrpc::RequestContext {}, request);
  REQUIRE(handlerEntered.wait_for(kMustHappen) == std::future_status::ready);

  // The handler has returned its future, which is not ready. The handler thread runs the probe
  // only once the handler's call has ended, so whatever that call handed on to wait for the
  // future is queued before the probe of the I/O thread.
  const bool handlerThreadFree = runsWithinBound(runtime->handlerExecutor());
  const bool ioThreadFree = runsWithinBound(runtime->ioExecutor());
  const bool answeredEarly = answer.wait_for(std::chrono::seconds {0}) == std::future_status::ready;

  mcp::jsonrpc::SuccessResponse success;
  success.id = request.id;
  success.result = mcp::jsonrpc::JsonValue::object();
  pending->set_value(mcp::jsonrpc::Response {std::move(success)});

  CHECK(ioThreadFree);
  CHECK(handlerThreadFree);
  CHECK_FALSE(answeredEarly);
  REQUIRE(answer.wait_for(kMustHappen) == std::future_status::ready);
  CHECK(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(answer.get()));
  router.stop();
}
