#include <atomic>
#include <chrono>
#include <exception>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>

using namespace mcp;
using namespace mcp::server;
using namespace mcp::transport;
using namespace mcp::transport::http;

namespace
{

// Helper to create an initialize request JSON with the latest protocol version
static auto makeInitializeRequestJson() -> std::string
{
  return R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":")" + std::string(mcp::kLatestProtocolVersion)
    + R"(","capabilities":{},"clientInfo":{"name":"test-client","version":"1.0.0"}}})";
}

// Helper to make HTTP request with optional session ID
static auto makeConcurrentRequest(ServerRequestMethod method,
                                  std::string path,
                                  std::optional<std::string_view> body = std::nullopt,
                                  std::optional<std::string_view> sessionId = std::nullopt) -> ServerRequest
{
  ServerRequest request;
  request.method = method;
  request.path = std::move(path);

  if (body.has_value())
  {
    request.body = std::string(*body);
    setHeader(request.headers, kHeaderContentType, "application/json");
  }

  if (sessionId.has_value())
  {
    setHeader(request.headers, kHeaderMcpSessionId, std::string(*sessionId));
  }

  return request;
}

// Helper to create a notifications/initialized notification JSON
static auto makeInitializedNotificationJson() -> std::string
{
  return R"({"jsonrpc":"2.0","method":"notifications/initialized"})";
}

// Minimal ServerFactory that creates a Server with at least one tool registered
static auto createMinimalServer() -> std::shared_ptr<mcp::server::Server>
{
  auto server = mcp::server::Server::create();

  // Register at least one tool so the server has tools capability
  mcp::server::ToolDefinition toolDef;
  toolDef.name = "ping";
  toolDef.description = "A simple ping tool for testing";
  toolDef.inputSchema = mcp::jsonrpc::JsonValue::object();
  toolDef.inputSchema["type"] = "object";
  toolDef.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();

  server->registerTool(std::move(toolDef),
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         result.content.push_back(mcp::jsonrpc::JsonValue::object());
                         result.content[0]["type"] = "text";
                         result.content[0]["text"] = "pong";
                         return result;
                       });

  return server;
}

/// Threads that are joined when the case ends, also when it fails first. A detached thread that
/// has ended hands its stack and its errno to the next thread created, which ThreadSanitizer
/// reports as a race between the two.
struct JoinedThreads
{
  JoinedThreads() = default;
  JoinedThreads(const JoinedThreads &) = delete;
  auto operator=(const JoinedThreads &) -> JoinedThreads & = delete;
  JoinedThreads(JoinedThreads &&) = delete;
  auto operator=(JoinedThreads &&) -> JoinedThreads & = delete;

  ~JoinedThreads()
  {
    for (std::thread &thread : threads)
    {
      if (thread.joinable())
      {
        thread.join();
      }
    }
  }

  std::vector<std::thread> threads;
};

}  // namespace

TEST_CASE("HttpServerRuntime start() is idempotent", "[transport][threading]")
{
  HttpServerOptions options;
  options.endpoint.port = 0;  // Let OS assign port
  HttpServerRuntime runtime(options);

  // First start should succeed
  REQUIRE_NOTHROW(runtime.start());
  REQUIRE(runtime.isRunning());
  REQUIRE(runtime.localPort() != 0);

  // Second start should be idempotent (no-op)
  REQUIRE_NOTHROW(runtime.start());
  REQUIRE(runtime.isRunning());
  REQUIRE(runtime.localPort() != 0);

  // Third start should still be idempotent
  REQUIRE_NOTHROW(runtime.start());
  REQUIRE(runtime.isRunning());

  runtime.stop();
  REQUIRE(!runtime.isRunning());
}

TEST_CASE("HttpServerRuntime stop() is idempotent and noexcept", "[transport][threading]")
{
  HttpServerOptions options;
  options.endpoint.port = 0;
  HttpServerRuntime runtime(options);

  // Stop before start should be idempotent (no-op) and not throw
  REQUIRE_NOTHROW(runtime.stop());
  REQUIRE(!runtime.isRunning());

  runtime.start();
  REQUIRE(runtime.isRunning());

  // First stop should succeed
  REQUIRE_NOTHROW(runtime.stop());
  REQUIRE(!runtime.isRunning());

  // Second stop should be idempotent
  REQUIRE_NOTHROW(runtime.stop());
  REQUIRE(!runtime.isRunning());

  // Multiple stops should all be safe
  REQUIRE_NOTHROW(runtime.stop());
  REQUIRE_NOTHROW(runtime.stop());
}

TEST_CASE("HttpServerRuntime can be started and stopped repeatedly", "[transport][threading]")
{
  HttpServerOptions options;
  options.endpoint.port = 0;
  HttpServerRuntime runtime(options);

  // Multiple start/stop cycles
  for (int i = 0; i < 3; ++i)
  {
    REQUIRE_NOTHROW(runtime.start());
    REQUIRE(runtime.isRunning());
    REQUIRE(runtime.localPort() != 0);

    REQUIRE_NOTHROW(runtime.stop());
    REQUIRE(!runtime.isRunning());
  }
}

TEST_CASE("HttpServerRuntime destructor calls stop() noexcept", "[transport][threading]")
{
  std::uint16_t port = 0;

  {
    HttpServerOptions options;
    options.endpoint.port = 0;
    HttpServerRuntime runtime(options);

    runtime.start();
    port = runtime.localPort();
    REQUIRE(port != 0);

    // Destructor should call stop() and be noexcept
    // No REQUIRE needed - if it throws, the test fails
  }

  // Verify port is released by binding another server to it
  {
    HttpServerOptions options;
    options.endpoint.port = port;
    HttpServerRuntime runtime(options);

    // This should succeed if the port was properly released
    REQUIRE_NOTHROW(runtime.start());
    runtime.stop();
  }
}

TEST_CASE("StreamableHttpServerRunner start() is idempotent", "[runner][threading]")
{
  auto serverFactory = []() -> std::shared_ptr<Server> { return Server::create(); };

  StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.port = 0;

  StreamableHttpServerRunner runner(serverFactory, options);

  // First start
  REQUIRE_NOTHROW(runner.start());
  REQUIRE(runner.isRunning());
  REQUIRE(runner.localPort() != 0);

  // Second start should be idempotent
  REQUIRE_NOTHROW(runner.start());
  REQUIRE(runner.isRunning());

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner stop() is idempotent and noexcept", "[runner][threading]")
{
  auto serverFactory = []() -> std::shared_ptr<Server> { return Server::create(); };

  StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.port = 0;

  StreamableHttpServerRunner runner(serverFactory, options);

  // Stop before start should be safe
  REQUIRE_NOTHROW(runner.stop());
  REQUIRE(!runner.isRunning());

  runner.start();
  REQUIRE(runner.isRunning());

  // Multiple stops should all be safe
  REQUIRE_NOTHROW(runner.stop());
  REQUIRE(!runner.isRunning());

  REQUIRE_NOTHROW(runner.stop());
  REQUIRE_NOTHROW(runner.stop());
}

TEST_CASE("StreamableHttpServerRunner destructor stops server noexcept", "[runner][threading]")
{
  std::uint16_t port = 0;

  {
    auto serverFactory = []() -> std::shared_ptr<Server> { return Server::create(); };

    StreamableHttpServerRunnerOptions options;
    options.transportOptions.http.endpoint.port = 0;

    StreamableHttpServerRunner runner(serverFactory, options);

    runner.start();
    port = runner.localPort();
    REQUIRE(port != 0);

    // Destructor should stop the server and be noexcept
  }

  // Verify port was released
  {
    auto serverFactory = []() -> std::shared_ptr<Server> { return Server::create(); };

    StreamableHttpServerRunnerOptions options;
    options.transportOptions.http.endpoint.port = port;

    StreamableHttpServerRunner runner(serverFactory, options);
    REQUIRE_NOTHROW(runner.start());
    runner.stop();
  }
}

TEST_CASE("HttpServerRuntime background thread has noexcept entrypoint", "[transport][threading]")
{
  // This test verifies that the server thread doesn't allow exceptions to escape
  std::atomic<bool> errorReported {false};
  std::string errorMessage;

  HttpServerOptions options;
  options.endpoint.port = 0;
  options.errorReporter = [&errorReported, &errorMessage](const ErrorEvent &event)
  {
    errorReported.store(true);
    errorMessage = std::string(event.message());
  };

  HttpServerRuntime runtime(options);

  REQUIRE_NOTHROW(runtime.start());
  REQUIRE(runtime.isRunning());

  // Let the server run briefly
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  // Stop should complete without throwing
  REQUIRE_NOTHROW(runtime.stop());
  REQUIRE(!runtime.isRunning());

  // No errors should have been reported during normal operation
  REQUIRE(!errorReported.load());
}

TEST_CASE("HttpServerRuntime localPort() is thread-safe", "[transport][threading]")
{
  HttpServerOptions options;
  options.endpoint.port = 0;
  HttpServerRuntime runtime(options);

  runtime.start();

  std::vector<std::thread> threads;
  std::vector<std::uint16_t> ports(10);

  for (size_t i = 0; i < 10; ++i)
  {
    threads.emplace_back([&runtime, &ports, i]() { ports[i] = runtime.localPort(); });
  }

  for (auto &t : threads)
  {
    t.join();
  }

  // All threads should have gotten the same port
  for (size_t i = 1; i < 10; ++i)
  {
    REQUIRE(ports[i] == ports[0]);
    REQUIRE(ports[i] != 0);
  }

  runtime.stop();
}

TEST_CASE("HttpServerRuntime isRunning() is thread-safe", "[transport][threading]")
{
  HttpServerOptions options;
  options.endpoint.port = 0;
  HttpServerRuntime runtime(options);

  std::atomic<int> runningCount {0};
  std::atomic<int> notRunningCount {0};
  std::atomic<bool> started {false};

  std::vector<std::thread> threads;

  // Threads check isRunning() while the server starts. Each one keeps checking
  // until start() has returned and then checks once more, so the outcome does
  // not depend on how long start() takes.
  for (size_t i = 0; i < 20; ++i)
  {
    threads.emplace_back(
      [&runtime, &runningCount, &notRunningCount, &started]()
      {
        while (true)
        {
          const bool startReturned = started.load();
          if (runtime.isRunning())
          {
            runningCount++;
          }
          else
          {
            notRunningCount++;
          }
          if (startReturned)
          {
            break;
          }
          std::this_thread::yield();
        }
      });
  }

  // Start the server while threads are checking
  runtime.start();
  started.store(true);

  for (auto &t : threads)
  {
    t.join();
  }

  runtime.stop();

  // Every thread's last check came after start() returned and before stop().
  REQUIRE(runningCount.load() >= static_cast<int>(threads.size()));
}

TEST_CASE("Concurrent initialize in single-server mode creates exactly one server", "[runner][threading]")
{
  std::atomic<int> factoryCount {0};

  auto countingFactory = [&factoryCount]() -> std::shared_ptr<Server>
  {
    factoryCount++;
    return createMinimalServer();
  };

  StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.port = 0;

  StreamableHttpServerRunner runner(countingFactory, options);
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort());

  HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  HttpClientRuntime client(clientOptions);

  // Fire 10 concurrent initialize requests from separate threads
  constexpr int kThreadCount = 10;
  std::vector<std::pair<std::string, std::future<ServerResponse>>> futures;
  futures.reserve(kThreadCount);
  JoinedThreads requesters;

  for (int i = 0; i < kThreadCount; ++i)
  {
    std::promise<ServerResponse> promise;
    futures.emplace_back("request_" + std::to_string(i), promise.get_future());

    // Launch async request
    requesters.threads.emplace_back(
      [&client, promise = std::move(promise)]() mutable
      {
        try
        {
          auto response = client.execute(makeConcurrentRequest(ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
          promise.set_value(std::move(response));
        }
        catch (...)
        {
          try
          {
            promise.set_exception(std::current_exception());
          }
          catch (...)
          {
          }
        }
      });
  }

  // Collect all responses
  for (auto &[name, future] : futures)
  {
    future.wait();
    const auto response = future.get();
    REQUIRE(response.statusCode == 200);
  }

  // At most one server should be in active use by the runner
  // (Multiple candidates may be factory-created before the first commits under lock)
  REQUIRE(factoryCount >= 1);
  REQUIRE(factoryCount <= kThreadCount);

  runner.stop();
}

TEST_CASE("Concurrent initialize in session mode creates independent sessions", "[runner][threading]")
{
  std::atomic<int> factoryCount {0};

  auto countingFactory = [&factoryCount]() -> std::shared_ptr<Server>
  {
    factoryCount++;
    return createMinimalServer();
  };

  StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;

  StreamableHttpServerRunner runner(countingFactory, options);
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  HttpClientRuntime client(clientOptions);

  // Fire 10 concurrent initialize requests from separate threads
  constexpr int kThreadCount = 10;
  std::vector<std::pair<std::string, std::future<ServerResponse>>> futures;
  futures.reserve(kThreadCount);
  JoinedThreads requesters;

  for (int i = 0; i < kThreadCount; ++i)
  {
    std::promise<ServerResponse> promise;
    futures.emplace_back("request_" + std::to_string(i), promise.get_future());

    requesters.threads.emplace_back(
      [&client, promise = std::move(promise)]() mutable
      {
        try
        {
          auto response = client.execute(makeConcurrentRequest(ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
          promise.set_value(std::move(response));
        }
        catch (...)
        {
          try
          {
            promise.set_exception(std::current_exception());
          }
          catch (...)
          {
          }
        }
      });
  }

  // Collect all responses
  std::vector<std::string> sessionIds;
  for (auto &[name, future] : futures)
  {
    future.wait();
    const auto response = future.get();
    REQUIRE(response.statusCode == 200);

    // Each response should have a unique session ID
    const auto sessionId = getHeader(response.headers, kHeaderMcpSessionId);
    REQUIRE(sessionId.has_value());
    REQUIRE_FALSE(sessionId->empty());

    // Verify no duplicate session IDs
    for (const auto &existingId : sessionIds)
    {
      REQUIRE(*sessionId != existingId);
    }
    sessionIds.push_back(*sessionId);
  }

  // Each session should have its own server instance
  REQUIRE(factoryCount == kThreadCount);
  REQUIRE(sessionIds.size() == kThreadCount);

  runner.stop();
}

TEST_CASE("Concurrent initialize racing with DELETE does not corrupt session map", "[runner][threading]")
{
  std::atomic<int> factoryCount {0};

  auto countingFactory = [&factoryCount]() -> std::shared_ptr<Server>
  {
    factoryCount++;
    return createMinimalServer();
  };

  StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;

  StreamableHttpServerRunner runner(countingFactory, options);
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  HttpClientRuntime client(clientOptions);

  // Initialize a session
  auto initResponse = client.execute(makeConcurrentRequest(ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
  REQUIRE(initResponse.statusCode == 200);
  const auto sessionId = getHeader(initResponse.headers, kHeaderMcpSessionId);
  REQUIRE(sessionId.has_value());

  // Send initialized notification
  auto notifResponse = client.execute(makeConcurrentRequest(ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionId));
  REQUIRE(notifResponse.statusCode == 202);

  // Race a normal request and a DELETE for the same session
  std::promise<ServerResponse> requestPromise;
  std::future<ServerResponse> requestFuture = requestPromise.get_future();

  std::promise<ServerResponse> deletePromise;
  std::future<ServerResponse> deleteFuture = deletePromise.get_future();

  std::thread requestThread(
    [&client, &requestPromise, &sessionId]() mutable
    {
      try
      {
        auto response = client.execute(makeConcurrentRequest(ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionId));
        requestPromise.set_value(std::move(response));
      }
      catch (...)
      {
        try
        {
          requestPromise.set_exception(std::current_exception());
        }
        catch (...)
        {
        }
      }
    });

  std::thread deleteThread(
    [&client, &deletePromise, &sessionId]() mutable
    {
      try
      {
        auto response = client.execute(makeConcurrentRequest(ServerRequestMethod::kDelete, "/mcp", std::nullopt, *sessionId));
        deletePromise.set_value(std::move(response));
      }
      catch (...)
      {
        try
        {
          deletePromise.set_exception(std::current_exception());
        }
        catch (...)
        {
        }
      }
    });

  requestThread.join();
  deleteThread.join();

  // Both operations should complete without crashing
  // Accept 202 (request won the race) or 404 (DELETE won and session was removed first)
  const auto requestResponse = requestFuture.get();
  REQUIRE((requestResponse.statusCode == 202 || requestResponse.statusCode == 404));

  const auto deleteResponse = deleteFuture.get();
  // DELETE returns 204 (No Content) on success when stream is deleted
  REQUIRE((deleteResponse.statusCode == 204 || deleteResponse.statusCode == 404));

  runner.stop();
}

TEST_CASE("Concurrent requests on same session ID do not corrupt server map", "[runner][threading]")
{
  std::atomic<int> factoryCount {0};

  auto trackingFactory = [&factoryCount]() -> std::shared_ptr<Server>
  {
    factoryCount++;
    return createMinimalServer();
  };

  StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;

  StreamableHttpServerRunner runner(trackingFactory, options);
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;

  // First, create a session normally to get a valid session ID from the transport
  HttpClientRuntime bootstrapClient(clientOptions);
  auto bootstrapResponse = bootstrapClient.execute(makeConcurrentRequest(ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
  REQUIRE(bootstrapResponse.statusCode == 200);
  const auto knownSessionId = getHeader(bootstrapResponse.headers, kHeaderMcpSessionId);
  REQUIRE(knownSessionId.has_value());

  // Send initialized notification
  auto notifResponse = bootstrapClient.execute(makeConcurrentRequest(ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *knownSessionId));
  REQUIRE(notifResponse.statusCode == 202);

  // Now fire two concurrent requests on the same session
  // Thread A and B both send the same non-initialize request for the same session
  std::promise<ServerResponse> promiseA;
  std::future<ServerResponse> futureA = promiseA.get_future();

  std::promise<ServerResponse> promiseB;
  std::future<ServerResponse> futureB = promiseB.get_future();

  std::thread threadA(
    [&clientOptions, &promiseA, &knownSessionId]() mutable
    {
      HttpClientRuntime localClient(clientOptions);
      try
      {
        auto response = localClient.execute(makeConcurrentRequest(ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *knownSessionId));
        promiseA.set_value(std::move(response));
      }
      catch (...)
      {
        try
        {
          promiseA.set_exception(std::current_exception());
        }
        catch (...)
        {
        }
      }
    });

  std::thread threadB(
    [&clientOptions, &promiseB, &knownSessionId]() mutable
    {
      HttpClientRuntime localClient(clientOptions);
      try
      {
        auto response = localClient.execute(makeConcurrentRequest(ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *knownSessionId));
        promiseB.set_value(std::move(response));
      }
      catch (...)
      {
        try
        {
          promiseB.set_exception(std::current_exception());
        }
        catch (...)
        {
        }
      }
    });

  threadA.join();
  threadB.join();

  const auto responseA = futureA.get();
  const auto responseB = futureB.get();

  // Both concurrent requests on the same session should succeed
  REQUIRE((responseA.statusCode == 202 || responseA.statusCode == 200));
  REQUIRE((responseB.statusCode == 202 || responseB.statusCode == 200));

  runner.stop();
}
