// Modern (2026-07-28) protocol-surface conformance scenarios.
//
// Asserts the modern contracts that have landed in the SDK, so the stateless
// mode has real, runnable coverage:
//   - spec error band: -32020 / -32021 / -32022 factories and constants
//   - per-request _meta keys (protocolVersion, clientCapabilities, clientInfo,
//     serverInfo, logLevel, subscriptionId)
//   - resultType constants ("complete" / "input_required")
//   - HTTP headers: Mcp-Method / Mcp-Name / Mcp-Param-{name}, value codec
//     (Base64 sentinel), header/body value matching
//   - version classification (isModernProtocolVersion, supported set)
//   - caching (ttlMs / cacheScope constants and parsing)
//   - tasks extension identifiers (io.modelcontextprotocol/tasks)
//   - MRTR constants
//   - the subscriptions/listen stream seam (StreamableHttpServer stream ids)
//
// End-to-end product coverage for discover, subscriptions, MRTR, tasks/update,
// modern method gates, and log-level policy lives in the focused stateless
// client/server/task/subscription suites and the revision matrix.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/jsonrpc/error_factories.hpp>
#include <mcp/jsonrpc/meta_keys.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/mrtr/types.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/cache_control.hpp>
#include <mcp/server/server.hpp>
#include <mcp/server/server_configuration.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/transport/http/header_annotations.hpp>
#include <mcp/transport/http/header_utils.hpp>
#include <mcp/transport/http/header_value_codec.hpp>
#include <mcp/transport/http/request_header_validation.hpp>
#include <mcp/transport/http/streamable_http_client_options.hpp>
#include <mcp/transport/http/streamable_http_server.hpp>
#include <mcp/transport/stdio_subprocess.hpp>
#include <mcp/util/task_status.hpp>

#ifndef MCP_TEST_MATRIX_STDIO_SERVER_PATH
#  error "MCP_TEST_MATRIX_STDIO_SERVER_PATH must be defined by CMake."
#endif

namespace
{

constexpr std::string_view kModernRevision = "2026-07-28";

auto makePostRequest(std::string body) -> mcp::transport::http::ServerRequest
{
  mcp::transport::http::ServerRequest request;
  request.method = mcp::transport::http::ServerRequestMethod::kPost;
  request.path = "/mcp";
  request.body = std::move(body);
  mcp::transport::http::setHeader(request.headers, mcp::transport::http::kHeaderContentType, "application/json");
  mcp::transport::http::setHeader(request.headers, mcp::transport::http::kHeaderMcpProtocolVersion, std::string(kModernRevision));

  const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(request.body);
  if (std::holds_alternative<mcp::jsonrpc::Request>(message))
  {
    mcp::transport::http::setHeader(request.headers, mcp::transport::http::kHeaderMcpMethod, std::get<mcp::jsonrpc::Request>(message).method);
  }
  else if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
  {
    mcp::transport::http::setHeader(request.headers, mcp::transport::http::kHeaderMcpMethod, std::get<mcp::jsonrpc::Notification>(message).method);
  }
  return request;
}

}  // namespace

TEST_CASE("modern spec error band: -32020/-32021/-32022 factories and constants", "[conformance][modern][errors]")
{
  // Public client constants and SDK-level error allocations must agree.
  REQUIRE(static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch) == -32020);
  REQUIRE(static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability) == -32021);
  REQUIRE(static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kUnsupportedProtocolVersion) == -32022);
  REQUIRE(mcp::client::kHeaderMismatchErrorCode == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
  REQUIRE(mcp::client::kMissingRequiredClientCapabilityErrorCode == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability));
  REQUIRE(mcp::client::kUnsupportedProtocolVersionErrorCode == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kUnsupportedProtocolVersion));

  // Legacy aliases keep the pre-2026-07-28 allocations under explicit names.
  REQUIRE(static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kLegacyHeaderMismatch) == -32001);
  REQUIRE(static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kLegacyMissingRequiredClientCapability) == -32003);
  REQUIRE(static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kLegacyUnsupportedProtocolVersion) == -32004);

  const mcp::JsonRpcError unsupported =
    mcp::jsonrpc::makeUnsupportedProtocolVersionError("2025-11-25", {std::string_view(kModernRevision)}, std::nullopt, "Unsupported protocol version");
  REQUIRE(unsupported.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kUnsupportedProtocolVersion));
  REQUIRE(unsupported.data.has_value());
  REQUIRE((*unsupported.data)["requested"].as<std::string>() == "2025-11-25");
  REQUIRE((*unsupported.data)["supported"].size() == 1);
  REQUIRE((*unsupported.data)["supported"][0].as<std::string>() == kModernRevision);

  const mcp::JsonRpcError headerMismatch = mcp::jsonrpc::makeHeaderMismatchError();
  REQUIRE(headerMismatch.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));

  const mcp::JsonRpcError missingCapability = mcp::jsonrpc::makeMissingRequiredClientCapabilityError();
  REQUIRE(missingCapability.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability));

  REQUIRE(static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability) == -32021);
  REQUIRE(static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidParams) == -32602);
}

TEST_CASE("per-request _meta keys follow the reserved-key naming rules", "[conformance][modern][meta]")
{
  REQUIRE(mcp::jsonrpc::meta::kProtocolVersionKey == "io.modelcontextprotocol/protocolVersion");
  REQUIRE(mcp::jsonrpc::meta::kClientCapabilitiesKey == "io.modelcontextprotocol/clientCapabilities");
  REQUIRE(mcp::jsonrpc::meta::kClientInfoKey == "io.modelcontextprotocol/clientInfo");
  REQUIRE(mcp::jsonrpc::meta::kServerInfoKey == "io.modelcontextprotocol/serverInfo");
  REQUIRE(mcp::jsonrpc::meta::kLogLevelKey == "io.modelcontextprotocol/logLevel");

  REQUIRE(mcp::sdk::kMetaSubscriptionIdKey == "io.modelcontextprotocol/subscriptionId");

  // Modern requests self-describe: the _meta protocol version key is the
  // stateless revision wire id.
  REQUIRE(mcp::jsonrpc::meta::kProtocolVersionKey == std::string_view("io.modelcontextprotocol/protocolVersion"));
  REQUIRE(mcp::client::kStatelessProtocolVersion == kModernRevision);
}

TEST_CASE("resultType values cover complete and input_required", "[conformance][modern][resulttype]")
{
  REQUIRE(mcp::sdk::kResultTypeComplete == "complete");
  REQUIRE(mcp::sdk::kResultTypeInputRequired == "input_required");
  REQUIRE_FALSE(mcp::sdk::kResultTypeComplete == mcp::sdk::kResultTypeInputRequired);
}

TEST_CASE("modern HTTP headers: names, value codec, and param mirroring", "[conformance][modern][headers]")
{
  using mcp::transport::http::kHeaderMcpMethod;
  using mcp::transport::http::kHeaderMcpName;
  using mcp::transport::http::kHeaderMcpParamNamePrefix;

  REQUIRE(kHeaderMcpMethod == "Mcp-Method");
  REQUIRE(kHeaderMcpName == "Mcp-Name");
  REQUIRE(kHeaderMcpParamNamePrefix == "Mcp-Param-");
  REQUIRE(mcp::transport::http::kHeaderMcpProtocolVersion == "MCP-Protocol-Version");
  REQUIRE(mcp::transport::http::kXMcpHeaderSchemaKey == "x-mcp-header");

  // Header-value safety: only HTAB/SP/visible ASCII, no leading/trailing
  // whitespace, and not sentinel-shaped.
  REQUIRE(mcp::transport::http::isMcpHeaderValueSafe("tools/call"));
  REQUIRE(mcp::transport::http::isMcpHeaderValueSafe("resource://docs/a.pdf"));
  REQUIRE(mcp::transport::http::isMcpHeaderValueSafe("has space"));
  REQUIRE_FALSE(mcp::transport::http::isMcpHeaderValueSafe("=?base64?AQ==?="));
  REQUIRE_FALSE(mcp::transport::http::isMcpHeaderValueSafe(" leading"));

  // Codec round trip: plain values stay plain; unsafe values use the
  // Base64 sentinel and decode back to the original.
  const std::string plain = mcp::transport::http::encodeMcpHeaderValue("tools/call");
  REQUIRE(plain == "tools/call");
  REQUIRE(mcp::transport::http::decodeMcpHeaderValue(plain) == std::optional<std::string> {"tools/call"});

  const std::string encoded = mcp::transport::http::encodeMcpHeaderValue(" leading");
  REQUIRE(encoded.rfind("=?base64?", 0) == 0);
  REQUIRE(encoded.size() > 8);
  REQUIRE(encoded.substr(encoded.size() - 2) == "?=");
  REQUIRE(mcp::transport::http::decodeMcpHeaderValue(encoded) == std::optional<std::string> {" leading"});
  REQUIRE_FALSE(mcp::transport::http::isMcpHeaderValueSafe(encoded));

  // Malformed sentinel-shaped values decode to nullopt.
  REQUIRE_FALSE(mcp::transport::http::decodeMcpHeaderValue("=?base64?!!!?=").has_value());

  // Mcp-Param-{name} header name construction and prefix extraction.
  REQUIRE(mcp::transport::http::makeMcpParamHeaderName("q") == "Mcp-Param-q");
  REQUIRE(mcp::transport::http::extractMcpParamHeaderSuffix("Mcp-Param-q") == std::optional<std::string_view> {"q"});
  REQUIRE_FALSE(mcp::transport::http::extractMcpParamHeaderSuffix("Mcp-Method").has_value());

  // Numerically equal integral values match ("42" vs "42.0").
  REQUIRE(mcp::transport::http::detail::mcpParamValueMatches("42", "42", true));
  REQUIRE(mcp::transport::http::detail::mcpParamValueMatches("42", "42.0", true));
  REQUIRE_FALSE(mcp::transport::http::detail::mcpParamValueMatches("42", "43", true));
  REQUIRE_FALSE(mcp::transport::http::detail::mcpParamValueMatches("42", "42.0", false));
}

TEST_CASE("protocol version classification and the SDK supported set", "[conformance][modern][version]")
{
  // isModernProtocolVersion: the stateless revision and later are modern;
  // every earlier revision is legacy.
  REQUIRE(mcp::transport::http::isModernProtocolVersion("2026-07-28"));
  REQUIRE_FALSE(mcp::transport::http::isModernProtocolVersion("2025-11-25"));
  REQUIRE_FALSE(mcp::transport::http::isModernProtocolVersion("2024-11-05"));

  // The SDK's canonical supported set covers all five revisions, newest
  // first, and matches the harness profile ids.
  REQUIRE(mcp::sdk::kSupportedProtocolVersions.size() == 5);
  REQUIRE(mcp::sdk::kSupportedProtocolVersions[0] == "2026-07-28");
  REQUIRE(mcp::sdk::kSupportedProtocolVersions[4] == "2024-11-05");
  for (const auto &revision : mcp::sdk::kSupportedProtocolVersions)
  {
    REQUIRE(mcp::sdk::isSupportedProtocolVersion(revision));
  }
  REQUIRE_FALSE(mcp::sdk::isSupportedProtocolVersion("2027-01-01"));

  // Version constants are pinned to the exact wire strings.
  REQUIRE(mcp::sdk::kLatestProtocolVersion == "2026-07-28");
  REQUIRE(mcp::sdk::kProtocolVersion20260728 == "2026-07-28");
  REQUIRE(mcp::sdk::kProtocolVersion20251125 == "2025-11-25");
  REQUIRE(mcp::sdk::kProtocolVersion20250618 == "2025-06-18");
  REQUIRE(mcp::sdk::kProtocolVersion20250326 == "2025-03-26");
  REQUIRE(mcp::sdk::kProtocolVersion20241105 == "2024-11-05");
}

TEST_CASE("caching hints: ttlMs / cacheScope wire values", "[conformance][modern][caching]")
{
  REQUIRE(mcp::server::cacheScopeToString(mcp::server::CacheScope::kPublic) == "public");
  REQUIRE(mcp::server::cacheScopeToString(mcp::server::CacheScope::kPrivate) == "private");
  REQUIRE(mcp::server::parseCacheScope("public") == std::optional<mcp::server::CacheScope> {mcp::server::CacheScope::kPublic});
  REQUIRE(mcp::server::parseCacheScope("private") == std::optional<mcp::server::CacheScope> {mcp::server::CacheScope::kPrivate});
  REQUIRE_FALSE(mcp::server::parseCacheScope("shared").has_value());

  // Conservative default for absent hints: ttl 0 (immediately stale),
  // private scope.
  const mcp::server::CacheControl defaultControl;
  REQUIRE(defaultControl.ttl == std::chrono::milliseconds {0});
  REQUIRE(defaultControl.scope == mcp::server::CacheScope::kPrivate);
}

TEST_CASE("tasks extension identifiers match the extension registry", "[conformance][modern][tasks]")
{
  REQUIRE(mcp::util::kTasksExtensionId == "io.modelcontextprotocol/tasks");
  REQUIRE(mcp::util::kModernTasksStatusNotificationMethod == "notifications/tasks");
  REQUIRE(mcp::util::kLegacyTasksStatusNotificationMethod == "notifications/tasks/status");
}

TEST_CASE("MRTR constants pin the modern request/result surface", "[conformance][modern][mrtr]")
{
  REQUIRE(mcp::sdk::kProtocolVersion20260728 == "2026-07-28");
  REQUIRE(mcp::mrtr::kCallToolMethod == "tools/call");
  REQUIRE(mcp::mrtr::kReadResourceMethod == "resources/read");
  REQUIRE(static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability) == -32021);
}

TEST_CASE("real server emits -32022 for a modern-shaped request with an unsupported version", "[conformance][modern][errors][wire]")
{
  // The stdio runner dispatches through Server::handleRequest; a modern-shaped
  // request (body _meta) whose protocol version is not 2026-07-28 must be
  // answered with UnsupportedProtocolVersionError by the real server.
  mcp::transport::StdioSubprocessSpawnOptions spawnOptions;
  spawnOptions.argv = {std::string(MCP_TEST_MATRIX_STDIO_SERVER_PATH), "--server-revision", "2026-07-28"};
  spawnOptions.stderrMode = mcp::transport::StdioClientStderrMode::kCapture;
  mcp::transport::StdioSubprocess subprocess = mcp::transport::StdioTransport::spawnSubprocess(spawnOptions);
  REQUIRE(subprocess.valid());

  mcp::jsonrpc::Request request;
  request.id = std::int64_t {1};
  request.method = "server/discover";
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"][std::string(mcp::jsonrpc::meta::kProtocolVersionKey)] = std::string("2025-11-25");
  (*request.params)["_meta"][std::string(mcp::jsonrpc::meta::kClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();

  REQUIRE_NOTHROW(subprocess.writeLine(mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {request})));

  std::string responseLine;
  REQUIRE(subprocess.readLine(responseLine));
  const mcp::jsonrpc::Message responseMessage = mcp::jsonrpc::parseMessage(responseLine);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(responseMessage));
  const auto &error = std::get<mcp::jsonrpc::ErrorResponse>(responseMessage).error;
  REQUIRE(error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kUnsupportedProtocolVersion));
  REQUIRE(error.data.has_value());
  REQUIRE((*error.data)["requested"].as<std::string>() == "2025-11-25");
  REQUIRE((*error.data)["supported"].size() == 5);

  mcp::transport::StdioSubprocessShutdownOptions shutdownOptions;
  shutdownOptions.waitForExitTimeout = std::chrono::milliseconds {1000};
  shutdownOptions.waitAfterTerminateTimeout = std::chrono::milliseconds {1000};
  REQUIRE(subprocess.shutdown(shutdownOptions));
}

TEST_CASE("stateless client falls back to the legacy handshake when the peer answers discover with a non-modern error", "[conformance][modern][client][fallback]")
{
  // Foreign legacy peer stand-in: answers server/discover with a plain method
  // not found (-32601) and otherwise speaks the legacy handshake. The real
  // client's lazy probe must identify the legacy peer and fall back.
  mcp::transport::http::StreamableHttpServerOptions fakeOptions;
  mcp::transport::http::StreamableHttpServer fakeServer(fakeOptions);
  fakeServer.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp::transport::http::StreamableRequestResult
    {
      mcp::transport::http::StreamableRequestResult result;
      if (request.method == "server/discover")
      {
        mcp::JsonRpcError notFound;
        notFound.code = static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound);
        notFound.message = "Method not found";
        result.response = mcp::jsonrpc::makeErrorResponse(std::move(notFound), request.id);
        return result;
      }
      if (request.method == "initialize")
      {
        mcp::jsonrpc::SuccessResponse response;
        response.id = request.id;
        response.result = mcp::jsonrpc::JsonValue::object();
        response.result["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
        response.result["capabilities"] = mcp::jsonrpc::JsonValue::object();
        response.result["capabilities"]["tools"] = mcp::jsonrpc::JsonValue::object();
        response.result["serverInfo"] = mcp::jsonrpc::JsonValue::object();
        response.result["serverInfo"]["name"] = "foreign-legacy-fake";
        result.response = mcp::jsonrpc::Response {std::move(response)};
        return result;
      }
      if (request.method == "tools/list")
      {
        mcp::jsonrpc::SuccessResponse response;
        response.id = request.id;
        response.result = mcp::jsonrpc::JsonValue::object();
        response.result["tools"] = mcp::jsonrpc::JsonValue::array();
        response.result["tools"].push_back(mcp::jsonrpc::JsonValue::object());
        response.result["tools"][0]["name"] = "echo";
        response.result["tools"][0]["inputSchema"] = mcp::jsonrpc::JsonValue::object();
        response.result["tools"][0]["inputSchema"]["type"] = "object";
        result.response = mcp::jsonrpc::Response {std::move(response)};
        return result;
      }
      mcp::JsonRpcError notFound;
      notFound.code = static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound);
      notFound.message = "Method not found";
      result.response = mcp::jsonrpc::makeErrorResponse(std::move(notFound), request.id);
      return result;
    });

  auto executor = [&fakeServer](const mcp::transport::http::ServerRequest &request) -> mcp::transport::http::ServerResponse { return fakeServer.handleRequest(request); };

  auto client = mcp::client::Client::create();
  mcp::client::ClientInitializeConfiguration configuration;
  configuration.protocolVersion = std::string("2026-07-28");
  client->setInitializeConfiguration(std::move(configuration));

  mcp::transport::http::StreamableHttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://localhost/mcp";
  REQUIRE_NOTHROW(client->connectHttp(std::move(clientOptions), executor));
  client->start();

  // Probe explicitly: typed feature helpers intentionally do not perform
  // protocol discovery before they select their result-shape path.
  try
  {
    static_cast<void>(client->sendRequest("server/discover", mcp::jsonrpc::JsonValue::object()).get());
  }
  catch (const std::exception &)
  {
    // Expected: the probe fell back to kLegacy and the legacy handshake has
    // not run yet.
  }

  REQUIRE(client->activeProtocolMode() == mcp::client::ClientProtocolMode::kLegacy);

  auto initializeFuture = client->initialize();
  REQUIRE(initializeFuture.wait_for(std::chrono::seconds {30}) == std::future_status::ready);
  REQUIRE_NOTHROW(initializeFuture.get());
  const auto negotiated = client->negotiatedProtocolVersion();
  REQUIRE(negotiated.has_value());
  REQUIRE(*negotiated == mcp::sdk::kProtocolVersion20251125);

  mcp::client::ListToolsResult toolsResult;
  REQUIRE_NOTHROW(toolsResult = client->listTools());
  REQUIRE(toolsResult.tools.size() >= 1);
  client->stop();
}

TEST_CASE("tasks/update is not served without the tasks extension", "[conformance][modern][tasks][wire]")
{
  // The tasks extension is opt-in; a server without
  // io.modelcontextprotocol/tasks must answer tasks/update with method-not-
  // found even for a modern-shaped request (the extension-gate contract).
  mcp::transport::StdioSubprocessSpawnOptions spawnOptions;
  spawnOptions.argv = {std::string(MCP_TEST_MATRIX_STDIO_SERVER_PATH), "--server-revision", "2026-07-28"};
  spawnOptions.stderrMode = mcp::transport::StdioClientStderrMode::kCapture;
  mcp::transport::StdioSubprocess subprocess = mcp::transport::StdioTransport::spawnSubprocess(spawnOptions);
  REQUIRE(subprocess.valid());

  mcp::jsonrpc::Request request;
  request.id = std::int64_t {1};
  request.method = "tasks/update";
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"][std::string(mcp::jsonrpc::meta::kProtocolVersionKey)] = std::string("2026-07-28");
  (*request.params)["_meta"][std::string(mcp::jsonrpc::meta::kClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["taskId"] = "missing-task";
  (*request.params)["inputResponses"] = mcp::jsonrpc::JsonValue::object();

  REQUIRE_NOTHROW(subprocess.writeLine(mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {request})));

  std::string responseLine;
  REQUIRE(subprocess.readLine(responseLine));
  const mcp::jsonrpc::Message responseMessage = mcp::jsonrpc::parseMessage(responseLine);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(responseMessage));
  REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(responseMessage).error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound));

  mcp::transport::StdioSubprocessShutdownOptions shutdownOptions;
  shutdownOptions.waitForExitTimeout = std::chrono::milliseconds {1000};
  shutdownOptions.waitAfterTerminateTimeout = std::chrono::milliseconds {1000};
  REQUIRE(subprocess.shutdown(shutdownOptions));
}

TEST_CASE("configured ttlMs/cacheScope are emitted on modern tools/list results", "[conformance][modern][caching][wire]")
{
  // ServerConfiguration carries per-method caching hints; a modern tools/list
  // round trip through the real Server must carry them on the result.
  mcp::lifecycle::session::ToolsCapability toolsCapability;
  toolsCapability.listChanged = false;
  mcp::lifecycle::session::ServerCapabilities capabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt, std::nullopt);

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = std::move(capabilities);
  configuration.sessionOptions.supportedProtocolVersions = {std::string(mcp::sdk::kProtocolVersion20260728)};
  configuration.toolsListCacheControl = mcp::server::CacheControl {std::chrono::milliseconds {5000}, mcp::server::CacheScope::kPublic};
  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition tool;
  tool.name = "echo";
  tool.description = "Echo tool";
  tool.inputSchema = mcp::jsonrpc::JsonValue::object();
  tool.inputSchema["type"] = "object";
  tool.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  server->registerTool(std::move(tool),
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         return result;
                       });

  mcp::jsonrpc::Request request;
  request.id = std::int64_t {1};
  request.method = "tools/list";
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"][std::string(mcp::jsonrpc::meta::kProtocolVersionKey)] = std::string("2026-07-28");
  (*request.params)["_meta"][std::string(mcp::jsonrpc::meta::kClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();

  mcp::jsonrpc::RequestContext context;
  context.protocolVersion = std::string(mcp::sdk::kProtocolVersion20260728);

  const mcp::jsonrpc::Response response = server->handleRequest(context, request).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  const auto &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;
  REQUIRE(result["ttlMs"].as<std::int64_t>() == 5000);
  REQUIRE(result["cacheScope"].as<std::string>() == "public");
  REQUIRE(result["resultType"].as<std::string>() == std::string(mcp::sdk::kResultTypeComplete));
}

TEST_CASE("subscriptions/listen stream seam is addressable on the HTTP server", "[conformance][modern][subscriptions]")
{
  mcp::transport::http::StreamableHttpServerOptions serverOptions;
  mcp::transport::http::StreamableHttpServer server(serverOptions);
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp::transport::http::StreamableRequestResult
    {
      mcp::transport::http::StreamableRequestResult result;
      if (request.method == "subscriptions/listen")
      {
        // The modern server assigns an addressable id to the request-scoped
        // response stream so notifications can be pushed onto it.
        result.streamId = "sub-stream-1";
        mcp::jsonrpc::SuccessResponse response;
        response.id = request.id;
        response.result = mcp::jsonrpc::JsonValue::object();
        response.result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
        response.result["subscriptionId"] = "sub-stream-1";
        result.response = mcp::jsonrpc::Response {std::move(response)};
        return result;
      }
      mcp::JsonRpcError notFound;
      notFound.code = static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound);
      notFound.message = "Method not found";
      result.response = mcp::jsonrpc::makeErrorResponse(std::move(notFound), request.id);
      return result;
    });

  mcp::jsonrpc::Request listenRequest;
  listenRequest.id = std::int64_t {1};
  listenRequest.method = "subscriptions/listen";
  listenRequest.params = mcp::jsonrpc::JsonValue::object();
  (*listenRequest.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*listenRequest.params)["_meta"][std::string(mcp::jsonrpc::meta::kProtocolVersionKey)] = std::string(kModernRevision);
  (*listenRequest.params)["_meta"][std::string(mcp::jsonrpc::meta::kClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();
  // Modern schema requires params.notifications (an empty filter is legal).
  (*listenRequest.params)["notifications"] = mcp::jsonrpc::JsonValue::object();

  const mcp::transport::http::ServerResponse response = server.handleRequest(makePostRequest(mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {listenRequest})));
  REQUIRE(response.statusCode == 200);

  // The synchronous fake handler completes this finite stream immediately;
  // once the response has closed it, further delivery must be rejected.
  mcp::jsonrpc::Notification notification;
  notification.method = std::string(mcp::util::kModernTasksStatusNotificationMethod);
  REQUIRE_FALSE(server.enqueueServerMessageToStream("sub-stream-1", mcp::jsonrpc::Message {notification}));
  REQUIRE_FALSE(server.enqueueServerMessageToStream("unknown-stream", mcp::jsonrpc::Message {notification}));
}

TEST_CASE("Client subscriptions/listen delivers, demuxes, and cancels over HTTP", "[conformance][modern][subscriptions][client]")
{
  // Fake modern server: serves server/discover (probe), returns a complete
  // listen response stream (ack + tools/list_changed + graceful-close final
  // response) in one POST, and records inbound notifications/cancelled.
  mcp::transport::http::StreamableHttpServer fakeServer;
  std::mutex serverMutex;
  std::optional<jsoncons::json> receivedCancelledParams;

  fakeServer.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp::transport::http::StreamableRequestResult
    {
      mcp::transport::http::StreamableRequestResult result;
      if (request.method == "server/discover")
      {
        mcp::jsonrpc::SuccessResponse response;
        response.id = request.id;
        response.result = mcp::jsonrpc::JsonValue::object();
        mcp::jsonrpc::JsonValue supported = mcp::jsonrpc::JsonValue::array();
        supported.push_back(std::string(kModernRevision));
        response.result["supportedVersions"] = std::move(supported);
        result.response = mcp::jsonrpc::Response {std::move(response)};
        return result;
      }
      if (request.method == mcp::server::kSubscriptionsListenMethod)
      {
        // Stream messages carry the subscription id (the listen request id).
        jsoncons::json subscriptionId;
        if (std::holds_alternative<std::int64_t>(request.id))
        {
          subscriptionId = std::get<std::int64_t>(request.id);
        }
        else
        {
          subscriptionId = std::get<std::string>(request.id);
        }

        // Acknowledgment first, then a change notification, then the
        // graceful-close final response.
        mcp::jsonrpc::Notification ack;
        ack.method = std::string(mcp::server::kSubscriptionsAcknowledgedNotificationMethod);
        ack.params = mcp::jsonrpc::JsonValue::object();
        (*ack.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
        (*ack.params)["_meta"][std::string(mcp::sdk::kMetaSubscriptionIdKey)] = subscriptionId;
        (*ack.params)["notifications"] = mcp::jsonrpc::JsonValue::object();
        (*ack.params)["notifications"]["toolsListChanged"] = true;
        result.preResponseMessages.push_back(mcp::jsonrpc::Message {ack});

        mcp::jsonrpc::Notification changed;
        changed.method = std::string(mcp::server::kToolsListChangedNotificationMethod);
        changed.params = mcp::jsonrpc::JsonValue::object();
        (*changed.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
        (*changed.params)["_meta"][std::string(mcp::sdk::kMetaSubscriptionIdKey)] = subscriptionId;
        result.preResponseMessages.push_back(mcp::jsonrpc::Message {changed});

        mcp::jsonrpc::SuccessResponse finalResponse;
        finalResponse.id = request.id;
        finalResponse.result = mcp::jsonrpc::JsonValue::object();
        finalResponse.result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
        result.response = mcp::jsonrpc::Response {std::move(finalResponse)};
        result.useSse = true;
        return result;
      }

      mcp::JsonRpcError notFound;
      notFound.code = static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound);
      notFound.message = "Method not found";
      result.response = mcp::jsonrpc::makeErrorResponse(std::move(notFound), request.id);
      return result;
    });

  fakeServer.setNotificationHandler(
    [&serverMutex, &receivedCancelledParams](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notification) -> bool
    {
      if (notification.method == mcp::server::kCancelledNotificationMethod)
      {
        const std::scoped_lock lock(serverMutex);
        receivedCancelledParams = notification.params;
      }
      return true;
    });

  auto executor = [&fakeServer](const mcp::transport::http::ServerRequest &request) -> mcp::transport::http::ServerResponse { return fakeServer.handleRequest(request); };

  auto client = mcp::client::Client::create();
  mcp::client::ClientInitializeConfiguration configuration;
  configuration.protocolVersion = std::string("2026-07-28");
  client->setInitializeConfiguration(std::move(configuration));

  mcp::transport::http::StreamableHttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://localhost/mcp";
  // Seed the MCP-Protocol-Version header so even the very first (probe)
  // request carries it; the real client does this via syncHttpProtocolVersionHeader
  // once discover selects a mutual revision.
  auto headerState = std::make_shared<mcp::transport::http::SharedHeaderState>();
  headerState->setProtocolVersion(std::string(kModernRevision));
  clientOptions.headerState = std::move(headerState);
  REQUIRE_NOTHROW(client->connectHttp(std::move(clientOptions), executor));
  client->start();

  // Stateless probe: server/discover confirms a modern peer.
  const auto discoverResult = client->discover();
  REQUIRE(discoverResult.supportedVersions.size() >= 1);
  REQUIRE(client->activeProtocolMode() == mcp::client::ClientProtocolMode::kStateless);

  // Listen: the single response carries ack + tools/list_changed + graceful
  // close. The change notification must be demuxed to our handler by its
  // subscription id.
  std::atomic<int> receivedNotifications {0};
  std::optional<jsoncons::json> demuxedParams;
  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;

  auto subscription =
    client->listen(filter,
                   [&receivedNotifications, &demuxedParams, &serverMutex](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notification) -> void
                   {
                     if (notification.method == mcp::server::kToolsListChangedNotificationMethod)
                     {
                       ++receivedNotifications;
                       const std::scoped_lock lock(serverMutex);
                       demuxedParams = notification.params;
                     }
                   });

  const mcp::jsonrpc::RequestId listenId = subscription->subscriptionId();
  REQUIRE(std::holds_alternative<std::int64_t>(listenId));
  REQUIRE(std::get<std::int64_t>(listenId) > 0);

  bool demuxed = false;
  for (int attempt = 0; attempt < 100 && !demuxed; ++attempt)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds {10});
    demuxed = receivedNotifications.load() == 1;
  }
  REQUIRE(demuxed);

  {
    const std::scoped_lock lock(serverMutex);
    REQUIRE(demuxedParams.has_value());
    if (demuxedParams.has_value())
    {
      REQUIRE((*demuxedParams)["_meta"][std::string(mcp::sdk::kMetaSubscriptionIdKey)].as<std::int64_t>() == std::get<std::int64_t>(listenId));
    }
  }

  // HTTP cancel: notifications/cancelled referencing the listen id reaches
  // the server (the stream-close signal for real transports; the wire
  // message is the transport-agnostic cancellation per spec).
  client->cancelSubscription(listenId);
  bool cancelled = false;
  for (int attempt = 0; attempt < 100 && !cancelled; ++attempt)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds {10});
    const std::scoped_lock lock(serverMutex);
    cancelled = receivedCancelledParams.has_value();
  }
  REQUIRE(cancelled);
  {
    const std::scoped_lock lock(serverMutex);
    REQUIRE(receivedCancelledParams.has_value());
    if (receivedCancelledParams.has_value())
    {
      REQUIRE((*receivedCancelledParams)["requestId"].as<std::int64_t>() == std::get<std::int64_t>(listenId));
    }
  }

  // The handle closes once the stream ends (graceful close here).
  bool closed = false;
  for (int attempt = 0; attempt < 100 && !closed; ++attempt)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds {10});
    closed = !subscription->isActive();
  }
  REQUIRE(closed);

  client->stop();
}
