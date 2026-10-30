#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server.hpp>
#include <mcp/server/all.hpp>

namespace
{

static constexpr std::string_view kModernVersion = mcp::sdk::kProtocolVersion20260728;
static constexpr std::string_view kLegacyLatest = mcp::sdk::kProtocolVersion20251125;

static auto makeReadyResponseFuture(mcp::jsonrpc::Response response) -> std::future<mcp::jsonrpc::Response>
{
  std::promise<mcp::jsonrpc::Response> promise;
  promise.set_value(std::move(response));
  return promise.get_future();
}

static auto makeModernRequest(std::string method, std::int64_t requestId, std::optional<std::string> logLevel = std::nullopt) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = requestId;
  request.method = std::move(method);
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"]["io.modelcontextprotocol/protocolVersion"] = std::string(kModernVersion);
  (*request.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"]["io.modelcontextprotocol/clientInfo"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"]["io.modelcontextprotocol/clientInfo"]["name"] = "modern-test-client";
  (*request.params)["_meta"]["io.modelcontextprotocol/clientInfo"]["version"] = "1.0.0";
  if (logLevel.has_value())
  {
    (*request.params)["_meta"]["io.modelcontextprotocol/logLevel"] = *logLevel;
  }
  return request;
}

static auto makeLegacyInitializeRequest(std::int64_t requestId = 1) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = requestId;
  request.method = "initialize";
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["protocolVersion"] = std::string(kLegacyLatest);
  (*request.params)["capabilities"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["clientInfo"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["clientInfo"]["name"] = "modern-test-legacy-client";
  (*request.params)["clientInfo"]["version"] = "1.0.0";
  return request;
}

static auto dispatchRequest(mcp::server::Server &server, const mcp::jsonrpc::Request &request) -> mcp::jsonrpc::Response
{
  return server.handleRequest(mcp::jsonrpc::RequestContext {}, request).get();
}

static auto assertErrorCode(const mcp::jsonrpc::Response &response, mcp::JsonRpcErrorCode expectedCode) -> void
{
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response));
  const auto &errorResponse = std::get<mcp::jsonrpc::ErrorResponse>(response);
  REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(expectedCode));
}

static auto asSuccess(const mcp::jsonrpc::Response &response) -> const mcp::jsonrpc::SuccessResponse &
{
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  return std::get<mcp::jsonrpc::SuccessResponse>(response);
}

static auto completeLegacyInitialization(mcp::server::Server &server) -> void
{
  const mcp::jsonrpc::Response initializeResponse = dispatchRequest(server, makeLegacyInitializeRequest());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initializeResponse));

  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server.handleNotification(mcp::jsonrpc::RequestContext {}, initialized);
}

static auto makeDefaultConfiguration() -> mcp::server::ServerConfiguration
{
  mcp::server::ServerConfiguration configuration;
  configuration.serverInfo = mcp::lifecycle::session::Implementation {"modern-test-server", "1.0.0"};
  configuration.instructions = "Test server instructions.";
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities {
    mcp::lifecycle::session::LoggingCapability {},
    mcp::lifecycle::session::CompletionsCapability {},
    mcp::lifecycle::session::PromptsCapability {},
    mcp::lifecycle::session::ResourcesCapability {},
    mcp::lifecycle::session::ToolsCapability {},
    std::nullopt,
    std::nullopt,
  };
  return configuration;
}

static auto makeToolDefinition(std::string name) -> mcp::server::ToolDefinition
{
  mcp::server::ToolDefinition definition;
  definition.name = std::move(name);
  definition.description = "test tool";
  definition.inputSchema = mcp::jsonrpc::JsonValue::object();
  definition.inputSchema["type"] = "object";
  definition.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  definition.inputSchema["properties"]["value"] = mcp::jsonrpc::JsonValue::object();
  definition.inputSchema["properties"]["value"]["type"] = "string";
  return definition;
}

}  // namespace

TEST_CASE("server/discover is registered and schema-correct", "[server][modern][discover]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());
  server->registerTool(makeToolDefinition("echo"), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return {}; });

  const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernRequest("server/discover", 1));
  const mcp::jsonrpc::SuccessResponse &success = asSuccess(response);

  REQUIRE(success.result.is_object());
  REQUIRE(success.result["resultType"] == "complete");
  REQUIRE(success.result.contains("supportedVersions"));
  REQUIRE(success.result["supportedVersions"].is_array());
  REQUIRE(success.result["supportedVersions"].size() == mcp::sdk::kSupportedProtocolVersions.size());
  REQUIRE(success.result["supportedVersions"][0] == std::string(kModernVersion));
  REQUIRE(success.result.contains("capabilities"));
  REQUIRE(success.result["capabilities"].is_object());
  REQUIRE(success.result["capabilities"].contains("tools"));
  REQUIRE(success.result["capabilities"].contains("logging"));
  REQUIRE(success.result["instructions"] == "Test server instructions.");
  REQUIRE(success.result["ttlMs"] == std::int64_t {3600000});
  REQUIRE(success.result["cacheScope"] == "public");
  REQUIRE(success.result.contains("_meta"));
  REQUIRE(success.result["_meta"]["io.modelcontextprotocol/serverInfo"]["name"] == "modern-test-server");
  REQUIRE(success.result["_meta"]["io.modelcontextprotocol/serverInfo"]["version"] == "1.0.0");
}

TEST_CASE("server/discover works without any initialize handshake", "[server][modern][discover]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());
  const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernRequest("server/discover", 1));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
}

TEST_CASE("server/discover serializes tasks under extensions", "[server][modern][discover]")
{
  mcp::server::ServerConfiguration configuration = makeDefaultConfiguration();
  mcp::lifecycle::session::TasksCapability tasks;
  tasks.list = true;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities {
    std::nullopt,
    std::nullopt,
    std::nullopt,
    std::nullopt,
    std::nullopt,
    tasks,
    std::nullopt,
  };

  auto server = mcp::server::Server::create(std::move(configuration));
  const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernRequest("server/discover", 1));
  const mcp::jsonrpc::SuccessResponse &success = asSuccess(response);
  REQUIRE(success.result["capabilities"].contains("extensions"));
  REQUIRE(success.result["capabilities"]["extensions"].contains("io.modelcontextprotocol/tasks"));
  REQUIRE_FALSE(success.result["capabilities"].contains("tasks"));
}

TEST_CASE("modern requests need no initialize and are decorated once", "[server][modern][decoration]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());
  server->registerTool(makeToolDefinition("echo"), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return {}; });

  // Pre-initialize: the stateless path must serve tools/list directly.
  const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernRequest("tools/list", 1));
  const mcp::jsonrpc::SuccessResponse &success = asSuccess(response);
  REQUIRE(success.result["resultType"] == "complete");
  REQUIRE(success.result.contains("tools"));
  REQUIRE(success.result["_meta"]["io.modelcontextprotocol/serverInfo"]["name"] == "modern-test-server");
}

TEST_CASE("custom handlers are decorated for modern peers", "[server][modern][decoration]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());
  server->registerRequestHandler("custom/echo",
                                 [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                 {
                                   mcp::jsonrpc::SuccessResponse response;
                                   response.id = request.id;
                                   response.result = mcp::jsonrpc::JsonValue::object();
                                   response.result["value"] = std::int64_t {42};
                                   return makeReadyResponseFuture(std::move(response));
                                 });

  const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernRequest("custom/echo", 7));
  const mcp::jsonrpc::SuccessResponse &success = asSuccess(response);
  REQUIRE(success.result["value"] == std::int64_t {42});
  REQUIRE(success.result["resultType"] == "complete");
  REQUIRE(success.result["_meta"]["io.modelcontextprotocol/serverInfo"]["name"] == "modern-test-server");
}

TEST_CASE("handler-set resultType is preserved and existing _meta survives", "[server][modern][decoration]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());
  server->registerRequestHandler("custom/input_required",
                                 [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                 {
                                   mcp::jsonrpc::SuccessResponse response;
                                   response.id = request.id;
                                   response.result = mcp::jsonrpc::JsonValue::object();
                                   response.result["resultType"] = "input_required";
                                   response.result["inputRequests"] = mcp::jsonrpc::JsonValue::object();
                                   response.result["_meta"] = mcp::jsonrpc::JsonValue::object();
                                   response.result["_meta"]["vendor/key"] = "keep-me";
                                   return makeReadyResponseFuture(std::move(response));
                                 });

  const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernRequest("custom/input_required", 8));
  const mcp::jsonrpc::SuccessResponse &success = asSuccess(response);
  REQUIRE(success.result["resultType"] == "input_required");
  REQUIRE(success.result["_meta"]["vendor/key"] == "keep-me");
  REQUIRE(success.result["_meta"]["io.modelcontextprotocol/serverInfo"]["name"] == "modern-test-server");
}

TEST_CASE("legacy success results are not decorated", "[server][legacy][decoration]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());
  server->registerTool(makeToolDefinition("echo"), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return {}; });
  completeLegacyInitialization(*server);

  mcp::jsonrpc::Request request;
  request.id = std::int64_t {2};
  request.method = "tools/list";
  request.params = mcp::jsonrpc::JsonValue::object();

  const mcp::jsonrpc::Response response = dispatchRequest(*server, request);
  const mcp::jsonrpc::SuccessResponse &success = asSuccess(response);
  REQUIRE(success.result.contains("tools"));
  REQUIRE_FALSE(success.result.contains("resultType"));
  REQUIRE_FALSE(success.result.contains("_meta"));
}

TEST_CASE("legacy lifecycle gates are preserved", "[server][legacy][gates]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());

  mcp::jsonrpc::Request request;
  request.id = std::int64_t {2};
  request.method = "tools/list";
  request.params = mcp::jsonrpc::JsonValue::object();

  // Pre-initialize legacy request: rejected by the legacy state machine.
  const mcp::jsonrpc::Response response = dispatchRequest(*server, request);
  assertErrorCode(response, mcp::JsonRpcErrorCode::kInvalidRequest);

  // Legacy ping after initialization still succeeds (removal is modern-only).
  completeLegacyInitialization(*server);
  mcp::jsonrpc::Request ping;
  ping.id = std::int64_t {3};
  ping.method = "ping";
  ping.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response pingResponse = dispatchRequest(*server, ping);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(pingResponse));
  REQUIRE_FALSE(asSuccess(pingResponse).result.contains("resultType"));
}

TEST_CASE("removed methods return method-not-found only for modern peers", "[server][modern][gates]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());

  for (const std::string &method : {"ping", "logging/setLevel", "resources/subscribe", "resources/unsubscribe", "initialize", "tasks/list", "tasks/result"})
  {
    const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernRequest(method, 10));
    assertErrorCode(response, mcp::JsonRpcErrorCode::kMethodNotFound);
  }
}

TEST_CASE("unsupported protocol version returns -32022 with supported and requested", "[server][modern][version]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());

  mcp::jsonrpc::Request request = makeModernRequest("server/discover", 1);
  (*request.params)["_meta"]["io.modelcontextprotocol/protocolVersion"] = "2027-01-01";

  const mcp::jsonrpc::Response response = dispatchRequest(*server, request);
  assertErrorCode(response, mcp::JsonRpcErrorCode::kUnsupportedProtocolVersion);
  const auto &error = std::get<mcp::jsonrpc::ErrorResponse>(response);
  REQUIRE(error.error.data.has_value());
  REQUIRE((*error.error.data)["requested"] == "2027-01-01");
  REQUIRE((*error.error.data)["supported"].is_array());
  REQUIRE((*error.error.data)["supported"].size() == mcp::sdk::kSupportedProtocolVersions.size());
}

TEST_CASE("missing or malformed required client capabilities returns -32602", "[server][modern][validation]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());

  mcp::jsonrpc::Request missing = makeModernRequest("tools/list", 1);
  (*missing.params)["_meta"].erase("io.modelcontextprotocol/clientCapabilities");
  assertErrorCode(dispatchRequest(*server, missing), mcp::JsonRpcErrorCode::kInvalidParams);

  mcp::jsonrpc::Request nonObject = makeModernRequest("tools/list", 2);
  (*nonObject.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"] = "not-an-object";
  assertErrorCode(dispatchRequest(*server, nonObject), mcp::JsonRpcErrorCode::kInvalidParams);
}

TEST_CASE("invalid per-request log level returns -32602; valid levels pass", "[server][modern][logging]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());

  mcp::jsonrpc::Request invalid = makeModernRequest("server/discover", 1, "chatty");
  assertErrorCode(dispatchRequest(*server, invalid), mcp::JsonRpcErrorCode::kInvalidParams);

  mcp::jsonrpc::Request valid = makeModernRequest("server/discover", 2, "warning");
  const mcp::jsonrpc::Response response = dispatchRequest(*server, valid);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
}

TEST_CASE("server capability gate still applies in modern mode", "[server][modern][gates]")
{
  // No tasks capability configured: tasks/get must be method-not-found.
  auto server = mcp::server::Server::create(makeDefaultConfiguration());
  const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernRequest("tasks/get", 1));
  assertErrorCode(response, mcp::JsonRpcErrorCode::kMethodNotFound);
}

TEST_CASE("modern removed notifications are dropped; legacy notifications dispatch", "[server][modern][notifications]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());

  auto rootsListChangedCalled = std::make_shared<bool>(false);
  server->registerNotificationHandler("notifications/roots/list_changed",
                                      [rootsListChangedCalled](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                      { *rootsListChangedCalled = true; });

  // Modern envelope: dropped before dispatch.
  mcp::jsonrpc::Notification modern;
  modern.method = "notifications/roots/list_changed";
  modern.params = mcp::jsonrpc::JsonValue::object();
  (*modern.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*modern.params)["_meta"]["io.modelcontextprotocol/protocolVersion"] = std::string(kModernVersion);
  (*modern.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"] = mcp::jsonrpc::JsonValue::object();
  server->handleNotification(mcp::jsonrpc::RequestContext {}, modern);
  REQUIRE_FALSE(*rootsListChangedCalled);

  // Legacy envelope: dispatched as before.
  mcp::jsonrpc::Notification legacy;
  legacy.method = "notifications/roots/list_changed";
  legacy.params = mcp::jsonrpc::JsonValue::object();
  server->handleNotification(mcp::jsonrpc::RequestContext {}, legacy);
  REQUIRE(*rootsListChangedCalled);
}

TEST_CASE("modern notifications/initialized is dropped and never touches the legacy session", "[server][modern][notifications]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());
  REQUIRE(server->session()->state() == mcp::lifecycle::session::SessionState::kCreated);

  mcp::jsonrpc::Notification modern;
  modern.method = "notifications/initialized";
  modern.params = mcp::jsonrpc::JsonValue::object();
  (*modern.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*modern.params)["_meta"]["io.modelcontextprotocol/protocolVersion"] = std::string(kModernVersion);
  (*modern.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"] = mcp::jsonrpc::JsonValue::object();
  server->handleNotification(mcp::jsonrpc::RequestContext {}, modern);

  REQUIRE(server->session()->state() == mcp::lifecycle::session::SessionState::kCreated);
}

TEST_CASE("modern emitLogMessage is request-scoped and never leaks without logLevel", "[server][modern][logging]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());

  std::mutex messagesMutex;
  std::vector<mcp::jsonrpc::Message> outboundMessages;
  server->setOutboundMessageSender(
    [&messagesMutex, &outboundMessages](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message message) -> void
    {
      const std::scoped_lock lock(messagesMutex);
      outboundMessages.push_back(std::move(message));
    });

  mcp::jsonrpc::RequestContext modernContext;
  modernContext.protocolVersion = std::string(kModernVersion);

  // No per-request logLevel: MUST NOT emit.
  REQUIRE_FALSE(server->emitLogMessage(modernContext, mcp::server::LogLevel::kError, mcp::jsonrpc::JsonValue {"boom"}));

  // Below the requested level: MUST NOT emit.
  modernContext.logLevel = "error";
  REQUIRE_FALSE(server->emitLogMessage(modernContext, mcp::server::LogLevel::kDebug, mcp::jsonrpc::JsonValue {"noise"}));

  // At/above the requested level: emits exactly one notifications/message.
  REQUIRE(server->emitLogMessage(modernContext, mcp::server::LogLevel::kError, mcp::jsonrpc::JsonValue {"boom"}));
  {
    const std::scoped_lock lock(messagesMutex);
    REQUIRE(outboundMessages.size() == 1);
  }
}

TEST_CASE("legacy emitLogMessage keeps the session-global level behavior", "[server][legacy][logging]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());

  std::mutex messagesMutex;
  std::vector<mcp::jsonrpc::Message> outboundMessages;
  server->setOutboundMessageSender(
    [&messagesMutex, &outboundMessages](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message message) -> void
    {
      const std::scoped_lock lock(messagesMutex);
      outboundMessages.push_back(std::move(message));
    });

  // Default session-global level is debug: debug emits for legacy contexts.
  mcp::jsonrpc::RequestContext legacyContext;
  legacyContext.protocolVersion = std::string(kLegacyLatest);
  REQUIRE(server->emitLogMessage(legacyContext, mcp::server::LogLevel::kDebug, mcp::jsonrpc::JsonValue {"legacy"}));
  {
    const std::scoped_lock lock(messagesMutex);
    REQUIRE(outboundMessages.size() == 1);
  }
}

TEST_CASE("legacy discover probe before initialize signals fallback with a non-modern error", "[server][legacy][discover]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());

  mcp::jsonrpc::Request request;
  request.id = std::int64_t {1};
  request.method = "server/discover";
  request.params = mcp::jsonrpc::JsonValue::object();

  const mcp::jsonrpc::Response response = dispatchRequest(*server, request);
  assertErrorCode(response, mcp::JsonRpcErrorCode::kInvalidRequest);
}

TEST_CASE("registering server/discover as a user handler is rejected", "[server][discover]")
{
  auto server = mcp::server::Server::create(makeDefaultConfiguration());
  REQUIRE_THROWS_AS(server->registerRequestHandler("server/discover",
                                                   [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> std::future<mcp::jsonrpc::Response>
                                                   { return makeReadyResponseFuture(mcp::jsonrpc::SuccessResponse {}); }),
                    std::invalid_argument);
}

TEST_CASE("unsupported protocol version error factory carries schema data", "[jsonrpc][errors]")
{
  const std::vector<std::string_view> supported {mcp::sdk::kProtocolVersion20260728, mcp::sdk::kProtocolVersion20251125};
  const mcp::JsonRpcError error = mcp::jsonrpc::makeUnsupportedProtocolVersionError("1900-01-01", supported);
  REQUIRE(error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kUnsupportedProtocolVersion));
  REQUIRE(error.data.has_value());
  REQUIRE((*error.data)["requested"] == "1900-01-01");
  REQUIRE((*error.data)["supported"].size() == 2);
  REQUIRE((*error.data)["supported"][0] == std::string(mcp::sdk::kProtocolVersion20260728));

  const mcp::JsonRpcError missing = mcp::jsonrpc::makeMissingRequiredClientCapabilityError();
  REQUIRE(missing.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability));

  const mcp::JsonRpcError header = mcp::jsonrpc::makeHeaderMismatchError();
  REQUIRE(header.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
}

TEST_CASE("resource handler errors distinguish absence, expected refusal and internal failure", "[server][resources][errors]")
{
  for (const std::string_view version : {mcp::sdk::kProtocolVersion20250326, mcp::sdk::kProtocolVersion20251125, mcp::sdk::kProtocolVersion20260728})
  {
    CAPTURE(version);
    auto server = mcp::server::Server::create(makeDefaultConfiguration());
    mcp::server::ResourceTemplateDefinition definition;
    definition.uriTemplate = "resource://items/{id}";
    definition.name = "items";
    server->registerResourceTemplate(
      std::move(definition),
      [](const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
      {
        const auto &id = context.templateVariables.at("id");
        if (id == "missing")
        {
          throw mcp::server::ResourceReadError {
            mcp::jsonrpc::makeJsonRpcError(mcp::sdk::JsonRpcErrorCode::kResourceNotFound, "missing")};
        }
        if (id == "forbidden")
        {
          throw mcp::server::ResourceReadError {mcp::sdk::JsonRpcError {-32000, "Access denied", std::nullopt}};
        }
        if (id == "broken")
        {
          throw std::runtime_error("internal failure");
        }
        return {mcp::server::ResourceContent::text(context.uri, "actual content")};
      });

    const bool modern = version == mcp::sdk::kProtocolVersion20260728;
    if (!modern)
    {
      auto init = makeLegacyInitializeRequest();
      (*init.params)["protocolVersion"] = std::string(version);
      REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(dispatchRequest(*server, init)));
      mcp::jsonrpc::Notification initialized;
      initialized.method = "notifications/initialized";
      server->handleNotification(mcp::jsonrpc::RequestContext {}, initialized);
    }
    std::int64_t id = 100;
    const auto read = [&](const std::string &uri)
    {
      mcp::jsonrpc::Request request;
      if (modern)
      {
        request = makeModernRequest("resources/read", id++);
      }
      else
      {
        request.id = id++;
        request.method = "resources/read";
        request.params = mcp::jsonrpc::JsonValue::object();
      }
      (*request.params)["uri"] = uri;
      mcp::jsonrpc::RequestContext context;
      context.protocolVersion = std::string(version);
      return server->handleRequest(context, request).get();
    };

    const auto existing = read("resource://items/existing");
    REQUIRE(asSuccess(existing).result.at("contents").at(0).at("text") == "actual content");
    for (const std::string uri : {"resource://items/missing", "resource://unregistered"})
    {
      const auto missing = read(uri);
      assertErrorCode(missing, modern ? mcp::sdk::JsonRpcErrorCode::kResourceNotFoundModern : mcp::sdk::JsonRpcErrorCode::kResourceNotFound);
      const auto &error = std::get<mcp::jsonrpc::ErrorResponse>(missing).error;
      REQUIRE(error.data.has_value());
      REQUIRE(error.data->at("uri") == uri);
    }
    const auto forbidden = read("resource://items/forbidden");
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(forbidden));
    REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(forbidden).error.code == -32000);
    assertErrorCode(read("resource://items/broken"), mcp::sdk::JsonRpcErrorCode::kInternalError);
  }
}
