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
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/http/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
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
  // Create runner with moderate idle timeout
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;
  options.idleSessionTimeout = std::chrono::milliseconds(1500);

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

  // Wiggle activity below timeout threshold (every 500ms < 1500ms TTL)
  for (int i = 0; i < 3; ++i)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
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
