#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <boost/asio/post.hpp>
#include <boost/asio/thread_pool.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/http/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/server/subscription.hpp>
#include <mcp/server/subscription_registry.hpp>
#include <mcp/transport/all.hpp>

namespace
{

namespace mcp_transport = mcp::transport;
namespace mcp_http = mcp::transport::http;

// Helper to create an initialize request JSON with the latest protocol version
static auto makeInitializeRequestJson() -> std::string
{
  return R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":")" + std::string(mcp::kLatestProtocolVersion)
    + R"(","capabilities":{},"clientInfo":{"name":"test-client","version":"1.0.0"}}})";
}

// Helper to create a notifications/initialized notification JSON
static auto makeInitializedNotificationJson() -> std::string
{
  return R"({"jsonrpc":"2.0","method":"notifications/initialized"})";
}

// Helper to create a server notification JSON
static auto makeServerNotificationJson() -> std::string
{
  return R"({"jsonrpc":"2.0","method":"test/notification","params":{}})";
}

// Helper to create a stateless ("modern") request body carrying `_meta` with
// the io.modelcontextprotocol/* protocol fields.
static auto makeModernRequestBodyJson(std::int64_t id, std::string method) -> std::string
{
  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();
  params["_meta"] = std::move(meta);

  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::move(method);
  request.params = std::move(params);
  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {request});
}

static auto makeModernToolCallBodyJson(std::int64_t id, std::string toolName, mcp::jsonrpc::JsonValue arguments) -> std::string
{
  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();
  params["_meta"] = std::move(meta);
  params["name"] = std::move(toolName);
  params["arguments"] = std::move(arguments);

  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = "tools/call";
  request.params = std::move(params);
  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {request});
}

// Helper to make HTTP request with optional session ID
static auto makeRequest(mcp_http::ServerRequestMethod method,
                        std::string path,
                        std::optional<std::string_view> body = std::nullopt,
                        std::optional<std::string_view> sessionId = std::nullopt,
                        std::optional<std::string_view> accept = std::nullopt,
                        std::optional<std::string_view> lastEventId = std::nullopt,
                        std::optional<std::string_view> protocolVersion = std::nullopt) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = method;
  request.path = std::move(path);

  if (body.has_value())
  {
    request.body = std::string(*body);
    mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
  }

  if (sessionId.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpSessionId, std::string(*sessionId));
  }

  if (accept.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderAccept, std::string(*accept));
  }

  if (lastEventId.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderLastEventId, std::string(*lastEventId));
  }

  if (protocolVersion.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(*protocolVersion));
  }

  if (protocolVersion.has_value() && body.has_value())
  {
    const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(*body);
    const std::optional<std::string_view> requestMethod = mcp::transport::http::requestMethodOf(message);
    if (requestMethod.has_value())
    {
      mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpMethod, std::string(*requestMethod));
    }
  }

  return request;
}

// Minimal ServerFactory that creates a Server with at least one tool registered
// This is required for initialize to succeed (server needs to have capabilities)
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

static auto createHeaderAnnotatedServer() -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition toolDef;
  toolDef.name = "echo-region";
  toolDef.inputSchema = mcp::jsonrpc::JsonValue::object();
  toolDef.inputSchema["type"] = "object";
  toolDef.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  toolDef.inputSchema["properties"]["region"] = mcp::jsonrpc::JsonValue::object();
  toolDef.inputSchema["properties"]["region"]["type"] = "string";
  toolDef.inputSchema["properties"]["region"]["x-mcp-header"] = "Region";

  server->registerTool(std::move(toolDef),
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         return result;
                       });
  return server;
}

// Server advertising tools.listChanged so modern subscriptions/listen honors
// toolsListChanged (needed for subscription fan-out tests).
static auto createListChangedServer() -> std::shared_ptr<mcp::server::Server>
{
  mcp::lifecycle::session::ToolsCapability toolsCapability;
  toolsCapability.listChanged = true;
  mcp::lifecycle::session::ServerCapabilities capabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt);

  mcp::server::ServerConfiguration config;
  config.capabilities = capabilities;
  return mcp::server::Server::create(std::move(config));
}

// Modern (2026-07-28) subscriptions/listen request body opting into
// notifications/tools/list_changed.
static auto makeModernListenRequestBodyJson(std::int64_t id) -> std::string
{
  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();
  params["_meta"] = std::move(meta);
  mcp::jsonrpc::JsonValue notifications = mcp::jsonrpc::JsonValue::object();
  notifications["toolsListChanged"] = true;
  params["notifications"] = std::move(notifications);

  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::string(mcp::server::kSubscriptionsListenMethod);
  request.params = std::move(params);
  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {request});
}

}  // namespace

TEST_CASE("StreamableHttpServerRunner starts and stops cleanly on ephemeral port", "[server][streamable_http_runner]")
{
  // Create runner with factory that produces minimal server
  mcp::server::StreamableHttpServerRunner runner(createMinimalServer);
  runner.start();

  // Verify server is running and has a valid port
  REQUIRE(runner.isRunning());
  REQUIRE(runner.localPort() > 0);

  // Stop the runner
  runner.stop();

  // Verify server is stopped
  REQUIRE_FALSE(runner.isRunning());
}

TEST_CASE("StreamableHttpServerRunner creates independent sessions with requireSessionId=true", "[server][streamable_http_runner]")
{
  // Track factory invocations
  std::atomic<int> factoryCount {0};
  std::vector<std::shared_ptr<mcp::server::Server>> createdServers;

  auto countingFactory = [&factoryCount, &createdServers]() -> std::shared_ptr<mcp::server::Server>
  {
    auto server = createMinimalServer();
    factoryCount++;
    createdServers.push_back(server);
    return server;
  };

  // Create runner with requireSessionId=true
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;

  mcp::server::StreamableHttpServerRunner runner(std::move(countingFactory), std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  // Create client runtime
  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  // Step 1: Initialize session A (no session ID in request, expect MCP-Session-Id in response)
  mcp_http::ServerResponse initResponseA = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));

  REQUIRE(initResponseA.statusCode == 200);
  const std::optional<std::string> sessionIdA = mcp_http::getHeader(initResponseA.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionIdA.has_value());
  REQUIRE_FALSE(sessionIdA->empty());

  // Step 2: Send notifications/initialized for session A
  mcp_http::ServerResponse notificationA = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionIdA));

  REQUIRE(notificationA.statusCode == 202);

  // Step 3: Initialize session B (no session ID in request, expect different MCP-Session-Id)
  mcp_http::ServerResponse initResponseB = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));

  REQUIRE(initResponseB.statusCode == 200);
  const std::optional<std::string> sessionIdB = mcp_http::getHeader(initResponseB.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionIdB.has_value());
  REQUIRE_FALSE(sessionIdB->empty());

  // Verify the two session IDs are different
  REQUIRE(*sessionIdA != *sessionIdB);

  // Step 4: Send notifications/initialized for session B
  mcp_http::ServerResponse notificationB = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionIdB));

  REQUIRE(notificationB.statusCode == 202);

  // Step 5: Assert factory count == 2 (one server per session)
  REQUIRE(factoryCount == 2);
  REQUIRE(createdServers.size() == 2);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner supports SSE endpoint with valid session", "[server][streamable_http_runner]")
{
  // Create runner with requireSessionId=true
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;

  mcp::server::StreamableHttpServerRunner runner(createMinimalServer, std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  // Create client runtime
  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  // Initialize session A
  mcp_http::ServerResponse initResponseA = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));

  REQUIRE(initResponseA.statusCode == 200);
  const std::optional<std::string> sessionIdA = mcp_http::getHeader(initResponseA.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionIdA.has_value());

  // Send notifications/initialized for session A
  mcp_http::ServerResponse notificationA = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionIdA));

  REQUIRE(notificationA.statusCode == 202);

  // Open a GET SSE listen request for session A
  mcp_http::ServerResponse sseResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, *sessionIdA, "text/event-stream"));

  // Verify SSE endpoint works when session is valid - check body content and status
  // Note: response.sse field may not be populated in all cases, but body will contain SSE format
  REQUIRE(sseResponse.statusCode == 200);
  // Verify content-type is text/event-stream
  const std::optional<std::string> contentType = mcp_http::getHeader(sseResponse.headers, mcp_http::kHeaderContentType);
  REQUIRE(contentType.has_value());
  REQUIRE(*contentType == "text/event-stream");
  // Verify body contains valid SSE (id field should be present)
  REQUIRE(sseResponse.body.find("id:") != std::string::npos);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner rejects requests without session when requireSessionId=true", "[server][streamable_http_runner]")
{
  // Create runner with requireSessionId=true
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;

  mcp::server::StreamableHttpServerRunner runner(createMinimalServer, std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  // Create client runtime
  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  // Try to send a request without a session ID (other than initialize)
  // First initialize to get a session
  mcp_http::ServerResponse initResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));

  REQUIRE(initResponse.statusCode == 200);
  const std::optional<std::string> sessionId = mcp_http::getHeader(initResponse.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionId.has_value());

  // Send notifications/initialized
  mcp_http::ServerResponse notificationResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionId));

  REQUIRE(notificationResponse.statusCode == 202);

  // Now try to send a non-initialize request without session ID - expect HTTP 400
  mcp_http::ServerResponse missingSessionResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson()));

  REQUIRE(missingSessionResponse.statusCode == 400);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner routes outbound notifications via SSE", "[server][streamable_http_runner]")
{
  // Track factory invocations and capture created servers
  std::atomic<int> factoryCount {0};
  std::vector<std::shared_ptr<mcp::server::Server>> createdServers;

  auto countingFactory = [&factoryCount, &createdServers]() -> std::shared_ptr<mcp::server::Server>
  {
    auto server = createMinimalServer();
    factoryCount++;
    createdServers.push_back(server);
    return server;
  };

  // Create runner with requireSessionId=true
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;

  mcp::server::StreamableHttpServerRunner runner(std::move(countingFactory), std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  // Create client runtime
  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  // Step 1: Initialize session A (POST initialize), capture sessionIdA
  mcp_http::ServerResponse initResponseA = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));

  REQUIRE(initResponseA.statusCode == 200);
  const std::optional<std::string> sessionIdA = mcp_http::getHeader(initResponseA.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionIdA.has_value());
  REQUIRE_FALSE(sessionIdA->empty());

  // Send notifications/initialized to complete session initialization
  mcp_http::ServerResponse notificationInit = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionIdA));
  REQUIRE(notificationInit.statusCode == 202);

  // Verify factory was called once and server was created
  REQUIRE(factoryCount == 1);
  REQUIRE(createdServers.size() == 1);

  // Step 2 & 3: Open SSE stream for session A via GET with Accept, MCP-Session-Id, and MCP-Protocol-Version
  mcp_http::ServerResponse sseResponse = client.execute(
    makeRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, *sessionIdA, "text/event-stream", std::nullopt, std::string(mcp::sdk::kProtocolVersion20251125)));

  REQUIRE(sseResponse.statusCode == 200);

  // Extract Last-Event-ID from the first SSE response
  const std::optional<std::string> contentType = mcp_http::getHeader(sseResponse.headers, mcp_http::kHeaderContentType);
  REQUIRE(contentType.has_value());
  REQUIRE(*contentType == "text/event-stream");

  // Parse SSE events to get the event ID for polling
  std::string sseBody = sseResponse.body;
  REQUIRE(!sseBody.empty());

  auto events = mcp::http::sse::parseEvents(sseBody);
  REQUIRE(!events.empty());

  // Find the event with an ID (this is the cursor for polling)
  std::optional<std::string> lastEventId;
  for (const auto &event : events)
  {
    if (event.id.has_value() && !event.id->empty())
    {
      lastEventId = event.id;
      break;
    }
  }
  REQUIRE(lastEventId.has_value());

  // Step 4: Use the captured Server instance for session A
  REQUIRE(createdServers.size() == 1);
  auto &serverA = createdServers[0];

  // Step 5: Call sendNotification on the server
  mcp::jsonrpc::Notification testNotification;
  testNotification.method = "test/notification";
  testNotification.params = mcp::jsonrpc::JsonValue::object();
  (*testNotification.params)["message"] = "hello from server";

  mcp::jsonrpc::RequestContext context;
  context.sessionId = *sessionIdA;
  context.protocolVersion = std::string(mcp::kLatestProtocolVersion);

  serverA->sendNotification(context, testNotification);

  // Step 6: Poll the SSE stream using Last-Event-ID. The poll is a legacy
  // GET/resume flow; its MCP-Protocol-Version header must stay pinned to a
  // legacy revision (kLatestProtocolVersion now tracks the stateless
  // 2026-07-28 revision, which has no GET stream).
  mcp_http::ServerResponse polledResponse = client.execute(
    makeRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, *sessionIdA, "text/event-stream", *lastEventId, std::string(mcp::sdk::kProtocolVersion20251125)));

  REQUIRE(polledResponse.statusCode == 200);

  // Step 7: Parse SSE events from polled response
  std::string polledBody = polledResponse.body;
  REQUIRE(!polledBody.empty());

  auto polledEvents = mcp::http::sse::parseEvents(polledBody);

  // Find the notification event
  bool foundNotification = false;
  for (const auto &event : polledEvents)
  {
    if (!event.data.empty())
    {
      // Parse event.data as JSON-RPC message
      auto message = mcp::jsonrpc::parseMessage(event.data);

      // Check if it's a notification with the expected method
      if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
      {
        const auto &receivedNotification = std::get<mcp::jsonrpc::Notification>(message);
        if (receivedNotification.method == "test/notification")
        {
          foundNotification = true;
          // Verify the params contain our message
          if (receivedNotification.params.has_value())
          {
            REQUIRE(receivedNotification.params->contains("message"));
            REQUIRE((*receivedNotification.params)["message"].as<std::string>() == "hello from server");
          }
          break;
        }
      }
    }
  }

  REQUIRE(foundNotification);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner initializes on first request when requireSessionId=false", "[server][streamable_http_runner]")
{
  // Track factory invocations
  std::atomic<int> factoryCount {0};

  auto countingFactory = [&factoryCount]() -> std::shared_ptr<mcp::server::Server>
  {
    factoryCount++;
    return createMinimalServer();
  };

  // Create runner with requireSessionId=false (single-server mode)
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = false;

  mcp::server::StreamableHttpServerRunner runner(std::move(countingFactory), std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  // Create client runtime
  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  // start() builds and validates one server (Server::validateStart) before
  // it accepts connections; that server is the one the first initialize uses.
  REQUIRE(factoryCount == 1);

  // Send initialize request
  mcp_http::ServerResponse initResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));

  REQUIRE(initResponse.statusCode == 200);

  // No further server was created for the first initialize.
  REQUIRE(factoryCount == 1);

  // Send notifications/initialized
  mcp_http::ServerResponse notificationResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson()));

  REQUIRE(notificationResponse.statusCode == 202);

  runner.stop();
}

TEST_CASE("DELETE reclaims session and stream records in StreamableHttpServer", "[server][streamable_http_runner]")
{
  // Create runner with requireSessionId=true
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;

  mcp::server::StreamableHttpServerRunner runner(createMinimalServer, std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  // Create client runtime
  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  // Step 1: Initialize session A and capture sessionId
  mcp_http::ServerResponse initResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
  REQUIRE(initResponse.statusCode == 200);
  const std::optional<std::string> sessionId = mcp_http::getHeader(initResponse.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionId.has_value());
  REQUIRE_FALSE(sessionId->empty());

  // Send notifications/initialized to complete session initialization
  mcp_http::ServerResponse notificationInit = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionId));
  REQUIRE(notificationInit.statusCode == 202);

  // Step 2: Open GET SSE stream for the session and capture streamId from Last-Event-ID
  mcp_http::ServerResponse sseResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, *sessionId, "text/event-stream"));
  REQUIRE(sseResponse.statusCode == 200);

  const std::optional<std::string> contentType = mcp_http::getHeader(sseResponse.headers, mcp_http::kHeaderContentType);
  REQUIRE(contentType.has_value());
  REQUIRE(*contentType == "text/event-stream");

  // Parse SSE events to get the streamId embedded in the event IDs
  const std::string sseBody = sseResponse.body;
  REQUIRE_FALSE(sseBody.empty());
  const auto events = mcp::http::sse::parseEvents(sseBody);
  REQUIRE_FALSE(events.empty());

  std::optional<std::string> lastEventId;
  for (const auto &event : events)
  {
    if (event.id.has_value() && !event.id->empty())
    {
      lastEventId = event.id;
      break;
    }
  }
  REQUIRE(lastEventId.has_value());

  const auto eventCursor = mcp::http::sse::parseEventId(*lastEventId);
  REQUIRE(eventCursor.has_value());
  const std::string capturedStreamId = std::string(eventCursor->streamId);
  REQUIRE_FALSE(capturedStreamId.empty());

  // Step 3: DELETE the session
  mcp_http::ServerResponse deleteResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, *sessionId));
  REQUIRE(deleteResponse.statusCode == 204);

  // Step 4: GET SSE resume with the old streamId should return 404 (stream erased)
  const std::string resumeLastEventId = capturedStreamId + ":0";
  mcp_http::ServerResponse resumeResponse =
    client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, *sessionId, "text/event-stream", resumeLastEventId));
  REQUIRE(resumeResponse.statusCode == 404);

  // Step 5: POST with the old sessionId should return 404 (session erased)
  mcp_http::ServerResponse postAfterDelete = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), *sessionId));
  REQUIRE(postAfterDelete.statusCode == 404);

  runner.stop();
}

TEST_CASE("StreamableHttpServer survives repeated create/terminate cycles without memory leak", "[server][streamable_http_runner]")
{
  constexpr int kCycleCount = 5;

  // Create runner with requireSessionId=true
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;

  mcp::server::StreamableHttpServerRunner runner(createMinimalServer, std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  // Create client runtime
  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  for (int cycle = 0; cycle < kCycleCount; ++cycle)
  {
    // Initialize a new session
    mcp_http::ServerResponse initResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
    REQUIRE(initResponse.statusCode == 200);
    const std::optional<std::string> sessionId = mcp_http::getHeader(initResponse.headers, mcp_http::kHeaderMcpSessionId);
    REQUIRE(sessionId.has_value());

    // Send notifications/initialized
    mcp_http::ServerResponse notificationResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionId));
    REQUIRE(notificationResponse.statusCode == 202);

    // Open GET SSE stream
    mcp_http::ServerResponse sseResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, *sessionId, "text/event-stream"));
    REQUIRE(sseResponse.statusCode == 200);

    // Delete the session - this should reclaim session and stream records
    mcp_http::ServerResponse deleteResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, *sessionId));
    REQUIRE(deleteResponse.statusCode == 204);

    // Verify session is gone: POST with old sessionId should return 404
    mcp_http::ServerResponse postAfterDelete = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), *sessionId));
    REQUIRE(postAfterDelete.statusCode == 404);
  }

  // After all cycles, create a brand new session and verify everything still works
  mcp_http::ServerResponse freshInit = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
  REQUIRE(freshInit.statusCode == 200);
  const std::optional<std::string> freshSessionId = mcp_http::getHeader(freshInit.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(freshSessionId.has_value());

  mcp_http::ServerResponse freshNotification = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *freshSessionId));
  REQUIRE(freshNotification.statusCode == 202);

  mcp_http::ServerResponse freshSse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, *freshSessionId, "text/event-stream"));
  REQUIRE(freshSse.statusCode == 200);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner evicts idle sessions after idleSessionTimeout", "[server][streamable_http_runner]")
{
  // The idle timeout is far above what a request takes on a loaded machine
  // or under a sanitizer: with 100 ms the "immediate" post below arrived too
  // late on the ThreadSanitizer lane and found the session evicted.
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;
  options.idleSessionTimeout = std::chrono::milliseconds(1000);

  mcp::server::StreamableHttpServerRunner runner(createMinimalServer, std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  // Initialize a session
  mcp_http::ServerResponse initResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
  REQUIRE(initResponse.statusCode == 200);
  const std::optional<std::string> sessionId = mcp_http::getHeader(initResponse.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionId.has_value());

  // Send notifications/initialized
  mcp_http::ServerResponse notificationResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionId));
  REQUIRE(notificationResponse.statusCode == 202);

  // Post immediately - should succeed
  mcp_http::ServerResponse immediatePost = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), *sessionId));
  REQUIRE(immediatePost.statusCode == 202);

  // Wait past idle timeout
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));

  // Post again - this triggers eviction. The notification handler returns false
  // because the session was removed, resulting in HTTP 400.
  mcp_http::ServerResponse afterIdle = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), *sessionId));
  REQUIRE(afterIdle.statusCode == 400);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner activity refreshes idle timer", "[server][streamable_http_runner]")
{
  // The activity spans more than one idle timeout, in steps of a third of it: a session whose
  // timer were not refreshed would be gone before the last post, and a stall of the machine has
  // to exceed two seconds before a refreshed one is.
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;
  options.idleSessionTimeout = std::chrono::milliseconds(3000);

  mcp::server::StreamableHttpServerRunner runner(createMinimalServer, std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  // Initialize a session
  mcp_http::ServerResponse initResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
  REQUIRE(initResponse.statusCode == 200);
  const std::optional<std::string> sessionId = mcp_http::getHeader(initResponse.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionId.has_value());

  // Send notifications/initialized
  mcp_http::ServerResponse notificationResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionId));
  REQUIRE(notificationResponse.statusCode == 202);

  // Wiggle activity below timeout threshold (every 1000ms < 3000ms TTL), for 4000ms in all
  for (int i = 0; i < 4; ++i)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    mcp_http::ServerResponse wiggle = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), *sessionId));
    REQUIRE(wiggle.statusCode == 202);
  }

  // Session should still be alive
  mcp_http::ServerResponse finalPost = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), *sessionId));
  REQUIRE(finalPost.statusCode == 202);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner evicts oldest session when maxSessionCount exceeded", "[server][streamable_http_runner]")
{
  // Track which session IDs are alive
  std::atomic<int> factoryCount {0};
  std::vector<std::string> sessionIds;

  auto countingFactory = [&factoryCount]() -> std::shared_ptr<mcp::server::Server>
  {
    factoryCount++;
    return createMinimalServer();
  };

  // Create runner with max 2 sessions
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;
  options.maxSessionCount = 2;

  mcp::server::StreamableHttpServerRunner runner(std::move(countingFactory), std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  // Create session A
  {
    mcp_http::ServerResponse init = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
    REQUIRE(init.statusCode == 200);
    const auto sid = mcp_http::getHeader(init.headers, mcp_http::kHeaderMcpSessionId);
    REQUIRE(sid.has_value());
    sessionIds.push_back(*sid);
    mcp_http::ServerResponse notif = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sid));
    REQUIRE(notif.statusCode == 202);
  }

  // Small delay so session A has older activity
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  // Create session B
  {
    mcp_http::ServerResponse init = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
    REQUIRE(init.statusCode == 200);
    const auto sid = mcp_http::getHeader(init.headers, mcp_http::kHeaderMcpSessionId);
    REQUIRE(sid.has_value());
    sessionIds.push_back(*sid);
    mcp_http::ServerResponse notif = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sid));
    REQUIRE(notif.statusCode == 202);
  }

  // Small delay
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  // Create session C - this should evict session A (oldest, LRU)
  std::string sessionIdC;
  {
    mcp_http::ServerResponse init = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
    REQUIRE(init.statusCode == 200);
    const auto sid = mcp_http::getHeader(init.headers, mcp_http::kHeaderMcpSessionId);
    REQUIRE(sid.has_value());
    sessionIdC = *sid;
    mcp_http::ServerResponse notif = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sid));
    REQUIRE(notif.statusCode == 202);
  }

  // Factory should have been called 3 times (one per session)
  REQUIRE(factoryCount == 3);

  // Session A should now be evicted (oldest) - the transport already removed A's
  // session state during the eviction, so posting yields 404.
  mcp_http::ServerResponse postA = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), sessionIds[0]));
  REQUIRE(postA.statusCode == 404);

  // Session B and C should still be alive
  mcp_http::ServerResponse postB = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), sessionIds[1]));
  REQUIRE(postB.statusCode == 202);

  mcp_http::ServerResponse postC = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), sessionIdC));
  REQUIRE(postC.statusCode == 202);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner LRU evicts oldest when at maxSessionCount", "[server][streamable_http_runner]")
{
  // Factory tracking
  std::atomic<int> factoryCount {0};
  std::vector<std::string> sessionIds;

  auto countingFactory = [&factoryCount]() -> std::shared_ptr<mcp::server::Server>
  {
    factoryCount++;
    return createMinimalServer();
  };

  // max=1 with no idle timeout - creating a second session evicts the first via LRU
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;
  options.maxSessionCount = 1;

  mcp::server::StreamableHttpServerRunner runner(std::move(countingFactory), std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  // Create session A
  {
    mcp_http::ServerResponse init = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
    REQUIRE(init.statusCode == 200);
    const auto sid = mcp_http::getHeader(init.headers, mcp_http::kHeaderMcpSessionId);
    REQUIRE(sid.has_value());
    sessionIds.push_back(*sid);
    mcp_http::ServerResponse notif = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sid));
    REQUIRE(notif.statusCode == 202);
  }

  REQUIRE(factoryCount == 1);

  // Create session B - this should evict session A via LRU
  {
    mcp_http::ServerResponse init = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
    REQUIRE(init.statusCode == 200);
    const auto sid = mcp_http::getHeader(init.headers, mcp_http::kHeaderMcpSessionId);
    REQUIRE(sid.has_value());
    sessionIds.push_back(*sid);
  }

  // Two sessions were created (A and B)
  REQUIRE(factoryCount == 2);

  // Session A should be evicted (oldest) - the transport already removed A's
  // session state during the eviction, so posting yields 404.
  mcp_http::ServerResponse postA = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), sessionIds[0]));
  REQUIRE(postA.statusCode == 404);

  // Session B should still be alive (no idle timeout set)
  mcp_http::ServerResponse postB = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), sessionIds[1]));
  REQUIRE(postB.statusCode == 202);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner default options preserve existing behavior", "[server][streamable_http_runner]")
{
  // Track factory invocations
  std::atomic<int> factoryCount {0};

  auto countingFactory = [&factoryCount]() -> std::shared_ptr<mcp::server::Server>
  {
    factoryCount++;
    return createMinimalServer();
  };

  // Create runner with requireSessionId=true but NO idle/max options (default)
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;

  mcp::server::StreamableHttpServerRunner runner(std::move(countingFactory), std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  // Initialize and use a session without DELETE - should survive indefinitely
  mcp_http::ServerResponse init = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
  REQUIRE(init.statusCode == 200);
  const auto sessionId = mcp_http::getHeader(init.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionId.has_value());
  mcp_http::ServerResponse notif = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionId));
  REQUIRE(notif.statusCode == 202);

  // Session should survive without explicit DELETE
  mcp_http::ServerResponse post1 = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), *sessionId));
  REQUIRE(post1.statusCode == 202);

  mcp_http::ServerResponse post2 = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), *sessionId));
  REQUIRE(post2.statusCode == 202);

  REQUIRE(factoryCount == 1);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner rejects new sessions when maxSessionCount is zero", "[server][streamable_http_runner]")
{
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;
  options.maxSessionCount = 0;

  mcp::server::StreamableHttpServerRunner runner(createMinimalServer, std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  mcp_http::ServerResponse init = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
  REQUIRE(init.statusCode == 200);
  const auto message = mcp::jsonrpc::parseMessage(init.body);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(message));

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner cleans transport state on idle eviction", "[server][streamable_http_runner]")
{
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;
  options.idleSessionTimeout = std::chrono::milliseconds(1000);

  mcp::server::StreamableHttpServerRunner runner(createMinimalServer, std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  // Create session and open an SSE stream
  mcp_http::ServerResponse init = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
  REQUIRE(init.statusCode == 200);
  const auto sessionId = mcp_http::getHeader(init.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionId.has_value());
  mcp_http::ServerResponse notif = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionId));
  REQUIRE(notif.statusCode == 202);

  // Open SSE stream
  mcp_http::ServerResponse sseResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, *sessionId, "text/event-stream"));
  REQUIRE(sseResponse.statusCode == 200);

  // Extract stream ID from first event
  const auto events = mcp::http::sse::parseEvents(sseResponse.body);
  REQUIRE_FALSE(events.empty());
  std::optional<std::string> lastEventId;
  for (const auto &event : events)
  {
    if (event.id.has_value() && !event.id->empty())
    {
      lastEventId = event.id;
      break;
    }
  }
  REQUIRE(lastEventId.has_value());

  // Wait past idle timeout
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));

  // Trigger eviction by making a POST - session should be gone.
  // The notification handler returns false, resulting in HTTP 400.
  mcp_http::ServerResponse postAfterIdle = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeServerNotificationJson(), *sessionId));
  REQUIRE(postAfterIdle.statusCode == 400);

  // Verify transport state is also cleaned: GET with old sessionId should be 404
  mcp_http::ServerResponse getAfterEviction = client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, *sessionId, "text/event-stream", *lastEventId));
  REQUIRE(getAfterEviction.statusCode == 404);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner serves stateless modern requests from one shared Server instance", "[server][streamable_http_runner][stateless]")
{
  // Track factory invocations
  std::atomic<int> factoryCount {0};

  auto countingFactory = [&factoryCount]() -> std::shared_ptr<mcp::server::Server>
  {
    factoryCount++;
    return createMinimalServer();
  };

  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;

  mcp::server::StreamableHttpServerRunner runner(std::move(countingFactory), std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  // Multiple modern requests: no session required (requireSessionId is on),
  // no session issued, and exactly ONE shared server instance is created.
  for (std::int64_t id = 1; id <= 5; ++id)
  {
    const mcp_http::ServerResponse response = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost,
                                                                         "/mcp",
                                                                         makeModernRequestBodyJson(id, "ping"),
                                                                         std::nullopt,
                                                                         std::nullopt,
                                                                         std::nullopt,
                                                                         std::string_view(mcp::sdk::kProtocolVersion20260728)));

    REQUIRE((response.statusCode == 200 || response.statusCode == 404));

    REQUIRE_FALSE(mcp_http::getHeader(response.headers, mcp_http::kHeaderMcpSessionId).has_value());

    const mcp::jsonrpc::Message responseMessage = mcp::jsonrpc::parseMessage(response.body);
    if (std::holds_alternative<mcp::jsonrpc::ErrorResponse>(responseMessage))
    {
      // Modern status mapping: unknown methods answer -32601 with HTTP 404.
      REQUIRE(response.statusCode == 404);
      REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(responseMessage).id == mcp::jsonrpc::RequestId {id});
    }
    else
    {
      REQUIRE(response.statusCode == 200);
      REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(responseMessage));
      REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(responseMessage).id == mcp::jsonrpc::RequestId {id});
    }
  }

  REQUIRE(factoryCount == 1);

  // Legacy initialize on the same runner still creates its own per-session
  // server instance alongside the shared stateless one.
  const mcp_http::ServerResponse initResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
  REQUIRE(initResponse.statusCode == 200);
  REQUIRE(mcp_http::getHeader(initResponse.headers, mcp_http::kHeaderMcpSessionId).has_value());
  REQUIRE(factoryCount == 2);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner handles concurrent stateless requests on one shared instance", "[server][streamable_http_runner][stateless][concurrency]")
{
  // Track factory invocations
  std::atomic<int> factoryCount {0};

  auto countingFactory = [&factoryCount]() -> std::shared_ptr<mcp::server::Server>
  {
    factoryCount++;
    return createMinimalServer();
  };

  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;

  mcp::server::StreamableHttpServerRunner runner(std::move(countingFactory), std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

  constexpr int kThreadCount = 8;
  constexpr int kRequestsPerThread = 5;

  std::atomic<int> failures {0};
  std::vector<std::thread> threads;
  threads.reserve(kThreadCount);

  for (int threadIndex = 0; threadIndex < kThreadCount; ++threadIndex)
  {
    threads.emplace_back(
      [&failures, &baseUrl, threadIndex, kRequestsPerThread]()
      {
        mcp_transport::http::HttpClientOptions clientOptions;
        clientOptions.endpointUrl = baseUrl;
        mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

        for (int requestIndex = 0; requestIndex < kRequestsPerThread; ++requestIndex)
        {
          const std::int64_t id = threadIndex * 100 + requestIndex;
          const mcp_http::ServerResponse response = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost,
                                                                               "/mcp",
                                                                               makeModernRequestBodyJson(id, "ping"),
                                                                               std::nullopt,
                                                                               std::nullopt,
                                                                               std::nullopt,
                                                                               std::string_view(mcp::sdk::kProtocolVersion20260728)));

          // Modern status mapping: success -> 200; unknown method -> 404
          // (the JSON-RPC body still echoes the request id).
          if (response.statusCode != 200 && response.statusCode != 404)
          {
            failures++;
            continue;
          }

          if (mcp_http::getHeader(response.headers, mcp_http::kHeaderMcpSessionId).has_value())
          {
            failures++;
            continue;
          }

          const mcp::jsonrpc::Message responseMessage = mcp::jsonrpc::parseMessage(response.body);
          if (std::holds_alternative<mcp::jsonrpc::ErrorResponse>(responseMessage))
          {
            if (std::get<mcp::jsonrpc::ErrorResponse>(responseMessage).id != mcp::jsonrpc::RequestId {id})
            {
              failures++;
            }
          }
          else if (std::holds_alternative<mcp::jsonrpc::SuccessResponse>(responseMessage))
          {
            if (std::get<mcp::jsonrpc::SuccessResponse>(responseMessage).id != mcp::jsonrpc::RequestId {id})
            {
              failures++;
            }
          }
          else
          {
            failures++;
          }
        }
      });
  }

  for (std::thread &thread : threads)
  {
    thread.join();
  }

  // All concurrent stateless requests were served without failures and the
  // runner constructed exactly one shared server instance.
  REQUIRE(failures == 0);
  REQUIRE(factoryCount == 1);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner activates listen subscriptions only after the ack is queued", "[server][streamable_http_runner][subscriptions][race]")
{
  // Regression test for the activation race: a fan-out between registry open
  // and transport stream creation must never be misread as a client
  // disconnect. The runner defers activation to the transport's
  // stream-opened callback (fired under the transport lock after the ack is
  // queued); the subscription must be active once the POST response returns
  // and must survive concurrent app-side fan-out.
  std::shared_ptr<mcp::server::Server> capturedServer;
  std::mutex serverMutex;
  auto factory = [&capturedServer, &serverMutex]() -> std::shared_ptr<mcp::server::Server>
  {
    auto server = createListChangedServer();
    {
      const std::scoped_lock lock(serverMutex);
      capturedServer = server;
    }
    return server;
  };

  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  mcp::server::StreamableHttpServerRunner runner(std::move(factory), std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  constexpr int kIterations = 8;
  for (int iteration = 1; iteration <= kIterations; ++iteration)
  {
    const std::int64_t requestId = iteration;

    // Open the listen stream and race an app-side fan-out against stream
    // creation.
    std::future<mcp_http::ServerResponse> listenFuture = std::async(std::launch::async,
                                                                    [&client, requestId]() -> mcp_http::ServerResponse
                                                                    {
                                                                      mcp_http::ServerRequest listenRequest = makeRequest(mcp_http::ServerRequestMethod::kPost,
                                                                                                                          "/mcp",
                                                                                                                          makeModernListenRequestBodyJson(requestId),
                                                                                                                          std::nullopt,
                                                                                                                          std::nullopt,
                                                                                                                          std::nullopt,
                                                                                                                          std::string_view(mcp::sdk::kProtocolVersion20260728));
                                                                      // The listen response stays open: return after its
                                                                      // headers and acknowledgment.
                                                                      listenRequest.streamResponse = true;
                                                                      return client.execute(listenRequest);
                                                                    });

    // Wait for the server instance, then register a tool concurrently with
    // the in-flight listen POST.
    std::shared_ptr<mcp::server::Server> server;
    for (int attempt = 0; attempt < 200 && !server; ++attempt)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds {5});
      const std::scoped_lock lock(serverMutex);
      server = capturedServer;
    }
    REQUIRE(server != nullptr);

    mcp::server::ToolDefinition toolDef;
    toolDef.name = "race-tool-" + std::to_string(iteration);
    toolDef.description = "races listen stream creation";
    toolDef.inputSchema = mcp::jsonrpc::JsonValue::object();
    toolDef.inputSchema["type"] = "object";
    toolDef.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
    server->registerTool(std::move(toolDef),
                         [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           mcp::server::CallToolResult result;
                           result.content = mcp::jsonrpc::JsonValue::array();
                           return result;
                         });

    // The POST returns once the transport has created the stream and queued
    // the ack — and the stream-opened callback must already have activated
    // the registry entry. A racy pre-creation fan-out must NOT have cancelled
    // it.
    const bool listenReturned = listenFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready;
    if (!listenReturned)
    {
      // Ends the open stream so the blocked read (and the future) returns.
      runner.stop();
    }
    REQUIRE(listenReturned);
    const mcp_http::ServerResponse response = listenFuture.get();
    REQUIRE(response.statusCode == 200);

    const std::shared_ptr<mcp::server::SubscriptionRegistry> registry = server->subscriptionRegistry();
    REQUIRE(registry != nullptr);
    REQUIRE(registry->isActive(requestId));
  }

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner validates Mcp-Param headers against tool schemas", "[server][streamable_http_runner][stateless][headers]")
{
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  mcp::server::StreamableHttpServerRunner runner(createHeaderAnnotatedServer, std::move(options));
  runner.start();

  const std::string baseUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = baseUrl;
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
  arguments["region"] = "us-west1";
  const std::string body = makeModernToolCallBodyJson(1, "echo-region", std::move(arguments));

  mcp_http::ServerRequest missingHeader =
    makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body, std::nullopt, std::nullopt, std::nullopt, std::string_view(mcp::sdk::kProtocolVersion20260728));
  mcp_http::setHeader(missingHeader.headers, mcp_http::kHeaderMcpName, "echo-region");
  const mcp_http::ServerResponse rejected = client.execute(missingHeader);
  REQUIRE(rejected.statusCode == 400);
  const mcp::jsonrpc::Message rejectedMessage = mcp::jsonrpc::parseMessage(rejected.body);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(rejectedMessage));
  REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(rejectedMessage).error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));

  mcp_http::ServerRequest validRequest = std::move(missingHeader);
  mcp_http::setHeader(validRequest.headers, "Mcp-Param-Region", "us-west1");
  const mcp_http::ServerResponse accepted = client.execute(validRequest);
  REQUIRE(accepted.statusCode == 200);
  const mcp::jsonrpc::Message acceptedMessage = mcp::jsonrpc::parseMessage(accepted.body);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(acceptedMessage));

  runner.stop();
}

namespace
{

auto readLiveMessagesUntil(mcp_http::SseStreamSource &live, std::string &bytes, const std::function<bool(const std::vector<mcp::jsonrpc::Message> &)> &predicate)
  -> std::vector<mcp::jsonrpc::Message>
{
  const auto parseComplete = [&bytes]() -> std::vector<mcp::jsonrpc::Message>
  {
    std::vector<mcp::jsonrpc::Message> messages;
    const std::size_t end = bytes.rfind("\n\n");
    if (end == std::string::npos)
    {
      return messages;
    }
    for (const mcp::http::sse::Event &event : mcp::http::sse::parseEvents(bytes.substr(0, end + 2)))
    {
      if (!event.data.empty())
      {
        messages.push_back(mcp::jsonrpc::parseMessage(event.data));
      }
    }
    return messages;
  };

  std::vector<mcp::jsonrpc::Message> messages = parseComplete();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {10};
  while (!predicate(messages) && std::chrono::steady_clock::now() < deadline)
  {
    const std::optional<std::string> chunk = live.read(std::chrono::milliseconds {50});
    if (!chunk.has_value())
    {
      break;
    }
    bytes += *chunk;
    messages = parseComplete();
  }
  return messages;
}

auto extractUpdatedResourceUris(const std::vector<mcp::jsonrpc::Message> &messages) -> std::vector<std::string>
{
  std::vector<std::string> uris;
  for (const auto &message : messages)
  {
    if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
    {
      const auto &notif = std::get<mcp::jsonrpc::Notification>(message);
      if (notif.method == "notifications/resources/updated" && notif.params.has_value() && notif.params->contains("uri"))
      {
        uris.push_back((*notif.params)["uri"].as<std::string>());
      }
    }
  }
  return uris;
}

class GatedSubscriptionSink final : public mcp::server::SubscriptionSink
{
public:
  auto write(const mcp::jsonrpc::Message &message) -> bool override
  {
    bool pauseNow = false;
    {
      const std::scoped_lock lock(mutex_);
      if (pauseOnFirstWrite_ && !firstWriteEntered_)
      {
        firstWriteEntered_ = true;
        pauseNow = true;
      }
      messages_.push_back(message);
    }
    cv_.notify_all();

    if (pauseNow)
    {
      std::unique_lock lock(mutex_);
      cv_.wait_for(lock, std::chrono::seconds {10}, [this]() -> bool { return releaseFirstWrite_; });
    }
    return true;
  }

  auto enableFirstWriteGate() -> void
  {
    const std::scoped_lock lock(mutex_);
    pauseOnFirstWrite_ = true;
  }

  auto waitForFirstWriteEntered() -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds {10}, [this]() -> bool { return firstWriteEntered_; });
  }

  auto releaseFirstWrite() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      releaseFirstWrite_ = true;
    }
    cv_.notify_all();
  }

  [[nodiscard]] auto messages() const -> std::vector<mcp::jsonrpc::Message>
  {
    const std::scoped_lock lock(mutex_);
    return messages_;
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  bool pauseOnFirstWrite_ = false;
  bool firstWriteEntered_ = false;
  bool releaseFirstWrite_ = false;
  std::vector<mcp::jsonrpc::Message> messages_;
};

}  // namespace

TEST_CASE("StreamableHttpServerRunner delivers notifications emitted between ack queuing and activate in order", "[server][streamable_http_runner][subscriptions][F1-P-462]")
{
  // Exercise the exact StreamableHttpServer + Server activation seam with a
  // gated single-thread completionPool so pre-activation notifications arrive
  // while the subscription is still kPending, forcing activateIfIdle() to
  // return false and draining via completionPool in FIFO order after ack.
  auto completionPool = std::make_shared<boost::asio::thread_pool>(1);
  struct PoolGate
  {
    std::promise<void> entered;
    std::promise<void> release;
    std::shared_future<void> releaseFuture = release.get_future().share();
    std::once_flag releaseOnce;
    auto open() -> void
    {
      std::call_once(releaseOnce, [this]() -> void { release.set_value(); });
    }
  };
  const auto poolGate = std::make_shared<PoolGate>();
  struct GateGuard
  {
    std::shared_ptr<PoolGate> gate;
    ~GateGuard() { gate->open(); }
  } gateGuard {poolGate};

  boost::asio::post(*completionPool,
                    [poolGate]() -> void
                    {
                      poolGate->entered.set_value();
                      static_cast<void>(poolGate->releaseFuture.wait_for(std::chrono::seconds {10}));
                    });
  REQUIRE(poolGate->entered.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);

  mcp_http::StreamableHttpServerOptions transportOptions;
  mcp_http::StreamableHttpServer streamableServer(transportOptions);

  mcp::lifecycle::session::ResourcesCapability resourcesCapability;
  resourcesCapability.subscribe = true;
  resourcesCapability.listChanged = true;
  mcp::server::ServerConfiguration config;
  config.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, resourcesCapability, std::nullopt, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(config));

  struct StreamSink final : public mcp::server::SubscriptionSink
  {
    mcp_http::StreamableHttpServer *transport;
    std::string streamId;
    StreamSink(mcp_http::StreamableHttpServer *transportIn, std::string streamIdIn)
      : transport(transportIn)
      , streamId(std::move(streamIdIn))
    {
    }
    auto write(const mcp::jsonrpc::Message &message) -> bool override { return transport->enqueueServerMessageToStream(streamId, message); }
  };

  std::mutex pendingMutex;
  std::optional<mcp::jsonrpc::RequestId> pendingRequestId;
  std::atomic<bool> activateIfIdleReturnedFalse {false};

  streamableServer.setRequestHandler(
    [&server, &streamableServer, &pendingMutex, &pendingRequestId](const mcp::jsonrpc::RequestContext &context,
                                                                   const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      const std::string streamId = *context.streamId;
      std::vector<mcp::jsonrpc::Message> ackOut;
      auto sink = std::make_shared<StreamSink>(&streamableServer, streamId);
      auto completion = [&streamableServer, streamId](const std::optional<mcp::jsonrpc::Response> &finalResponse) -> void
      {
        if (!finalResponse.has_value())
        {
          static_cast<void>(streamableServer.terminateStream(streamId));
        }
      };
      const std::optional<mcp::jsonrpc::Response> err = server->openSubscriptionStream(context, request, std::move(sink), ackOut, std::move(completion));
      if (err.has_value())
      {
        result.response = *err;
        return result;
      }
      {
        const std::scoped_lock lock(pendingMutex);
        pendingRequestId = request.id;
      }
      result.useSse = true;
      result.terminateSseAfterResponse = false;
      result.streamId = streamId;
      result.preResponseMessages = std::move(ackOut);
      return result;
    });

  streamableServer.setStreamOpenedHandler(
    [&server, &completionPool, &pendingMutex, &pendingRequestId, &activateIfIdleReturnedFalse](const std::string &streamId) -> void
    {
      mcp::jsonrpc::RequestId requestId;
      {
        const std::scoped_lock lock(pendingMutex);
        if (!pendingRequestId.has_value())
        {
          return;
        }
        requestId = *pendingRequestId;
      }
      // Emit notifications while the entry is still kPending (after ack is queued,
      // before activateIfIdle transitions it) so activateIfIdle must defer to completionPool.
      static_cast<void>(server->subscriptionRegistry()->notifyResourceUpdated("file:///window-1"));
      static_cast<void>(server->subscriptionRegistry()->notifyResourceUpdated("file:///window-2"));

      if (!server->subscriptionRegistry()->activateIfIdle(requestId, std::string_view(streamId)))
      {
        activateIfIdleReturnedFalse.store(true);
        boost::asio::post(*completionPool,
                          [registry = server->subscriptionRegistry(), requestId, streamId]() -> void
                          { static_cast<void>(registry->activate(requestId, std::string_view(streamId))); });
      }
    });

  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();
  params["_meta"] = std::move(meta);
  params["notifications"] = mcp::jsonrpc::JsonValue::object();
  params["notifications"]["resourceSubscriptions"] = mcp::jsonrpc::JsonValue::array();
  params["notifications"]["resourceSubscriptions"].push_back("file:///window-1");
  params["notifications"]["resourceSubscriptions"].push_back("file:///window-2");
  params["notifications"]["resourceSubscriptions"].push_back("file:///after-3");

  mcp::jsonrpc::Request listen;
  listen.id = std::int64_t {462};
  listen.method = "subscriptions/listen";
  listen.params = std::move(params);

  mcp_http::ServerRequest listenReq = makeRequest(mcp_http::ServerRequestMethod::kPost,
                                                  "/mcp",
                                                  mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {listen}),
                                                  std::nullopt,
                                                  "text/event-stream",
                                                  std::nullopt,
                                                  std::string_view(mcp::sdk::kProtocolVersion20260728));
  mcp_http::setHeader(listenReq.headers, mcp_http::kHeaderMcpMethod, "subscriptions/listen");
  listenReq.streamResponse = true;

  mcp_http::ServerResponse response = streamableServer.handleRequest(listenReq);
  REQUIRE(response.statusCode == 200);
  REQUIRE(response.sse.has_value());
  REQUIRE(response.sse->live != nullptr);
  REQUIRE(activateIfIdleReturnedFalse.load());

  // While completionPool is still gated, window-1 and window-2 are buffered and
  // after-3 emitted now must also queue behind them without overtaking.
  static_cast<void>(server->subscriptionRegistry()->notifyResourceUpdated("file:///after-3"));

  poolGate->open();
  std::promise<void> poolDrained;
  boost::asio::post(*completionPool, [&poolDrained]() -> void { poolDrained.set_value(); });
  REQUIRE(poolDrained.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);

  std::string streamBytes = response.body;
  const auto finalMessages = readLiveMessagesUntil(*response.sse->live,
                                                   streamBytes,
                                                   [](const std::vector<mcp::jsonrpc::Message> &messages) -> bool
                                                   {
                                                     const auto uris = extractUpdatedResourceUris(messages);
                                                     return !uris.empty() && uris.back() == "file:///after-3";
                                                   });
  response.sse->live->close();
  server->stop();
  completionPool->join();

  REQUIRE_FALSE(finalMessages.empty());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Notification>(finalMessages.front()));
  REQUIRE(std::get<mcp::jsonrpc::Notification>(finalMessages.front()).method == "notifications/subscriptions/acknowledged");
  const std::vector<std::string> expected {"file:///window-1", "file:///window-2", "file:///after-3"};
  REQUIRE(extractUpdatedResourceUris(finalMessages) == expected);
}

TEST_CASE("SubscriptionRegistry delivers notifications buffered across pending and activating phases in order", "[server][subscriptions][F1-P-463]")
{
  mcp::server::SubscriptionRegistry registry;
  auto sink = std::make_shared<GatedSubscriptionSink>();
  sink->enableFirstWriteGate();
  std::vector<mcp::jsonrpc::Message> ackOut;

  mcp::server::SubscriptionFilter requested;
  requested.resourceSubscriptions = {"file:///pending-1", "file:///pending-2", "file:///during-activate-3", "file:///after-activate-4"};
  mcp::server::SubscriptionFilter supported;
  supported.resourceSubscriptions = {"marker"};

  const mcp::jsonrpc::RequestId id {std::int64_t {463}};
  REQUIRE_FALSE(registry.open(id, requested, supported, sink, ackOut, {}).has_value());
  REQUIRE(ackOut.size() == 1);

  // Emitted while pending (before activate): buffered, nothing written to sink yet.
  static_cast<void>(registry.notifyResourceUpdated("file:///pending-1"));
  static_cast<void>(registry.notifyResourceUpdated("file:///pending-2"));
  REQUIRE(sink->messages().empty());

  // Activate on another thread; sink pauses on pending-1 while entry is activating.
  std::future<bool> activateFuture = std::async(std::launch::async, [&registry, id]() -> bool { return registry.activate(id); });
  struct SinkReleaseGuard
  {
    std::shared_ptr<GatedSubscriptionSink> sink;
    ~SinkReleaseGuard() { sink->releaseFirstWrite(); }
  } releaseGuard {sink};

  REQUIRE(sink->waitForFirstWriteEntered());

  // Emitted while activating: must NOT overtake pending-2.
  static_cast<void>(registry.notifyResourceUpdated("file:///during-activate-3"));

  sink->releaseFirstWrite();
  REQUIRE(activateFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
  REQUIRE(activateFuture.get());

  // Emitted after activate: delivered after all buffered messages.
  static_cast<void>(registry.notifyResourceUpdated("file:///after-activate-4"));

  const std::vector<std::string> expected {"file:///pending-1", "file:///pending-2", "file:///during-activate-3", "file:///after-activate-4"};
  REQUIRE(extractUpdatedResourceUris(sink->messages()) == expected);
}

TEST_CASE("SubscriptionRegistry discards buffered notifications when cancelled before activate", "[server][subscriptions][F1-N-463]")
{
  mcp::server::SubscriptionRegistry registry;
  auto sink = std::make_shared<GatedSubscriptionSink>();
  std::vector<mcp::jsonrpc::Message> ackOut;

  mcp::server::SubscriptionFilter requested;
  requested.resourceSubscriptions = {"file:///never-delivered"};
  mcp::server::SubscriptionFilter supported;
  supported.resourceSubscriptions = {"marker"};

  const mcp::jsonrpc::RequestId id {std::int64_t {464}};
  REQUIRE_FALSE(registry.open(id, requested, supported, sink, ackOut, {}).has_value());

  static_cast<void>(registry.notifyResourceUpdated("file:///never-delivered"));
  REQUIRE(registry.cancel(id));
  REQUIRE_FALSE(registry.activate(id));
  REQUIRE(sink->messages().empty());
}

TEST_CASE("StreamableHttpServerRunner offloads session Server::stop on DELETE and eviction so other sessions proceed", "[server][streamable_http_runner][TSK-P-781]")
{
  struct WorkerGate
  {
    std::promise<void> entered;
    std::once_flag enteredOnce;
    std::promise<void> release;
    std::shared_future<void> releaseFuture = release.get_future().share();
    std::once_flag releaseOnce;
    std::atomic<bool> exited {false};

    auto markEntered() -> void
    {
      std::call_once(enteredOnce, [this]() -> void { entered.set_value(); });
    }
    auto open() -> void
    {
      std::call_once(releaseOnce, [this]() -> void { release.set_value(); });
    }
  };

  auto makeBlockingTaskCallJson = []() -> std::string
  { return R"({"jsonrpc":"2.0","id":7810,"method":"tools/call","params":{"name":"slow-task","arguments":{},"task":{"ttl":10000}}})"; };

  auto makeRunnerFactory = [](const std::shared_ptr<WorkerGate> &gate)
  {
    return [gate]() -> std::shared_ptr<mcp::server::Server>
    {
      mcp::lifecycle::session::ToolsCapability toolsCapability;
      mcp::lifecycle::session::TasksCapability tasksCapability;
      tasksCapability.toolsCall = true;
      mcp::server::ServerConfiguration config;
      config.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
      auto server = mcp::server::Server::create(std::move(config));

      mcp::server::ToolDefinition def;
      def.name = "slow-task";
      def.description = "Blocks until test releases gate";
      def.inputSchema = mcp::jsonrpc::JsonValue::object();
      def.inputSchema["type"] = "object";
      def.execution = mcp::jsonrpc::JsonValue::object();
      (*def.execution)["taskSupport"] = "optional";

      server->registerTool(std::move(def),
                           [gate](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                           {
                             gate->markEntered();
                             static_cast<void>(gate->releaseFuture.wait_for(std::chrono::seconds {10}));
                             gate->exited.store(true);
                             return mcp::server::CallToolResult::text("done");
                           });
      return server;
    };
  };

  SECTION("DELETE returns promptly and Session 2 succeeds on a 1-worker HTTP runtime while Session 1 task worker is still blocked")
  {
    const auto gate = std::make_shared<WorkerGate>();
    struct GateGuard
    {
      std::shared_ptr<WorkerGate> gate;
      ~GateGuard() { gate->open(); }
    } gateGuard {gate};

    mcp::server::StreamableHttpServerRunnerOptions options;
    options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
    options.transportOptions.http.endpoint.path = "/mcp";
    options.transportOptions.http.requireSessionId = true;
    options.transportOptions.http.workerThreadCount = 1U;

    mcp::server::StreamableHttpServerRunner runner(makeRunnerFactory(gate), std::move(options));
    runner.start();

    mcp_transport::http::HttpClientOptions clientOptions;
    clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
    mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

    // Session 1: initialize + launch blocking legacy task.
    const mcp_http::ServerResponse init1 = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
    REQUIRE(init1.statusCode == 200);
    const std::optional<std::string> session1 = mcp_http::getHeader(init1.headers, mcp_http::kHeaderMcpSessionId);
    REQUIRE(session1.has_value());
    REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *session1)).statusCode == 202);

    // Session 2: initialize before deleting Session 1.
    const mcp_http::ServerResponse init2 = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
    REQUIRE(init2.statusCode == 200);
    const std::optional<std::string> session2 = mcp_http::getHeader(init2.headers, mcp_http::kHeaderMcpSessionId);
    REQUIRE(session2.has_value());
    REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *session2)).statusCode == 202);

    const mcp_http::ServerResponse taskResp = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeBlockingTaskCallJson(), *session1));
    REQUIRE(taskResp.statusCode == 200);
    REQUIRE(gate->entered.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);

    // DELETE Session 1 while its worker is STILL blocked behind gate.
    std::future<mcp_http::ServerResponse> deleteFuture =
      std::async(std::launch::async,
                 [&client, session1 = *session1]() -> mcp_http::ServerResponse
                 { return client.execute(makeRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, session1)); });
    struct DeleteGuard
    {
      std::shared_ptr<WorkerGate> gate;
      std::future<mcp_http::ServerResponse> &deleteFuture;
      ~DeleteGuard()
      {
        gate->open();
        if (deleteFuture.valid())
        {
          static_cast<void>(deleteFuture.wait_for(std::chrono::seconds {5}));
        }
      }
    } deleteGuard {gate, deleteFuture};

    REQUIRE(deleteFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
    REQUIRE(deleteFuture.get().statusCode == 204);
    REQUIRE_FALSE(gate->exited.load());

    // Session 2 must still be served immediately on the single HTTP worker thread.
    const mcp_http::ServerResponse listResp =
      client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", R"({"jsonrpc":"2.0","id":7811,"method":"tools/list","params":{}})", *session2));
    REQUIRE(listResp.statusCode == 200);
    REQUIRE_FALSE(gate->exited.load());

    gate->open();
    runner.stop();
    REQUIRE(gate->exited.load());
  }

  SECTION("LRU eviction returns promptly on a 1-worker HTTP runtime while evicted session task worker is still blocked")
  {
    const auto gate = std::make_shared<WorkerGate>();
    struct GateGuard
    {
      std::shared_ptr<WorkerGate> gate;
      ~GateGuard() { gate->open(); }
    } gateGuard {gate};

    mcp::server::StreamableHttpServerRunnerOptions options;
    options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
    options.transportOptions.http.endpoint.path = "/mcp";
    options.transportOptions.http.requireSessionId = true;
    options.transportOptions.http.workerThreadCount = 1U;
    options.maxSessionCount = 1;

    mcp::server::StreamableHttpServerRunner runner(makeRunnerFactory(gate), std::move(options));
    runner.start();

    mcp_transport::http::HttpClientOptions clientOptions;
    clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
    mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

    const mcp_http::ServerResponse init1 = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
    REQUIRE(init1.statusCode == 200);
    const std::optional<std::string> session1 = mcp_http::getHeader(init1.headers, mcp_http::kHeaderMcpSessionId);
    REQUIRE(session1.has_value());
    REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *session1)).statusCode == 202);

    const mcp_http::ServerResponse taskResp = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeBlockingTaskCallJson(), *session1));
    REQUIRE(taskResp.statusCode == 200);
    REQUIRE(gate->entered.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);

    // Creating Session 2 triggers LRU eviction of Session 1; must NOT block on Session 1's worker.
    std::future<mcp_http::ServerResponse> init2Future =
      std::async(std::launch::async,
                 [&client]() -> mcp_http::ServerResponse { return client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson())); });
    struct EvictGuard
    {
      std::shared_ptr<WorkerGate> gate;
      std::future<mcp_http::ServerResponse> &init2Future;
      ~EvictGuard()
      {
        gate->open();
        if (init2Future.valid())
        {
          static_cast<void>(init2Future.wait_for(std::chrono::seconds {5}));
        }
      }
    } evictGuard {gate, init2Future};

    REQUIRE(init2Future.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
    REQUIRE(init2Future.get().statusCode == 200);
    REQUIRE_FALSE(gate->exited.load());

    gate->open();
    runner.stop();
    REQUIRE(gate->exited.load());
  }
}

TEST_CASE("StreamableHttpServer closes SSE stream with error when pending subscription overflows before stream open", "[server][streamable_http_runner][subscriptions][F1-N-785]")
{
  auto completionPool = std::make_shared<boost::asio::thread_pool>(1);

  mcp_http::StreamableHttpServerOptions transportOptions;
  mcp_http::StreamableHttpServer streamableServer(transportOptions);

  mcp::lifecycle::session::ToolsCapability toolsCapability;
  toolsCapability.listChanged = true;
  mcp::server::ServerConfiguration config;
  config.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(config));
  struct StreamSink final : public mcp::server::SubscriptionSink
  {
    mcp_http::StreamableHttpServer *transport;
    std::string streamId;
    StreamSink(mcp_http::StreamableHttpServer *transportIn, std::string streamIdIn)
      : transport(transportIn)
      , streamId(std::move(streamIdIn))
    {
    }
    auto write(const mcp::jsonrpc::Message &message) -> bool override { return transport->enqueueServerMessageToStream(streamId, message); }
  };

  std::mutex pendingMutex;
  std::optional<mcp::jsonrpc::RequestId> pendingRequestId;
  std::atomic<bool> activateIfIdleReturnedFalse {false};

  streamableServer.setRequestHandler(
    [&server, &streamableServer, &pendingMutex, &pendingRequestId](const mcp::jsonrpc::RequestContext &context,
                                                                   const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      const std::string streamId = *context.streamId;
      std::vector<mcp::jsonrpc::Message> ackOut;
      auto sink = std::make_shared<StreamSink>(&streamableServer, streamId);
      auto completion = [&streamableServer, streamId](const std::optional<mcp::jsonrpc::Response> &finalResponse) -> void
      {
        if (!finalResponse.has_value())
        {
          static_cast<void>(streamableServer.terminateStream(streamId));
        }
      };
      const std::optional<mcp::jsonrpc::Response> err = server->openSubscriptionStream(context, request, std::move(sink), ackOut, std::move(completion));
      if (err.has_value())
      {
        result.response = *err;
        return result;
      }
      {
        const std::scoped_lock lock(pendingMutex);
        pendingRequestId = request.id;
      }
      // Overflow the pending subscription BEFORE createStream / onStreamOpened.
      for (std::size_t i = 0; i < 4097; ++i)
      {
        static_cast<void>(server->subscriptionRegistry()->notifyToolsListChanged());
      }
      result.useSse = true;
      result.terminateSseAfterResponse = false;
      result.streamId = streamId;
      result.preResponseMessages = std::move(ackOut);
      return result;
    });

  streamableServer.setStreamOpenedHandler(
    [&server, &streamableServer, &completionPool, &pendingMutex, &pendingRequestId, &activateIfIdleReturnedFalse](const std::string &streamId) -> void
    {
      mcp::jsonrpc::RequestId requestId;
      {
        const std::scoped_lock lock(pendingMutex);
        if (!pendingRequestId.has_value())
        {
          return;
        }
        requestId = *pendingRequestId;
      }
      if (!server->subscriptionRegistry()->activateIfIdle(requestId, std::string_view(streamId)))
      {
        activateIfIdleReturnedFalse.store(true);
        boost::asio::post(*completionPool,
                          [registry = server->subscriptionRegistry(), &streamableServer, requestId, streamId]() -> void
                          {
                            if (!registry->activate(requestId, std::string_view(streamId)))
                            {
                              static_cast<void>(streamableServer.terminateStream(streamId));
                            }
                          });
      }
    });

  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();
  params["_meta"] = std::move(meta);
  params["notifications"] = mcp::jsonrpc::JsonValue::object();
  params["notifications"]["toolsListChanged"] = true;

  mcp::jsonrpc::Request listen;
  listen.id = std::int64_t {785};
  listen.method = "subscriptions/listen";
  listen.params = std::move(params);

  mcp_http::ServerRequest listenReq = makeRequest(mcp_http::ServerRequestMethod::kPost,
                                                  "/mcp",
                                                  mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {listen}),
                                                  std::nullopt,
                                                  "text/event-stream",
                                                  std::nullopt,
                                                  std::string_view(mcp::sdk::kProtocolVersion20260728));
  mcp_http::setHeader(listenReq.headers, mcp_http::kHeaderMcpMethod, "subscriptions/listen");
  listenReq.streamResponse = true;

  mcp_http::ServerResponse response = streamableServer.handleRequest(listenReq);
  REQUIRE(response.statusCode == 200);
  REQUIRE(response.sse.has_value());
  REQUIRE(response.sse->live != nullptr);

  std::promise<void> poolDrained;
  boost::asio::post(*completionPool, [&poolDrained]() -> void { poolDrained.set_value(); });
  REQUIRE(poolDrained.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);

  REQUIRE(activateIfIdleReturnedFalse.load());
  REQUIRE(server->subscriptionRegistry()->activeCount() == 0);
  REQUIRE(streamableServer.streamCount() == 0);

  // Drain the live SSE stream until EOF; it must carry an ErrorResponse and close.
  std::string streamBytes = response.body;
  bool reachedEof = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {5};
  while (std::chrono::steady_clock::now() < deadline)
  {
    const std::optional<std::string> chunk = response.sse->live->read(std::chrono::milliseconds {50});
    if (!chunk.has_value())
    {
      reachedEof = true;
      break;
    }
    streamBytes += *chunk;
  }
  response.sse->live->close();
  server->stop();
  completionPool->join();
  REQUIRE(reachedEof);
  const auto events = mcp::http::sse::parseEvents(streamBytes);
  bool sawErrorResponse = false;
  for (const auto &event : events)
  {
    if (event.data.empty())
    {
      continue;
    }
    const auto msg = mcp::jsonrpc::parseMessage(event.data);
    if (std::holds_alternative<mcp::jsonrpc::ErrorResponse>(msg) && std::get<mcp::jsonrpc::ErrorResponse>(msg).id == mcp::jsonrpc::RequestId {std::int64_t {785}})
    {
      sawErrorResponse = true;
    }
  }
  REQUIRE(sawErrorResponse);
}

TEST_CASE("StreamableHttpServerRunner leaves no pending transport state when offloaded session stop emits task cancellation notifications",
          "[server][streamable_http_runner][tasks][TSK-N-921]")
{
  struct CancelTrackingTaskStore final : public mcp::util::TaskStore
  {
    CancelTrackingTaskStore(std::shared_ptr<mcp::util::InMemoryTaskStore> innerIn, std::shared_ptr<std::promise<void>> cancelCalledIn)
      : inner(std::move(innerIn))
      , cancelCalled(std::move(cancelCalledIn))
    {
    }

    auto createTask(mcp::util::TaskCreateOptions options) -> mcp::util::TaskRecordResult override { return inner->createTask(std::move(options)); }
    auto getTask(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override { return inner->getTask(taskId, authContext); }
    auto listTasks(const std::optional<std::string> &authContext) -> std::vector<mcp::util::Task> override { return inner->listTasks(authContext); }
    auto updateTaskStatus(std::string_view taskId, mcp::util::TaskStatus status, std::optional<std::string> statusMessage, const std::optional<std::string> &authContext)
      -> mcp::util::TaskRecordResult override
    {
      return inner->updateTaskStatus(taskId, status, std::move(statusMessage), authContext);
    }
    auto setTaskResult(std::string_view taskId,
                       mcp::util::TaskStatus terminalStatus,
                       std::optional<std::string> statusMessage,
                       mcp::jsonrpc::JsonValue result,
                       const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      return inner->setTaskResult(taskId, terminalStatus, std::move(statusMessage), std::move(result), authContext);
    }
    auto setTaskError(std::string_view taskId,
                      mcp::util::TaskStatus terminalStatus,
                      std::optional<std::string> statusMessage,
                      mcp::JsonRpcError error,
                      const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      return inner->setTaskError(taskId, terminalStatus, std::move(statusMessage), std::move(error), authContext);
    }
    auto cancelTask(std::string_view taskId, std::optional<std::string> statusMessage, mcp::JsonRpcError cancellationError, const std::optional<std::string> &authContext)
      -> mcp::util::TaskRecordResult override
    {
      mcp::util::TaskRecordResult result = inner->cancelTask(taskId, std::move(statusMessage), std::move(cancellationError), authContext);
      std::call_once(cancelOnce, [this]() -> void { cancelCalled->set_value(); });
      return result;
    }
    auto waitForTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskTerminalResult override
    {
      return inner->waitForTaskTerminal(taskId, authContext);
    }

    std::shared_ptr<mcp::util::InMemoryTaskStore> inner;
    std::shared_ptr<std::promise<void>> cancelCalled;
    std::once_flag cancelOnce;
  };

  struct WorkerGate
  {
    std::promise<void> entered;
    std::once_flag enteredOnce;
    std::promise<void> release;
    std::shared_future<void> releaseFuture = release.get_future().share();
    std::once_flag releaseOnce;
    std::atomic<bool> exited {false};

    auto markEntered() -> void
    {
      std::call_once(enteredOnce, [this]() -> void { entered.set_value(); });
    }
    auto open() -> void
    {
      std::call_once(releaseOnce, [this]() -> void { release.set_value(); });
    }
  };

  struct ExitSignal
  {
    std::promise<void> destroyed;
    ~ExitSignal() { destroyed.set_value(); }
  };

  auto makeBlockingTaskCallJson = []() -> std::string
  { return R"({"jsonrpc":"2.0","id":9210,"method":"tools/call","params":{"name":"slow-notify-task","arguments":{},"task":{"ttl":10000}}})"; };

  auto makeRunnerFactory = [](const std::shared_ptr<WorkerGate> &gate, const std::shared_ptr<CancelTrackingTaskStore> &trackedStore, std::shared_ptr<ExitSignal> server1ExitSignal)
  {
    const auto createdCount = std::make_shared<std::atomic<int>>(0);
    return [gate, trackedStore, server1ExitSignal = std::move(server1ExitSignal), createdCount]() mutable -> std::shared_ptr<mcp::server::Server>
    {
      const bool isFirstServer = createdCount->fetch_add(1) == 0;
      mcp::lifecycle::session::ToolsCapability toolsCapability;
      mcp::lifecycle::session::TasksCapability tasksCapability;
      tasksCapability.toolsCall = true;
      tasksCapability.cancel = true;
      mcp::server::ServerConfiguration config;
      config.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
      config.emitTaskStatusNotifications = true;
      if (isFirstServer)
      {
        config.taskStore = trackedStore;
      }
      auto server = mcp::server::Server::create(std::move(config));

      mcp::server::ToolDefinition def;
      def.name = "slow-notify-task";
      def.description = "Blocks until test releases gate";
      def.inputSchema = mcp::jsonrpc::JsonValue::object();
      def.inputSchema["type"] = "object";
      def.execution = mcp::jsonrpc::JsonValue::object();
      (*def.execution)["taskSupport"] = "optional";

      std::shared_ptr<ExitSignal> handlerExitSignal = isFirstServer ? std::move(server1ExitSignal) : nullptr;
      server->registerTool(std::move(def),
                           [gate, handlerExitSignal = std::move(handlerExitSignal)](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                           {
                             gate->markEntered();
                             static_cast<void>(gate->releaseFuture.wait_for(std::chrono::seconds {10}));
                             gate->exited.store(true);
                             return mcp::server::CallToolResult::text("done");
                           });
      return server;
    };
  };

  SECTION("DELETE session offloaded stop leaves transport pending queue empty and fresh session starts clean")
  {
    const auto gate = std::make_shared<WorkerGate>();
    const auto cancelCalled = std::make_shared<std::promise<void>>();
    auto cancelFuture = cancelCalled->get_future();
    const auto trackedStore = std::make_shared<CancelTrackingTaskStore>(std::make_shared<mcp::util::InMemoryTaskStore>(), cancelCalled);
    auto server1ExitSignal = std::make_shared<ExitSignal>();
    auto server1DestroyedFuture = server1ExitSignal->destroyed.get_future();

    mcp::server::StreamableHttpServerRunnerOptions options;
    options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
    options.transportOptions.http.endpoint.path = "/mcp";
    options.transportOptions.http.requireSessionId = true;
    options.transportOptions.allowDeleteSession = true;
    options.transportOptions.http.workerThreadCount = 1U;

    mcp::server::StreamableHttpServerRunner runner(makeRunnerFactory(gate, trackedStore, std::move(server1ExitSignal)), std::move(options));
    struct GateGuard
    {
      std::shared_ptr<WorkerGate> gate;
      ~GateGuard() { gate->open(); }
    } gateGuard {gate};
    runner.start();

    mcp_transport::http::HttpClientOptions clientOptions;
    clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
    mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

    const mcp_http::ServerResponse init1 = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
    REQUIRE(init1.statusCode == 200);
    const std::optional<std::string> session1 = mcp_http::getHeader(init1.headers, mcp_http::kHeaderMcpSessionId);
    REQUIRE(session1.has_value());
    REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *session1)).statusCode == 202);

    const mcp_http::ServerResponse taskResp = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeBlockingTaskCallJson(), *session1));
    REQUIRE(taskResp.statusCode == 200);
    REQUIRE(gate->entered.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);

    const mcp_http::ServerResponse delResp = client.execute(makeRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, *session1));
    REQUIRE(delResp.statusCode == 204);
    REQUIRE_FALSE(gate->exited.load());

    REQUIRE(cancelFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
    gate->open();
    REQUIRE(server1DestroyedFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);

    REQUIRE(runner.pendingSessionCount() == 0);
    REQUIRE(runner.streamCount() == 0);

    // A brand-new session starts with an empty outbound queue (priming event only).
    const mcp_http::ServerResponse init2 = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
    REQUIRE(init2.statusCode == 200);
    const std::optional<std::string> session2 = mcp_http::getHeader(init2.headers, mcp_http::kHeaderMcpSessionId);
    REQUIRE(session2.has_value());
    REQUIRE(*session2 != *session1);
    REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *session2)).statusCode == 202);
    const mcp_http::ServerResponse sse2 = client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, *session2, "text/event-stream"));
    REQUIRE(sse2.statusCode == 200);
    const auto events = mcp::http::sse::parseEvents(sse2.body);
    REQUIRE(events.size() == 1);
    REQUIRE(events.front().data.empty());
    REQUIRE(runner.pendingSessionCount() == 0);

    runner.stop();
  }

  SECTION("LRU eviction offloaded stop leaves transport pending queue empty and replacement session starts clean")
  {
    const auto gate = std::make_shared<WorkerGate>();
    const auto cancelCalled = std::make_shared<std::promise<void>>();
    auto cancelFuture = cancelCalled->get_future();
    const auto trackedStore = std::make_shared<CancelTrackingTaskStore>(std::make_shared<mcp::util::InMemoryTaskStore>(), cancelCalled);
    auto server1ExitSignal = std::make_shared<ExitSignal>();
    auto server1DestroyedFuture = server1ExitSignal->destroyed.get_future();

    mcp::server::StreamableHttpServerRunnerOptions options;
    options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
    options.transportOptions.http.endpoint.path = "/mcp";
    options.transportOptions.http.requireSessionId = true;
    options.transportOptions.http.workerThreadCount = 1U;
    options.maxSessionCount = 1;

    mcp::server::StreamableHttpServerRunner runner(makeRunnerFactory(gate, trackedStore, std::move(server1ExitSignal)), std::move(options));
    struct GateGuard
    {
      std::shared_ptr<WorkerGate> gate;
      ~GateGuard() { gate->open(); }
    } gateGuard {gate};
    runner.start();

    mcp_transport::http::HttpClientOptions clientOptions;
    clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
    mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

    const mcp_http::ServerResponse init1 = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
    REQUIRE(init1.statusCode == 200);
    const std::optional<std::string> session1 = mcp_http::getHeader(init1.headers, mcp_http::kHeaderMcpSessionId);
    REQUIRE(session1.has_value());
    REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *session1)).statusCode == 202);

    const mcp_http::ServerResponse taskResp = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeBlockingTaskCallJson(), *session1));
    REQUIRE(taskResp.statusCode == 200);
    REQUIRE(gate->entered.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);

    // Creating Session 2 LRU-evicts Session 1 and offloads its stop.
    const mcp_http::ServerResponse init2 = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
    REQUIRE(init2.statusCode == 200);
    const std::optional<std::string> session2 = mcp_http::getHeader(init2.headers, mcp_http::kHeaderMcpSessionId);
    REQUIRE(session2.has_value());
    REQUIRE(*session2 != *session1);
    REQUIRE_FALSE(gate->exited.load());

    REQUIRE(cancelFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
    gate->open();
    REQUIRE(server1DestroyedFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);

    REQUIRE(runner.pendingSessionCount() == 0);

    REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *session2)).statusCode == 202);
    const mcp_http::ServerResponse sse2 = client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, *session2, "text/event-stream"));
    REQUIRE(sse2.statusCode == 200);
    const auto events = mcp::http::sse::parseEvents(sse2.body);
    REQUIRE(events.size() == 1);
    REQUIRE(events.front().data.empty());
    REQUIRE(runner.pendingSessionCount() == 0);

    runner.stop();
  }
}

namespace
{

constexpr std::string_view kGoodToken = "good-token";

/// Accepts kGoodToken only.
class SingleTokenVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest &request) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    mcp::auth::OAuthTokenVerificationResult result;
    if (request.bearerToken == kGoodToken)
    {
      result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
      result.audienceBound = true;
      result.authorizationContext.taskIsolationKey = "user-1";
    }

    return result;
  }
};

auto withBearer(mcp_http::ServerRequest request, std::string_view token) -> mcp_http::ServerRequest
{
  mcp_http::setHeader(request.headers, mcp_http::kHeaderAuthorization, "Bearer " + std::string(token));
  return request;
}

auto makePingJson() -> std::string
{
  return R"({"jsonrpc":"2.0","id":7,"method":"ping"})";
}

}  // namespace

TEST_CASE("StreamableHttpServerRunner keeps a session whose DELETE was refused for its token", "[server][streamable_http_runner][authorization]")
{
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;
  mcp::auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = std::make_shared<SingleTokenVerifier>();
  authorization.protectedResourceMetadata.resource = "https://mcp.example.com/mcp";
  authorization.protectedResourceMetadata.authorizationServers = {"https://auth.example.com"};
  options.transportOptions.http.authorization = std::move(authorization);

  mcp::server::StreamableHttpServerRunner runner(createMinimalServer, std::move(options));
  runner.start();

  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  const mcp_http::ServerResponse initResponse = client.execute(withBearer(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()), kGoodToken));
  REQUIRE(initResponse.statusCode == 200);
  const std::optional<std::string> sessionId = mcp_http::getHeader(initResponse.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionId.has_value());
  REQUIRE(client.execute(withBearer(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionId), kGoodToken)).statusCode == 202);

  // Knowing the session id is not enough to end the session.
  REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, *sessionId)).statusCode == 401);
  REQUIRE(client.execute(withBearer(makeRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, *sessionId), "other-token")).statusCode == 401);
  REQUIRE(client.execute(withBearer(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makePingJson(), *sessionId), kGoodToken)).statusCode == 200);

  // An accepted DELETE still ends it.
  REQUIRE(client.execute(withBearer(makeRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, *sessionId), kGoodToken)).statusCode == 204);
  REQUIRE(client.execute(withBearer(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makePingJson(), *sessionId), kGoodToken)).statusCode == 404);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner keeps a session after a DELETE the transport does not allow", "[server][streamable_http_runner]")
{
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;
  options.transportOptions.allowDeleteSession = false;

  mcp::server::StreamableHttpServerRunner runner(createMinimalServer, std::move(options));
  runner.start();

  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  const mcp_http::ServerResponse initResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
  REQUIRE(initResponse.statusCode == 200);
  const std::optional<std::string> sessionId = mcp_http::getHeader(initResponse.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionId.has_value());
  REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionId)).statusCode == 202);

  REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, *sessionId)).statusCode == 405);
  REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makePingJson(), *sessionId)).statusCode == 200);

  runner.stop();
}

TEST_CASE("StreamableHttpServerRunner keeps a session named by a request to an unknown path", "[server][streamable_http_runner]")
{
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;

  mcp::server::StreamableHttpServerRunner runner(createMinimalServer, std::move(options));
  runner.start();

  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  const mcp_http::ServerResponse initResponse = client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializeRequestJson()));
  REQUIRE(initResponse.statusCode == 200);
  const std::optional<std::string> sessionId = mcp_http::getHeader(initResponse.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionId.has_value());
  REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeInitializedNotificationJson(), *sessionId)).statusCode == 202);

  // The 404 is about the path, not about the session.
  REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, "/elsewhere", std::nullopt, *sessionId)).statusCode == 404);
  REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makePingJson(), *sessionId)).statusCode == 200);

  // A 404 for a session the transport no longer holds is unchanged: the session stays gone.
  REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, *sessionId)).statusCode == 204);
  REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makePingJson(), *sessionId)).statusCode == 404);

  runner.stop();
}
