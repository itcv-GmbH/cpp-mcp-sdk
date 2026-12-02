// F1 extension framework over Streamable HTTP: server-side validation of
// extension Mcp-Name mappings (F1-04) and the extra-route hook with OPTIONS
// handling (F1-06).

#include <atomic>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/oauth_server_authorization_options.hpp>
#include <mcp/auth/oauth_token_verifier.hpp>
#include <mcp/ext/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>

namespace
{

namespace mcp_http = mcp::transport::http;
using mcp::jsonrpc::JsonValue;

constexpr std::string_view kExtensionId = "com.example/widgets";
constexpr std::string_view kExtensionMethod = "widgets/get";
constexpr std::string_view kModernVersion = mcp::sdk::kProtocolVersion20260728;
constexpr std::string_view kCardPath = "/mcp/widget-card";
constexpr std::string_view kPrivatePath = "/mcp/private-card";

auto modernBody(std::int64_t id, std::string_view method, JsonValue params) -> std::string
{
  JsonValue meta = JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(kModernVersion);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = JsonValue::object();
  params["_meta"] = std::move(meta);

  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::string(method);
  request.params = std::move(params);
  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {request});
}

auto makePost(std::string body, std::string_view method, std::optional<std::string> mcpName) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kPost;
  request.path = "/mcp";
  request.body = std::move(body);
  mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
  mcp_http::setHeader(request.headers, mcp_http::kHeaderAccept, "application/json, text/event-stream");
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(kModernVersion));
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpMethod, std::string(method));
  if (mcpName.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpName, *mcpName);
  }
  return request;
}

auto makeRequest(mcp_http::ServerRequestMethod method, std::string path) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = method;
  request.path = std::move(path);
  return request;
}

auto runnerOptions() -> mcp::server::StreamableHttpServerRunnerOptions
{
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.endpoint.port = 0;
  return options;
}

auto httpClient(std::uint16_t port) -> mcp_http::HttpClientRuntime
{
  mcp_http::HttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:" + std::to_string(port) + "/mcp";
  return mcp_http::HttpClientRuntime(std::move(options));
}

auto jsonRpcErrorCode(const mcp_http::ServerResponse &response) -> std::optional<std::int32_t>
{
  const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(response.body);
  if (!std::holds_alternative<mcp::jsonrpc::ErrorResponse>(message))
  {
    return std::nullopt;
  }
  return std::get<mcp::jsonrpc::ErrorResponse>(message).error.code;
}

/// Server factory for the Mcp-Name tests: the widgets extension maps
/// widgets/get's Mcp-Name to params.widgetId; @p calls counts handler runs.
auto widgetServerFactory(bool enableExtension, const std::shared_ptr<std::atomic<int>> &calls) -> mcp::server::ServerFactory
{
  return [enableExtension, calls]() -> std::shared_ptr<mcp::server::Server>
  {
    mcp::server::ServerConfiguration configuration;
    configuration.capabilities.setExtension(std::string("com.example/unrelated"));
    if (enableExtension)
    {
      configuration.capabilities.setExtension(std::string(kExtensionId));
    }

    auto server = mcp::server::Server::create(std::move(configuration));
    mcp::ext::ExtensionDescriptor descriptor;
    descriptor.id = std::string(kExtensionId);
    descriptor.methods = {std::string(kExtensionMethod)};
    descriptor.mcpNameMappings = {mcp::ext::McpNameMapping {std::string(kExtensionMethod), "widgetId"}};
    server->extensionRegistry().registerExtension(descriptor);

    server->registerRequestHandler(std::string(kExtensionMethod),
                                   [calls](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                   {
                                     ++*calls;
                                     std::promise<mcp::jsonrpc::Response> promise;
                                     promise.set_value(mcp::jsonrpc::Response {mcp::jsonrpc::makeSuccessResponse(request.id, JsonValue::object())});
                                     return promise.get_future();
                                   });
    return server;
  };
}

auto widgetParams(std::string widgetId) -> JsonValue
{
  JsonValue params = JsonValue::object();
  params["widgetId"] = std::move(widgetId);
  return params;
}

}  // namespace

// ---------------------------------------------------------------------------
// F1-04 server-side Mcp-Name validation for extension methods
// ---------------------------------------------------------------------------

TEST_CASE("F1-04: a matching Mcp-Name for an extension method is accepted", "[ext][ext_framework][F1-P-041]")
{
  const auto calls = std::make_shared<std::atomic<int>>(0);
  mcp::server::StreamableHttpServerRunner runner(widgetServerFactory(/*enableExtension=*/true, calls), runnerOptions());
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  const mcp_http::ServerResponse plain = client.execute(makePost(modernBody(1, kExtensionMethod, widgetParams("w-1")), kExtensionMethod, std::string("w-1")));
  REQUIRE(plain.statusCode == 200);
  REQUIRE_FALSE(jsonRpcErrorCode(plain).has_value());

  const std::string unicode = "w\xC3\xA9";
  const mcp_http::ServerResponse encoded =
    client.execute(makePost(modernBody(2, kExtensionMethod, widgetParams(unicode)), kExtensionMethod, mcp_http::encodeMcpHeaderValue(unicode)));
  REQUIRE(encoded.statusCode == 200);
  REQUIRE(calls->load() == 2);

  runner.stop();
}

TEST_CASE("F1-04: a missing or mismatched Mcp-Name is refused with HTTP 400 and -32020", "[ext][ext_framework][F1-N-041]")
{
  const auto calls = std::make_shared<std::atomic<int>>(0);
  mcp::server::StreamableHttpServerRunner runner(widgetServerFactory(/*enableExtension=*/true, calls), runnerOptions());
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  const mcp_http::ServerResponse missing = client.execute(makePost(modernBody(1, kExtensionMethod, widgetParams("w-1")), kExtensionMethod, std::nullopt));
  REQUIRE(missing.statusCode == 400);
  REQUIRE(jsonRpcErrorCode(missing) == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));

  const mcp_http::ServerResponse mismatched = client.execute(makePost(modernBody(2, kExtensionMethod, widgetParams("w-1")), kExtensionMethod, std::string("w-2")));
  REQUIRE(mismatched.statusCode == 400);
  REQUIRE(jsonRpcErrorCode(mismatched) == -32020);

  // The core mappings are unchanged: tools/call still requires Mcp-Name.
  JsonValue toolParams = JsonValue::object();
  toolParams["name"] = "anything";
  toolParams["arguments"] = JsonValue::object();
  const mcp_http::ServerResponse coreMissing = client.execute(makePost(modernBody(3, "tools/call", toolParams), "tools/call", std::nullopt));
  REQUIRE(coreMissing.statusCode == 400);
  REQUIRE(jsonRpcErrorCode(coreMissing) == -32020);

  REQUIRE(calls->load() == 0);
  runner.stop();
}

TEST_CASE("F1-04: a disabled extension's method answers -32601 rather than a header error", "[ext][ext_framework][F1-N-042]")
{
  const auto calls = std::make_shared<std::atomic<int>>(0);
  mcp::server::StreamableHttpServerRunner runner(widgetServerFactory(/*enableExtension=*/false, calls), runnerOptions());
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  const mcp_http::ServerResponse response = client.execute(makePost(modernBody(1, kExtensionMethod, widgetParams("w-1")), kExtensionMethod, std::nullopt));
  REQUIRE(response.statusCode == 404);
  REQUIRE(jsonRpcErrorCode(response) == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound));
  REQUIRE(calls->load() == 0);
  runner.stop();
}

TEST_CASE("F1-04: an extension request without the mapped member needs no Mcp-Name and reaches its handler", "[ext][ext_framework][F1-P-042]")
{
  const auto calls = std::make_shared<std::atomic<int>>(0);
  mcp::server::StreamableHttpServerRunner runner(widgetServerFactory(/*enableExtension=*/true, calls), runnerOptions());
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  // streamable-http.md: a header whose body value is absent is not expected
  // (the SDK client omits it); the handler judges the params.
  const mcp_http::ServerResponse absent = client.execute(makePost(modernBody(1, kExtensionMethod, JsonValue::object()), kExtensionMethod, std::nullopt));
  REQUIRE(absent.statusCode == 200);
  REQUIRE_FALSE(jsonRpcErrorCode(absent).has_value());
  REQUIRE(calls->load() == 1);

  JsonValue nonString = JsonValue::object();
  nonString["widgetId"] = 7;
  const mcp_http::ServerResponse numeric = client.execute(makePost(modernBody(2, kExtensionMethod, nonString), kExtensionMethod, std::nullopt));
  REQUIRE(numeric.statusCode == 200);
  REQUIRE(calls->load() == 2);

  // A header that is sent must still match the (absent) body value.
  const mcp_http::ServerResponse stray = client.execute(makePost(modernBody(3, kExtensionMethod, JsonValue::object()), kExtensionMethod, std::string("w-1")));
  REQUIRE(stray.statusCode == 400);
  REQUIRE(jsonRpcErrorCode(stray) == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
  REQUIRE(calls->load() == 2);

  runner.stop();
}

// ---------------------------------------------------------------------------
// Start validators on the Streamable HTTP runner (APP-04 seam)
// ---------------------------------------------------------------------------

namespace
{

/// Reasons the runner reported; shared with the reporter.
struct ReportedErrors
{
  std::mutex mutex;
  std::vector<std::string> messages;
};

auto validatedServerFactory(bool refuse, const std::shared_ptr<std::atomic<int>> &built) -> mcp::server::ServerFactory
{
  return [refuse, built]() -> std::shared_ptr<mcp::server::Server>
  {
    ++*built;
    auto server = mcp::server::Server::create(mcp::server::ServerConfiguration {});
    server->setStartValidator("ui-links",
                              [refuse](const mcp::server::Server &) -> void
                              {
                                if (refuse)
                                {
                                  throw std::runtime_error("tool 'show' links ui://missing, which no resource serves");
                                }
                              });
    return server;
  };
}

}  // namespace

TEST_CASE("Runner start: a refusing start validator stops the start and its reason reaches the error reporter", "[ext][ext_framework][F1-N-100]")
{
  const auto built = std::make_shared<std::atomic<int>>(0);
  const auto reported = std::make_shared<ReportedErrors>();
  mcp::server::StreamableHttpServerRunnerOptions options = runnerOptions();
  options.transportOptions.http.errorReporter = [reported](const mcp::sdk::ErrorEvent &event) -> void
  {
    const std::scoped_lock lock(reported->mutex);
    reported->messages.emplace_back(event.message());
  };

  mcp::server::StreamableHttpServerRunner runner(validatedServerFactory(/*refuse=*/true, built), std::move(options));
  REQUIRE_THROWS_AS(runner.start(), std::runtime_error);
  REQUIRE_FALSE(runner.isRunning());
  REQUIRE(runner.localPort() == 0);
  REQUIRE(built->load() == 1);

  const std::scoped_lock lock(reported->mutex);
  REQUIRE(reported->messages.size() == 1);
  REQUIRE(reported->messages.front().find("ui://missing") != std::string::npos);
}

TEST_CASE("Runner start: a server whose validators pass is started once and serves the first request", "[ext][ext_framework][F1-P-100]")
{
  const auto built = std::make_shared<std::atomic<int>>(0);
  mcp::server::StreamableHttpServerRunner runner(validatedServerFactory(/*refuse=*/false, built), runnerOptions());
  runner.start();
  REQUIRE(runner.isRunning());
  REQUIRE(built->load() == 1);

  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());
  const mcp_http::ServerResponse discover = client.execute(makePost(modernBody(1, "server/discover", JsonValue::object()), "server/discover", std::nullopt));
  REQUIRE(discover.statusCode == 200);
  REQUIRE_FALSE(jsonRpcErrorCode(discover).has_value());
  // The validated server is the one that serves: no second factory call.
  REQUIRE(built->load() == 1);

  runner.stop();
}

// ---------------------------------------------------------------------------
// F1-06 extra routes and OPTIONS
// ---------------------------------------------------------------------------

namespace
{

auto cardRoute(const std::shared_ptr<std::atomic<int>> &hits, std::string_view path, bool beforeAuthorization) -> mcp_http::HttpRoute
{
  mcp_http::HttpRoute route;
  route.path = std::string(path);
  route.servedBeforeAuthorization = beforeAuthorization;
  route.handler = [hits](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
  {
    ++*hits;
    mcp_http::ServerResponse response;
    response.statusCode = 200;
    response.body = R"({"name":"widgets"})";
    mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
    mcp_http::setHeader(response.headers, "Access-Control-Allow-Origin", "*");
    return response;
  };
  route.optionsResponseHeaders = {
    mcp_http::Header {"Access-Control-Allow-Origin", "*"},
    mcp_http::Header {"Access-Control-Allow-Methods", "GET"},
  };
  return route;
}

auto minimalFactory() -> mcp::server::ServerFactory
{
  return []() -> std::shared_ptr<mcp::server::Server> { return mcp::server::Server::create(); };
}

/// Verifier accepting exactly the bearer token "good".
class FixedTokenVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest &request) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    mcp::auth::OAuthTokenVerificationResult result;
    if (request.bearerToken == "good")
    {
      result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
      result.audienceBound = true;
      result.authorizationContext.taskIsolationKey = "tenant";
    }
    return result;
  }
};

auto authorizedServer() -> std::unique_ptr<mcp_http::StreamableHttpServer>
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.endpoint.path = "/mcp";
  mcp::auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = std::make_shared<FixedTokenVerifier>();
  authorization.protectedResourceMetadata.resource = "https://mcp.example.com/mcp";
  authorization.protectedResourceMetadata.authorizationServers = {"https://auth.example.com"};
  options.http.authorization = std::move(authorization);
  return std::make_unique<mcp_http::StreamableHttpServer>(std::move(options));
}

}  // namespace

TEST_CASE("F1-06: a registered route is served next to the MCP endpoint and answers OPTIONS", "[ext][ext_framework][F1-P-060]")
{
  const auto hits = std::make_shared<std::atomic<int>>(0);
  mcp::server::StreamableHttpServerRunnerOptions options = runnerOptions();
  options.routes.push_back(cardRoute(hits, kCardPath, /*beforeAuthorization=*/true));
  mcp::server::StreamableHttpServerRunner runner(minimalFactory(), std::move(options));
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  const mcp_http::ServerResponse card = client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, std::string(kCardPath)));
  REQUIRE(card.statusCode == 200);
  REQUIRE(card.body == R"({"name":"widgets"})");
  REQUIRE(mcp_http::getHeader(card.headers, "Access-Control-Allow-Origin") == std::optional<std::string>("*"));

  // The path match ignores the query string.
  const mcp_http::ServerResponse withQuery = client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, std::string(kCardPath) + "?v=1"));
  REQUIRE(withQuery.statusCode == 200);
  REQUIRE(hits->load() == 2);

  // CORS preflight through the real HTTP runtime.
  const mcp_http::ServerResponse preflight = client.execute(makeRequest(mcp_http::ServerRequestMethod::kOptions, std::string(kCardPath)));
  REQUIRE(preflight.statusCode == 204);
  REQUIRE(mcp_http::getHeader(preflight.headers, "Allow") == std::optional<std::string>("GET, OPTIONS"));
  REQUIRE(mcp_http::getHeader(preflight.headers, "Access-Control-Allow-Methods") == std::optional<std::string>("GET"));
  REQUIRE(hits->load() == 2);

  runner.stop();
}

TEST_CASE("F1-06: unknown paths stay 404, other methods 405, and colliding routes are refused", "[ext][ext_framework][F1-N-060]")
{
  const auto hits = std::make_shared<std::atomic<int>>(0);
  mcp::server::StreamableHttpServerRunnerOptions options = runnerOptions();
  options.routes.push_back(cardRoute(hits, kCardPath, /*beforeAuthorization=*/true));
  mcp::server::StreamableHttpServerRunner runner(minimalFactory(), std::move(options));
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, "/mcp/unknown")).statusCode == 404);
  REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kOptions, "/mcp/unknown")).statusCode == 404);
  REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kGet, std::string(kCardPath) + "/deeper")).statusCode == 404);

  mcp_http::ServerRequest post = makeRequest(mcp_http::ServerRequestMethod::kPost, std::string(kCardPath));
  post.body = "{}";
  mcp_http::setHeader(post.headers, mcp_http::kHeaderContentType, "application/json");
  const mcp_http::ServerResponse postResponse = client.execute(post);
  REQUIRE(postResponse.statusCode == 405);
  REQUIRE(mcp_http::getHeader(postResponse.headers, "Allow") == std::optional<std::string>("GET, OPTIONS"));

  // OPTIONS on the MCP endpoint itself stays unsupported.
  REQUIRE(client.execute(makeRequest(mcp_http::ServerRequestMethod::kOptions, "/mcp")).statusCode == 405);
  REQUIRE(hits->load() == 0);
  runner.stop();

  mcp::server::StreamableHttpServerRunnerOptions colliding = runnerOptions();
  colliding.routes.push_back(cardRoute(hits, "/mcp", /*beforeAuthorization=*/true));
  REQUIRE_THROWS_AS(mcp::server::StreamableHttpServerRunner(minimalFactory(), std::move(colliding)), std::invalid_argument);

  mcp::server::StreamableHttpServerRunnerOptions withQuery = runnerOptions();
  withQuery.routes.push_back(cardRoute(hits, "/mcp/card?x=1", /*beforeAuthorization=*/true));
  REQUIRE_THROWS_AS(mcp::server::StreamableHttpServerRunner(minimalFactory(), std::move(withQuery)), std::invalid_argument);
}

TEST_CASE("F1-06: a route flagged before authorization is served without a token; others pass authorization first", "[ext][ext_framework][F1-P-061]")
{
  const auto publicHits = std::make_shared<std::atomic<int>>(0);
  const auto privateHits = std::make_shared<std::atomic<int>>(0);
  auto server = authorizedServer();
  server->addRoute(cardRoute(publicHits, kCardPath, /*beforeAuthorization=*/true));
  server->addRoute(cardRoute(privateHits, kPrivatePath, /*beforeAuthorization=*/false));

  REQUIRE(server->handleRequest(makeRequest(mcp_http::ServerRequestMethod::kGet, std::string(kCardPath))).statusCode == 200);
  REQUIRE(publicHits->load() == 1);

  mcp_http::ServerRequest authorized = makeRequest(mcp_http::ServerRequestMethod::kGet, std::string(kPrivatePath));
  mcp_http::setHeader(authorized.headers, "Authorization", "Bearer good");
  REQUIRE(server->handleRequest(authorized).statusCode == 200);
  REQUIRE(privateHits->load() == 1);

  // Preflight never carries credentials and is answered for both routes.
  REQUIRE(server->handleRequest(makeRequest(mcp_http::ServerRequestMethod::kOptions, std::string(kPrivatePath))).statusCode == 204);
}

TEST_CASE("F1-06: a route behind authorization refuses a missing or invalid token without running its handler", "[ext][ext_framework][F1-N-061]")
{
  const auto privateHits = std::make_shared<std::atomic<int>>(0);
  auto server = authorizedServer();
  server->addRoute(cardRoute(privateHits, kPrivatePath, /*beforeAuthorization=*/false));

  const mcp_http::ServerResponse anonymous = server->handleRequest(makeRequest(mcp_http::ServerRequestMethod::kGet, std::string(kPrivatePath)));
  REQUIRE(anonymous.statusCode == 401);
  REQUIRE(mcp_http::getHeader(anonymous.headers, "WWW-Authenticate").has_value());

  mcp_http::ServerRequest wrongToken = makeRequest(mcp_http::ServerRequestMethod::kGet, std::string(kPrivatePath));
  mcp_http::setHeader(wrongToken.headers, "Authorization", "Bearer bad");
  REQUIRE(server->handleRequest(wrongToken).statusCode == 401);

  REQUIRE(privateHits->load() == 0);

  // A route cannot shadow the protected resource metadata document.
  REQUIRE_THROWS_AS(server->addRoute(cardRoute(privateHits, "/.well-known/oauth-protected-resource", /*beforeAuthorization=*/true)), std::invalid_argument);
}
