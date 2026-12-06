#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/jsonrpc/router.hpp>
#include <mcp/sdk/error_reporter.hpp>

static constexpr std::int64_t kResponseWaitMillis = 500;
static constexpr std::int64_t kConcurrentRequestCount = 100;

TEST_CASE("Concurrent sendRequest calls route responses correctly", "[jsonrpc][router][concurrency]")
{
  mcp::jsonrpc::Router router;

  // Use atomic counter to track sent messages
  std::atomic<std::size_t> sentCount {0};

  router.setOutboundMessageSender([&sentCount](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message) -> void { sentCount.fetch_add(1, std::memory_order_relaxed); });

  const mcp::jsonrpc::RequestContext context;
  std::vector<std::future<mcp::jsonrpc::Response>> futures;
  futures.reserve(kConcurrentRequestCount);

  // Issue many concurrent requests
  for (std::int64_t i = 0; i < kConcurrentRequestCount; ++i)
  {
    mcp::jsonrpc::Request request;
    request.id = i;
    request.method = "tools/call";
    request.params = mcp::jsonrpc::JsonValue::object();
    (*request.params)["index"] = i;

    futures.push_back(router.sendRequest(context, std::move(request)));
  }

  // Wait for all outbound messages to be captured (spin wait for simplicity)
  auto start = std::chrono::steady_clock::now();
  while (sentCount.load(std::memory_order_relaxed) < static_cast<std::size_t>(kConcurrentRequestCount))
  {
    if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(kResponseWaitMillis))
    {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  REQUIRE(sentCount.load(std::memory_order_relaxed) == static_cast<std::size_t>(kConcurrentRequestCount));

  // Dispatch responses in REVERSE order to test correct routing
  for (std::int64_t i = kConcurrentRequestCount - 1; i >= 0; --i)
  {
    mcp::jsonrpc::SuccessResponse response;
    response.id = i;
    response.result = mcp::jsonrpc::JsonValue::object();
    response.result["receivedIndex"] = i;

    REQUIRE(router.dispatchResponse(context, mcp::jsonrpc::Response {response}));
  }

  // Verify all futures receive the correct response
  for (std::int64_t i = 0; i < kConcurrentRequestCount; ++i)
  {
    const std::future_status status = futures[static_cast<std::size_t>(i)].wait_for(std::chrono::milliseconds(kResponseWaitMillis));
    REQUIRE(status == std::future_status::ready);

    const mcp::jsonrpc::Response response = futures[static_cast<std::size_t>(i)].get();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));

    const auto &success = std::get<mcp::jsonrpc::SuccessResponse>(response);
    REQUIRE(success.id.index() == 0);  // std::int64_t variant
    REQUIRE(std::get<std::int64_t>(success.id) == i);
  }
}

TEST_CASE("Concurrent sendRequest calls from multiple threads", "[jsonrpc][router][concurrency]")
{
  mcp::jsonrpc::Router router;

  std::atomic<std::size_t> sentCount {0};

  router.setOutboundMessageSender([&sentCount](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message) -> void { sentCount.fetch_add(1, std::memory_order_relaxed); });

  const std::int64_t numThreads = 8;
  const std::int64_t requestsPerThread = 25;
  const std::int64_t totalRequests = numThreads * requestsPerThread;

  using ExpectedContent = std::pair<std::int64_t, std::int64_t>;

  std::vector<std::thread> threads;
  std::unordered_map<std::int64_t, std::future<mcp::jsonrpc::Response>> futuresByRequestId;
  futuresByRequestId.reserve(static_cast<std::size_t>(totalRequests));
  std::mutex futuresMutex;

  std::unordered_map<std::int64_t, ExpectedContent> expectedContentByRequestId;
  expectedContentByRequestId.reserve(static_cast<std::size_t>(totalRequests));
  for (std::int64_t t = 0; t < numThreads; ++t)
  {
    for (std::int64_t r = 0; r < requestsPerThread; ++r)
    {
      const std::int64_t requestId = t * requestsPerThread + r;
      expectedContentByRequestId.emplace(requestId, ExpectedContent {t, r});
    }
  }

  // Launch multiple threads, each issuing concurrent requests
  for (std::int64_t t = 0; t < numThreads; ++t)
  {
    threads.emplace_back(
      [&router, &futuresByRequestId, &futuresMutex, t, requestsPerThread]() -> void
      {
        mcp::jsonrpc::RequestContext context;
        context.sessionId = std::string("thread-") + std::to_string(t);

        for (std::int64_t r = 0; r < requestsPerThread; ++r)
        {
          const std::int64_t requestId = t * requestsPerThread + r;

          mcp::jsonrpc::Request request;
          request.id = requestId;
          request.method = "tools/call";
          request.params = mcp::jsonrpc::JsonValue::object();
          (*request.params)["thread"] = t;
          (*request.params)["request"] = r;

          auto future = router.sendRequest(context, std::move(request));
          {
            const std::scoped_lock lock(futuresMutex);
            auto [it, inserted] = futuresByRequestId.emplace(requestId, std::move(future));
            static_cast<void>(it);
            REQUIRE(inserted);
          }
        }
      });
  }

  // Wait for all threads to finish sending
  for (auto &thread : threads)
  {
    thread.join();
  }

  // Wait for all outbound messages
  auto start = std::chrono::steady_clock::now();
  while (sentCount.load(std::memory_order_relaxed) < static_cast<std::size_t>(totalRequests))
  {
    if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(kResponseWaitMillis))
    {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // Dispatch responses from a different thread
  std::thread responseThread(
    [&router, totalRequests, requestsPerThread]() -> void
    {
      const mcp::jsonrpc::RequestContext context;

      // Send responses in scrambled order
      for (std::int64_t i = totalRequests - 1; i >= 0; --i)
      {
        // Calculate the original thread and request indices from the requestId
        // requestId = t * requestsPerThread + r
        const std::int64_t t = i / requestsPerThread;
        const std::int64_t r = i % requestsPerThread;

        mcp::jsonrpc::SuccessResponse response;
        response.id = i;
        response.result = mcp::jsonrpc::JsonValue::object();
        response.result["thread"] = t;
        response.result["request"] = r;

        const bool matched = router.dispatchResponse(context, mcp::jsonrpc::Response {response});
        REQUIRE(matched);
      }
    });

  responseThread.join();

  // Verify each response is routed to the future created for that request ID.
  REQUIRE(futuresByRequestId.size() == static_cast<std::size_t>(totalRequests));

  for (std::int64_t t = 0; t < numThreads; ++t)
  {
    for (std::int64_t r = 0; r < requestsPerThread; ++r)
    {
      const std::int64_t requestId = t * requestsPerThread + r;
      auto futureIt = futuresByRequestId.find(requestId);
      REQUIRE(futureIt != futuresByRequestId.end());

      const std::future_status status = futureIt->second.wait_for(std::chrono::milliseconds(kResponseWaitMillis));
      REQUIRE(status == std::future_status::ready);

      const mcp::jsonrpc::Response response = futureIt->second.get();
      REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));

      const auto &successResp = std::get<mcp::jsonrpc::SuccessResponse>(response);

      // Verify the response delivered to this future carries the matching request ID.
      REQUIRE(std::holds_alternative<std::int64_t>(successResp.id));
      REQUIRE(std::get<std::int64_t>(successResp.id) == requestId);

      const auto expectedIt = expectedContentByRequestId.find(requestId);
      REQUIRE(expectedIt != expectedContentByRequestId.end());

      // Verify response payload still matches the content expected for this request.
      REQUIRE(successResp.result.contains("thread"));
      REQUIRE(successResp.result.contains("request"));
      REQUIRE(successResp.result.at("thread").as<std::int64_t>() == expectedIt->second.first);
      REQUIRE(successResp.result.at("request").as<std::int64_t>() == expectedIt->second.second);
    }
  }
}

TEST_CASE("Router shutdown with in-flight requests completes without throwing", "[jsonrpc][router][concurrency][shutdown]")
{
  // Use shared_ptr for thread-safe error tracking that outlives the router
  auto capturedErrors = std::make_shared<std::vector<mcp::ErrorEvent>>();
  auto errorsMutex = std::make_shared<std::mutex>();

  mcp::jsonrpc::RouterOptions options;
  options.errorReporter = [capturedErrors, errorsMutex](const mcp::ErrorEvent &event) -> void
  {
    const std::scoped_lock lock(*errorsMutex);
    capturedErrors->push_back(event);
  };

  auto router = std::make_unique<mcp::jsonrpc::Router>(options);

  // Set up a message sender that doesn't actually send (to keep requests in-flight)
  std::mutex sentMutex;
  std::condition_variable sentCv;
  std::size_t sentCount = 0;
  router->setOutboundMessageSender(
    [&sentMutex, &sentCv, &sentCount](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message) -> void
    {
      const std::scoped_lock lock(sentMutex);
      ++sentCount;
      if (sentCount == static_cast<std::size_t>(kConcurrentRequestCount))
      {
        sentCv.notify_all();
      }
    });

  const mcp::jsonrpc::RequestContext context;
  std::vector<std::future<mcp::jsonrpc::Response>> futures;
  futures.reserve(kConcurrentRequestCount);

  // Send many requests that will remain in-flight
  for (std::int64_t i = 0; i < kConcurrentRequestCount; ++i)
  {
    mcp::jsonrpc::Request request;
    request.id = i;
    request.method = "tools/call";
    request.params = mcp::jsonrpc::JsonValue::object();

    futures.push_back(router->sendRequest(context, std::move(request)));
  }

  // Await outbound sender delivery before destroying the router (removed-test-map CM-06).
  {
    std::unique_lock<std::mutex> lock(sentMutex);
    REQUIRE(
      sentCv.wait_for(lock, std::chrono::milliseconds(kResponseWaitMillis), [&sentCount]() -> bool { return sentCount == static_cast<std::size_t>(kConcurrentRequestCount); }));
  }
  // Shutdown should not throw
  // Use std::thread instead of std::async to avoid thread pool exhaustion
  REQUIRE_NOTHROW(
    [&]() -> void
    {
      std::promise<void> destroyPromise;
      std::future<void> destroyFuture = destroyPromise.get_future();
      std::thread destroyThread(
        [&]() -> void
        {
          router.reset();
          destroyPromise.set_value();
        });

      REQUIRE(destroyFuture.wait_for(std::chrono::milliseconds(kResponseWaitMillis)) == std::future_status::ready);

      destroyThread.join();
    }());

  // All futures should be resolved (with error since router shut down)
  std::size_t resolvedCount = 0;
  for (auto &future : futures)
  {
    const std::future_status status = future.wait_for(std::chrono::milliseconds(100));
    if (status == std::future_status::ready)
    {
      resolvedCount++;
      // The response should be an error since the router shut down
      const mcp::jsonrpc::Response response = future.get();
      REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response));
    }
  }

  // All futures should be resolved
  REQUIRE(resolvedCount == static_cast<std::size_t>(kConcurrentRequestCount));
}

TEST_CASE("Router shutdown during concurrent dispatchRequest completes all promises", "[jsonrpc][router][concurrency][shutdown]")
{
  // Use shared_ptr for thread-safe tracking that outlives the router
  auto capturedErrors = std::make_shared<std::vector<mcp::ErrorEvent>>();
  auto errorsMutex = std::make_shared<std::mutex>();

  mcp::jsonrpc::RouterOptions options;
  options.errorReporter = [capturedErrors, errorsMutex](const mcp::ErrorEvent &event) -> void
  {
    const std::scoped_lock lock(*errorsMutex);
    capturedErrors->push_back(event);
  };

  auto router = std::make_unique<mcp::jsonrpc::Router>(options);

  // Register a handler that blocks until we signal it
  auto handlerStartedCount = std::make_shared<std::atomic<std::size_t>>(0);
  auto releaseHandlers = std::make_shared<std::promise<void>>();
  // Use shared_future to allow multiple waits across different async operations
  auto releaseFuture = std::make_shared<std::shared_future<void>>(releaseHandlers->get_future());

  router->registerRequestHandler(
    "slow/op",
    [handlerStartedCount, releaseFuture](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
    {
      handlerStartedCount->fetch_add(1, std::memory_order_relaxed);

      return std::async(std::launch::async,
                        [releaseFuture, request]() -> mcp::jsonrpc::Response
                        {
                          releaseFuture->wait();  // Use captured shared_future
                          mcp::jsonrpc::SuccessResponse success;
                          success.id = request.id;
                          success.result = mcp::jsonrpc::JsonValue::object();
                          return mcp::jsonrpc::Response {success};
                        });
    });

  const mcp::jsonrpc::RequestContext context;
  std::vector<std::future<mcp::jsonrpc::Response>> futures;
  futures.reserve(kConcurrentRequestCount);

  // Dispatch many requests concurrently
  for (std::int64_t i = 0; i < kConcurrentRequestCount; ++i)
  {
    mcp::jsonrpc::Request request;
    request.id = i;
    request.method = "slow/op";
    request.params = mcp::jsonrpc::JsonValue::object();

    futures.push_back(router->dispatchRequest(context, std::move(request)));
  }

  // Wait for handlers to start
  while (handlerStartedCount->load() < static_cast<std::size_t>(kConcurrentRequestCount))
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // Shutdown without releasing handlers - should not throw
  // Use std::thread instead of std::async to avoid thread pool exhaustion
  // since handlers already occupy many async threads
  REQUIRE_NOTHROW(
    [&]() -> void
    {
      std::promise<void> destroyPromise;
      std::future<void> destroyFuture = destroyPromise.get_future();
      std::thread destroyThread(
        [&]() -> void
        {
          router.reset();
          destroyPromise.set_value();
        });

      REQUIRE(destroyFuture.wait_for(std::chrono::milliseconds(kResponseWaitMillis)) == std::future_status::ready);

      destroyThread.join();
    }());

  // Now release the handlers (they should complete in the background)
  releaseHandlers->set_value();

  // All futures should be resolved (either successfully or with error)
  std::size_t resolvedCount = 0;
  for (auto &future : futures)
  {
    const std::future_status status = future.wait_for(std::chrono::milliseconds(kResponseWaitMillis));
    if (status == std::future_status::ready)
    {
      resolvedCount++;
      // Just verify we can get the result without throwing
      static_cast<void>(future.get());
    }
  }

  // All futures should be resolved
  REQUIRE(resolvedCount == static_cast<std::size_t>(kConcurrentRequestCount));
}

TEST_CASE("User callback exceptions are contained and reported", "[jsonrpc][router][concurrency][exceptions]")
{
  // Use shared_ptr for thread-safe error tracking
  auto capturedErrors = std::make_shared<std::vector<mcp::ErrorEvent>>();
  auto errorsMutex = std::make_shared<std::mutex>();

  mcp::jsonrpc::RouterOptions options;
  options.errorReporter = [capturedErrors, errorsMutex](const mcp::ErrorEvent &event) -> void
  {
    const std::scoped_lock lock(*errorsMutex);
    capturedErrors->push_back(event);
  };

  mcp::jsonrpc::Router router(options);

  // Register a notification handler that throws
  router.registerNotificationHandler(
    "throwing/notification", [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { throw std::runtime_error("Notification handler error"); });

  // Dispatch a notification - should not throw
  const mcp::jsonrpc::RequestContext context;
  mcp::jsonrpc::Notification notification;
  notification.method = "throwing/notification";
  notification.params = mcp::jsonrpc::JsonValue::object();

  REQUIRE_NOTHROW(router.dispatchNotification(context, notification));

  // Give error reporter time to be called
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  // Verify the error was reported
  {
    const std::scoped_lock lock(*errorsMutex);
    REQUIRE(!capturedErrors->empty());
    bool foundExpectedError = false;
    for (const auto &error : *capturedErrors)
    {
      if (error.message().find("Notification handler error") != std::string::npos)
      {
        foundExpectedError = true;
        break;
      }
    }
    REQUIRE(foundExpectedError);
  }
}

TEST_CASE("Progress callback exceptions are contained and reported", "[jsonrpc][router][concurrency][exceptions]")
{
  // Use shared_ptr for thread-safe error tracking
  auto capturedErrors = std::make_shared<std::vector<mcp::ErrorEvent>>();
  auto errorsMutex = std::make_shared<std::mutex>();

  mcp::jsonrpc::RouterOptions options;
  options.errorReporter = [capturedErrors, errorsMutex](const mcp::ErrorEvent &event) -> void
  {
    const std::scoped_lock lock(*errorsMutex);
    capturedErrors->push_back(event);
  };

  mcp::jsonrpc::Router router(options);
  router.setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message) -> void {});

  // Set up a request with a progress callback that throws
  const mcp::jsonrpc::RequestContext context;
  mcp::jsonrpc::Request request;
  request.id = std::int64_t {1};
  request.method = "tools/call";
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"]["progressToken"] = "progress-1";

  mcp::jsonrpc::OutboundRequestOptions requestOptions;
  requestOptions.onProgress = [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::ProgressUpdate &) -> void { throw std::runtime_error("Progress callback error"); };

  std::future<mcp::jsonrpc::Response> responseFuture = router.sendRequest(context, request, std::move(requestOptions));

  // Send a progress notification - should not throw even though callback throws
  mcp::jsonrpc::Notification progressNotification;
  progressNotification.method = "notifications/progress";
  progressNotification.params = mcp::jsonrpc::JsonValue::object();
  (*progressNotification.params)["progressToken"] = "progress-1";
  (*progressNotification.params)["progress"] = 0.5;

  REQUIRE_NOTHROW(router.dispatchNotification(context, progressNotification));

  // Give error reporter time to be called
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  // Verify the error was reported
  {
    const std::scoped_lock lock(*errorsMutex);
    bool foundExpectedError = false;
    for (const auto &error : *capturedErrors)
    {
      if (error.message().find("Progress callback error") != std::string::npos)
      {
        foundExpectedError = true;
        break;
      }
    }
    REQUIRE(foundExpectedError);
  }

  // Complete the request
  mcp::jsonrpc::SuccessResponse response;
  response.id = std::int64_t {1};
  response.result = mcp::jsonrpc::JsonValue::object();
  router.dispatchResponse(context, mcp::jsonrpc::Response {response});

  REQUIRE(responseFuture.wait_for(std::chrono::milliseconds(kResponseWaitMillis)) == std::future_status::ready);
}
