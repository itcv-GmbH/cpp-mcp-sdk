// CRD Server Cards, server side: serving the card next to the Streamable HTTP
// endpoint before authorization (CRD-02), CORS (CRD-03), caching (CRD-04),
// consistency with server/discover at start (CRD-05) and the optional AI
// Catalog (CRD-06).

#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <jsoncons/json.hpp>
#include <mcp/auth/oauth_server_authorization_options.hpp>
#include <mcp/auth/oauth_token_verifier.hpp>
#include <mcp/ext/server_card/all.hpp>
#include <mcp/lifecycle/session/implementation.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>

namespace
{

namespace card = mcp::ext::server_card;
namespace mcp_http = mcp::transport::http;
using Json = jsoncons::json;
using mcp::lifecycle::session::Implementation;

constexpr std::string_view kCardPath = "/mcp/server-card";
constexpr std::string_view kProbeOrigin = "https://conformance-client.example";

auto identity() -> Implementation
{
  return Implementation("com.example/weather", "1.2.0", std::string("Weather"), std::string("Forecasts for any city."));
}

auto serverWith(const Implementation &serverInfo) -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.serverInfo = serverInfo;
  return mcp::server::Server::create(std::move(configuration));
}

auto factoryWith(const Implementation &serverInfo) -> mcp::server::ServerFactory
{
  return [serverInfo]() -> std::shared_ptr<mcp::server::Server> { return serverWith(serverInfo); };
}

auto publicRemote(std::vector<std::string> versions = {"2026-07-28", "2025-11-25"}) -> card::Remote
{
  card::Remote remote;
  remote.url = "https://mcp.example.com/mcp";
  remote.supportedProtocolVersions = std::move(versions);
  return remote;
}

auto cardFor(const Implementation &serverInfo) -> card::ServerCard
{
  return card::ServerCardBuilder(serverInfo).remote(publicRemote()).build();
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

auto request(mcp_http::ServerRequestMethod method, std::string_view path, std::vector<mcp_http::Header> headers = {}) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest result;
  result.method = method;
  result.path = std::string(path);
  result.headers = std::move(headers);
  return result;
}

auto header(const mcp_http::ServerResponse &response, std::string_view name) -> std::optional<std::string>
{
  return mcp_http::getHeader(response.headers, name);
}

/// The error @p action throws, or std::nullopt when it throws nothing.
auto errorOf(const std::function<void()> &action) -> std::optional<card::ServerCardError>
{
  try
  {
    action();
  }
  catch (const card::ServerCardError &error)
  {
    return error;
  }
  return std::nullopt;
}

/// Verifier accepting exactly the bearer token "good".
class FixedTokenVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest &verification) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    mcp::auth::OAuthTokenVerificationResult result;
    if (verification.bearerToken == "good")
    {
      result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
      result.audienceBound = true;
      result.authorizationContext.taskIsolationKey = "tenant";
    }
    return result;
  }
};

auto authorizedTransport(std::string endpointPath = "/mcp") -> std::unique_ptr<mcp_http::StreamableHttpServer>
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.endpoint.path = std::move(endpointPath);
  mcp::auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = std::make_shared<FixedTokenVerifier>();
  authorization.protectedResourceMetadata.resource = "https://mcp.example.com/mcp";
  authorization.protectedResourceMetadata.authorizationServers = {"https://auth.example.com"};
  options.http.authorization = std::move(authorization);
  return std::make_unique<mcp_http::StreamableHttpServer>(std::move(options));
}

auto expectCorsHeaders(const mcp_http::ServerResponse &response) -> void
{
  CHECK(header(response, "Access-Control-Allow-Origin") == std::optional<std::string>("*"));
  CHECK(header(response, "Access-Control-Allow-Methods") == std::optional<std::string>("GET"));
  CHECK(header(response, "Access-Control-Allow-Headers") == std::optional<std::string>("Content-Type, If-None-Match"));
  CHECK(header(response, "Access-Control-Expose-Headers") == std::optional<std::string>("ETag"));
}

}  // namespace

// ---------------------------------------------------------------------------
// CRD-02: GET <endpoint>/server-card before authorization
// ---------------------------------------------------------------------------

TEST_CASE("CRD-02: the card is served at <endpoint>/server-card with its media type and without a token", "[ext][ext_server_card][CRD-P-020]")
{
  const auto mcpServer = serverWith(identity());
  const card::ServerCardPublisher publisher(cardFor(identity()));
  auto transport = authorizedTransport();
  for (mcp_http::HttpRoute &route : publisher.routes(*mcpServer, "/mcp"))
  {
    transport->addRoute(std::move(route));
  }

  const mcp_http::ServerResponse response = transport->handleRequest(request(mcp_http::ServerRequestMethod::kGet, kCardPath));
  REQUIRE(response.statusCode == 200);
  CHECK(header(response, "Content-Type") == std::optional<std::string>(std::string(card::kServerCardMediaType)));
  CHECK(response.body == publisher.card().serialize());
  const card::ServerCard served = card::ServerCard::parse(response.body);
  CHECK(served.name() == "com.example/weather");
  CHECK(served.toJson() == publisher.card().toJson());

  // The suffix is appended to the endpoint path, whatever it is.
  CHECK(publisher.routes(*mcpServer, "/api/v1/mcp/").front().path == "/api/v1/mcp/server-card");
  CHECK(publisher.routes(*mcpServer, "/").front().path == "/server-card");
  CHECK(publisher.routes(*mcpServer, "/mcp").front().servedBeforeAuthorization);
}

TEST_CASE("CRD-02: nothing but GET on the card path is served without a token", "[ext][ext_server_card][CRD-N-020]")
{
  const auto mcpServer = serverWith(identity());
  const card::ServerCardPublisher publisher(cardFor(identity()));
  auto transport = authorizedTransport();
  for (mcp_http::HttpRoute &route : publisher.routes(*mcpServer, "/mcp"))
  {
    transport->addRoute(std::move(route));
  }

  mcp_http::ServerRequest post = request(mcp_http::ServerRequestMethod::kPost, kCardPath, {{"Content-Type", "application/json"}});
  post.body = "{}";
  const mcp_http::ServerResponse postResponse = transport->handleRequest(post);
  CHECK(postResponse.statusCode == 405);
  CHECK(postResponse.body.empty());

  // The card does not live at the domain root or below the card path.
  CHECK(transport->handleRequest(request(mcp_http::ServerRequestMethod::kGet, "/server-card")).statusCode == 404);
  CHECK(transport->handleRequest(request(mcp_http::ServerRequestMethod::kGet, std::string(kCardPath) + "/extra")).statusCode == 404);

  // The MCP endpoint itself still demands a token.
  const mcp_http::ServerResponse endpoint = transport->handleRequest(request(mcp_http::ServerRequestMethod::kGet, "/mcp"));
  CHECK(endpoint.statusCode == 401);
  CHECK(endpoint.body.find("server-card") == std::string::npos);
}

TEST_CASE("CRD-02: a loopback remote is published only when local development is opted in", "[ext][ext_server_card][CRD-P-021]")
{
  const mcp::lifecycle::session::Implementation serverInfo = identity();
  card::Remote local;
  local.url = "http://127.0.0.1:8080/mcp";
  const card::ServerCard localCard = card::ServerCardBuilder(serverInfo).remote(local).build();

  card::ServerCardPublisherOptions options;
  options.allowPrivateAddresses = true;
  const card::ServerCardPublisher publisher(localCard, options);
  const auto mcpServer = serverWith(serverInfo);
  const std::vector<mcp_http::HttpRoute> routes = publisher.routes(*mcpServer, "/mcp");
  REQUIRE(routes.size() == 1);
  const mcp_http::ServerResponse response = routes.front().handler(request(mcp_http::ServerRequestMethod::kGet, kCardPath));
  CHECK(response.statusCode == 200);
  CHECK(card::ServerCard::parse(response.body).remotes().front().url == "http://127.0.0.1:8080/mcp");
}

TEST_CASE("CRD-02: a card carrying credentials or internal addresses is never published", "[ext][ext_server_card][CRD-N-021]")
{
  const std::string secret = "sk-live-0123456789";

  struct Leak
  {
    std::string label;
    std::function<void(card::Remote &)> mutate;
    std::string problem;
  };

  const std::vector<Leak> leaks = {
    {"user information in the URL", [](card::Remote &remote) { remote.url = "https://user:pass@mcp.example.com/mcp"; }, "remotes[0].url: must not carry user information"},
    {"token query parameter",
     [&secret](card::Remote &remote) { remote.url = "https://mcp.example.com/mcp?access_token=" + secret; },
     "remotes[0].url: query parameter \"access_token\""},
    {"private IPv4 address", [](card::Remote &remote) { remote.url = "https://10.0.0.5/mcp"; }, "remotes[0].url: points at a private or local address"},
    {"IPv6 loopback", [](card::Remote &remote) { remote.url = "https://[::1]:8443/mcp"; }, "remotes[0].url: points at a private or local address"},
    {"localhost", [](card::Remote &remote) { remote.url = "http://localhost:3000/mcp"; }, "remotes[0].url: points at an internal host name"},
    {"single-label intranet host", [](card::Remote &remote) { remote.url = "https://intranet/mcp"; }, "remotes[0].url: points at an internal host name"},
    {".internal host", [](card::Remote &remote) { remote.url = "https://mcp.corp.internal/mcp"; }, "remotes[0].url: points at an internal host name"},
    {"literal Authorization header",
     [&secret](card::Remote &remote)
     {
       card::KeyValueInput authorization;
       authorization.name = "Authorization";
       authorization.value = "Bearer " + secret;
       remote.headers = std::vector<card::KeyValueInput> {authorization};
     },
     "remotes[0].headers[0]: a literal Authorization value is a credential"},
    {"secret header with a literal value",
     [&secret](card::Remote &remote)
     {
       card::KeyValueInput apiKey;
       apiKey.name = "X-Tenant-Key";
       apiKey.isSecret = true;
       apiKey.value = secret;
       remote.headers = std::vector<card::KeyValueInput> {apiKey};
     },
     "remotes[0].headers[0]: a secret input must not carry a literal value"},
    {"secret variable with a default",
     [&secret](card::Remote &remote)
     {
       card::Input token;
       token.isSecret = true;
       token.defaultValue = secret;
       remote.variables = std::map<std::string, card::Input> {{"token", token}};
     },
     "remotes[0].variables[\"token\"]: a secret input must not carry a default"},
  };

  for (const Leak &leak : leaks)
  {
    INFO(leak.label);
    card::Remote remote = publicRemote();
    leak.mutate(remote);
    const card::ServerCard leaking = card::ServerCardBuilder(identity()).remote(remote).build();

    const std::optional<card::ServerCardError> error = errorOf([&leaking]() -> void { const card::ServerCardPublisher publisher(leaking); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kDisclosure);
    REQUIRE_FALSE(error->problems().empty());
    CHECK(error->problems().front().rfind(leak.problem, 0) == 0);
    // The refusal never repeats the credential.
    CHECK(std::string(error->what()).find(secret) == std::string::npos);
  }

  // A templated secret is fine: the client supplies the value.
  card::Remote templated = publicRemote();
  card::KeyValueInput authorization;
  authorization.name = "Authorization";
  authorization.isSecret = true;
  authorization.value = "Bearer {token}";
  templated.headers = std::vector<card::KeyValueInput> {authorization};
  CHECK_FALSE(errorOf([&templated]() -> void { const card::ServerCardPublisher publisher(card::ServerCardBuilder(identity()).remote(templated).build()); }).has_value());

  // Internal addresses elsewhere in the card are refused as well.
  const card::ServerCard internalWebsite = card::ServerCardBuilder(identity()).websiteUrl("http://192.168.1.20/docs").build();
  const std::optional<card::ServerCardError> website = errorOf([&internalWebsite]() -> void { const card::ServerCardPublisher publisher(internalWebsite); });
  REQUIRE(website.has_value());
  CHECK(website->problems().front().rfind("websiteUrl: points at a private or local address", 0) == 0);
}

TEST_CASE("CRD-02: credential headers with user-supplied variables and public trailing-dot hosts are published", "[ext][ext_server_card][CRD-P-022]")
{
  card::Remote remote = publicRemote();
  remote.url = "https://mcp.example.com./{path}?region={region}";
  card::Input path;
  path.defaultValue = "mcp";
  card::Input region;
  region.value = "eu";
  remote.variables = std::map<std::string, card::Input> {{"path", path}, {"region", region}};

  card::KeyValueInput authorization;
  authorization.name = "Authorization";
  authorization.value = "Bearer {token}";
  card::Input token;
  token.isRequired = true;
  token.description = "Your API token";
  authorization.variables = std::map<std::string, card::Input> {{"token", token}};
  card::KeyValueInput regionHeader;
  regionHeader.name = "X-Region";
  regionHeader.value = "{region}";
  card::KeyValueInput apiKey;
  apiKey.name = "X-Api-Key";
  apiKey.value = "{key}";
  remote.headers = std::vector<card::KeyValueInput> {authorization, regionHeader, apiKey};

  card::Remote templated = publicRemote();
  templated.url = "{base_url}/mcp?region=eu";

  const card::ServerCard published = card::ServerCardBuilder(identity()).websiteUrl("https://weather.example.com./docs").remote(remote).remote(templated).build();
  const card::ServerCardPublisher publisher(published);
  const auto mcpServer = serverWith(identity());
  const std::vector<mcp_http::HttpRoute> routes = publisher.routes(*mcpServer, "/mcp");
  REQUIRE(routes.size() == 1);
  const mcp_http::ServerResponse response = routes.front().handler(request(mcp_http::ServerRequestMethod::kGet, kCardPath));
  REQUIRE(response.statusCode == 200);
  const card::ServerCard served = card::ServerCard::parse(response.body);
  REQUIRE(served.remotes().size() == 2);
  CHECK(served.remotes()[0].url == "https://mcp.example.com./{path}?region={region}");
  CHECK(served.remotes()[0].headers->front().value == std::optional<std::string>("Bearer {token}"));
  CHECK(served.remotes()[1].url == "{base_url}/mcp?region=eu");
  CHECK(served.websiteUrl() == std::optional<std::string>("https://weather.example.com./docs"));
}

TEST_CASE("CRD-02: credential header variables, templated URL credentials and trailing-dot internal hosts are never published", "[ext][ext_server_card][CRD-N-022]")
{
  const std::string secret = "sk-live-0123456789";

  const auto bearerHeader = [](std::optional<std::map<std::string, card::Input>> variables) -> card::KeyValueInput
  {
    card::KeyValueInput authorization;
    authorization.name = "Authorization";
    authorization.value = "Bearer {token}";
    authorization.variables = std::move(variables);
    return authorization;
  };
  const auto literal = [](std::optional<std::string> defaultValue, std::optional<std::string> value) -> card::Input
  {
    card::Input input;
    input.defaultValue = std::move(defaultValue);
    input.value = std::move(value);
    return input;
  };

  struct Leak
  {
    std::string label;
    std::function<void(card::Remote &)> mutate;
    std::string problem;
  };

  const std::vector<Leak> leaks = {
    {"Authorization variable with a default",
     [&](card::Remote &remote) { remote.headers = std::vector<card::KeyValueInput> {bearerHeader(std::map<std::string, card::Input> {{"token", literal(secret, std::nullopt)}})}; },
     "remotes[0].headers[0].variables[\"token\"]: a variable of a credential header must not carry a default"},
    {"Authorization variable with a literal value",
     [&](card::Remote &remote) { remote.headers = std::vector<card::KeyValueInput> {bearerHeader(std::map<std::string, card::Input> {{"token", literal(std::nullopt, secret)}})}; },
     "remotes[0].headers[0].variables[\"token\"]: a variable of a credential header must not carry a literal value"},
    {"remote-level variable of an API key header",
     [&](card::Remote &remote)
     {
       card::KeyValueInput apiKey;
       apiKey.name = "X-API-Key";
       apiKey.value = "{key}";
       remote.headers = std::vector<card::KeyValueInput> {apiKey};
       remote.variables = std::map<std::string, card::Input> {{"key", literal(secret, std::nullopt)}};
     },
     "remotes[0].variables[\"key\"]: a variable of a credential header must not carry a default"},
    {"variable of a secret header",
     [&](card::Remote &remote)
     {
       card::KeyValueInput tenantKey;
       tenantKey.name = "X-Tenant-Key";
       tenantKey.isSecret = true;
       tenantKey.value = "{k}";
       tenantKey.variables = std::map<std::string, card::Input> {{"k", literal(std::nullopt, secret)}};
       remote.headers = std::vector<card::KeyValueInput> {tenantKey};
     },
     "remotes[0].headers[0].variables[\"k\"]: a variable of a credential header must not carry a literal value"},
    {"credential query on a template-led URL",
     [&](card::Remote &remote) { remote.url = "{base}/mcp?api_key=" + secret; },
     "remotes[0].url: query parameter \"api_key\" carries a credential"},
    {"credential query behind a templated port",
     [&](card::Remote &remote) { remote.url = "https://{tenant}.example.com:{port}/mcp?access_token=" + secret; },
     "remotes[0].url: query parameter \"access_token\" carries a credential"},
    {"localhost with a trailing dot", [](card::Remote &remote) { remote.url = "https://localhost./mcp"; }, "remotes[0].url: points at an internal host name"},
    {".internal host with a trailing dot", [](card::Remote &remote) { remote.url = "https://mcp.corp.internal./mcp"; }, "remotes[0].url: points at an internal host name"},
    {".local host with a trailing dot", [](card::Remote &remote) { remote.url = "https://printer.local./mcp"; }, "remotes[0].url: points at an internal host name"},
    {"single-label host with a trailing dot", [](card::Remote &remote) { remote.url = "https://intranet./mcp"; }, "remotes[0].url: points at an internal host name"},
    {"loopback address with a trailing dot", [](card::Remote &remote) { remote.url = "https://127.0.0.1./mcp"; }, "remotes[0].url: points at a private or local address"},
  };

  for (const Leak &leak : leaks)
  {
    INFO(leak.label);
    card::Remote remote = publicRemote();
    leak.mutate(remote);
    const card::ServerCard leaking = card::ServerCardBuilder(identity()).remote(remote).build();

    std::optional<card::ServerCardPublisher> publisher;
    const std::optional<card::ServerCardError> error = errorOf([&leaking, &publisher]() -> void { publisher.emplace(leaking); });
    REQUIRE(error.has_value());
    CHECK_FALSE(publisher.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kDisclosure);
    REQUIRE_FALSE(error->problems().empty());
    CHECK(error->problems().front().rfind(leak.problem, 0) == 0);
    CHECK(std::string(error->what()).find(secret) == std::string::npos);
  }

  const card::ServerCard internalWebsite = card::ServerCardBuilder(identity()).websiteUrl("http://localhost./docs").build();
  const std::optional<card::ServerCardError> website = errorOf([&internalWebsite]() -> void { const card::ServerCardPublisher publisher(internalWebsite); });
  REQUIRE(website.has_value());
  CHECK(website->problems().front().rfind("websiteUrl: points at an internal host name", 0) == 0);
}

// ---------------------------------------------------------------------------
// CRD-03: CORS
// ---------------------------------------------------------------------------

TEST_CASE("CRD-03: the card response and its OPTIONS preflight carry every CORS header", "[ext][ext_server_card][CRD-P-030]")
{
  mcp::server::StreamableHttpServerRunnerOptions options = runnerOptions();
  const card::ServerCardPublisher publisher(cardFor(identity()));
  publisher.attach(options, factoryWith(identity()));
  mcp::server::StreamableHttpServerRunner runner(factoryWith(identity()), std::move(options));
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  // A browser on an unknown origin may read the card.
  const mcp_http::ServerResponse response =
    client.execute(request(mcp_http::ServerRequestMethod::kGet, kCardPath, {{"Origin", std::string(kProbeOrigin)}, {"Accept", std::string(card::kServerCardMediaType)}}));
  REQUIRE(response.statusCode == 200);
  expectCorsHeaders(response);

  // A browser sending If-None-Match preflights first.
  const mcp_http::ServerResponse preflight =
    client.execute(request(mcp_http::ServerRequestMethod::kOptions,
                           kCardPath,
                           {{"Origin", std::string(kProbeOrigin)}, {"Access-Control-Request-Method", "GET"}, {"Access-Control-Request-Headers", "content-type, if-none-match"}}));
  CHECK(preflight.statusCode >= 200);
  CHECK(preflight.statusCode < 300);
  expectCorsHeaders(preflight);
  CHECK(header(preflight, "Allow") == std::optional<std::string>("GET, OPTIONS"));

  runner.stop();
}

TEST_CASE("CRD-03: the preflight carries no card, and the MCP endpoint gains no CORS headers", "[ext][ext_server_card][CRD-N-030]")
{
  mcp::server::StreamableHttpServerRunnerOptions options = runnerOptions();
  const card::ServerCardPublisher publisher(cardFor(identity()));
  publisher.attach(options, factoryWith(identity()));
  mcp::server::StreamableHttpServerRunner runner(factoryWith(identity()), std::move(options));
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  const mcp_http::ServerResponse preflight = client.execute(request(mcp_http::ServerRequestMethod::kOptions, kCardPath, {{"Origin", std::string(kProbeOrigin)}}));
  CHECK(preflight.body.empty());
  CHECK_FALSE(header(preflight, "ETag").has_value());
  CHECK_FALSE(header(preflight, "Content-Type").has_value());

  const mcp_http::ServerResponse endpointPreflight = client.execute(request(mcp_http::ServerRequestMethod::kOptions, "/mcp", {{"Origin", std::string(kProbeOrigin)}}));
  CHECK(endpointPreflight.statusCode == 405);
  CHECK_FALSE(header(endpointPreflight, "Access-Control-Allow-Origin").has_value());

  const mcp_http::ServerResponse endpointGet = client.execute(request(mcp_http::ServerRequestMethod::kGet, "/mcp", {{"Origin", std::string(kProbeOrigin)}}));
  CHECK_FALSE(header(endpointGet, "Access-Control-Allow-Origin").has_value());

  runner.stop();
}

// ---------------------------------------------------------------------------
// CRD-04: Cache-Control, ETag, 304
// ---------------------------------------------------------------------------

TEST_CASE("CRD-04: responses carry Cache-Control and a strong ETag, and a matching If-None-Match gets 304", "[ext][ext_server_card][CRD-P-040]")
{
  mcp::server::StreamableHttpServerRunnerOptions options = runnerOptions();
  const card::ServerCardPublisher publisher(cardFor(identity()));
  publisher.attach(options, factoryWith(identity()));
  mcp::server::StreamableHttpServerRunner runner(factoryWith(identity()), std::move(options));
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  const mcp_http::ServerResponse first = client.execute(request(mcp_http::ServerRequestMethod::kGet, kCardPath));
  REQUIRE(first.statusCode == 200);
  CHECK(header(first, "Cache-Control") == std::optional<std::string>("public, max-age=3600"));
  const std::optional<std::string> etag = header(first, "ETag");
  REQUIRE(etag.has_value());
  CHECK(*etag == publisher.etag());
  // Strong: quoted, no W/ prefix.
  CHECK(etag->size() > 2);
  CHECK(etag->front() == '"');
  CHECK(etag->back() == '"');

  for (const std::string &validator : {*etag, "W/" + *etag, "\"other\", " + *etag, std::string("*")})
  {
    INFO(validator);
    const mcp_http::ServerResponse revalidated = client.execute(request(mcp_http::ServerRequestMethod::kGet, kCardPath, {{"If-None-Match", validator}}));
    CHECK(revalidated.statusCode == 304);
    CHECK(revalidated.body.empty());
    CHECK(header(revalidated, "ETag") == etag);
    CHECK(header(revalidated, "Cache-Control") == std::optional<std::string>("public, max-age=3600"));
    expectCorsHeaders(revalidated);
  }

  runner.stop();
}

TEST_CASE("CRD-04: a stale or foreign If-None-Match gets the full card, never 304", "[ext][ext_server_card][CRD-N-040]")
{
  const auto mcpServer = serverWith(identity());
  const card::ServerCardPublisher publisher(cardFor(identity()));
  const mcp_http::HttpRoute route = publisher.routes(*mcpServer, "/mcp").front();

  for (const std::string &validator : {std::string("\"deadbeef\""), publisher.etag().substr(1, publisher.etag().size() - 2), std::string("")})
  {
    INFO(validator);
    const mcp_http::ServerResponse response = route.handler(request(mcp_http::ServerRequestMethod::kGet, kCardPath, {{"If-None-Match", validator}}));
    CHECK(response.statusCode == 200);
    CHECK(response.body == publisher.card().serialize());
  }

  // A changed card gets a new tag, so the old one no longer matches.
  const Implementation next("com.example/weather", "1.3.0", std::string("Weather"), std::string("Forecasts for any city."));
  const card::ServerCardPublisher nextPublisher(cardFor(next));
  CHECK(nextPublisher.etag() != publisher.etag());
  const mcp_http::HttpRoute nextRoute = nextPublisher.routes(*serverWith(next), "/mcp").front();
  const mcp_http::ServerResponse changed = nextRoute.handler(request(mcp_http::ServerRequestMethod::kGet, kCardPath, {{"If-None-Match", publisher.etag()}}));
  CHECK(changed.statusCode == 200);
  CHECK(card::ServerCard::parse(changed.body).version() == "1.3.0");
}

// ---------------------------------------------------------------------------
// CRD-05: consistency with server/discover
// ---------------------------------------------------------------------------

TEST_CASE("CRD-05: a card consistent with server/discover is attached and served by the runner", "[ext][ext_server_card][CRD-P-050]")
{
  mcp::server::StreamableHttpServerRunnerOptions options = runnerOptions();
  const card::ServerCardPublisher publisher(cardFor(identity()));
  publisher.attach(options, factoryWith(identity()));
  REQUIRE(options.routes.size() == 1);
  CHECK(options.routes.front().path == kCardPath);

  mcp::server::StreamableHttpServerRunner runner(factoryWith(identity()), std::move(options));
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());
  const mcp_http::ServerResponse response = client.execute(request(mcp_http::ServerRequestMethod::kGet, kCardPath));
  REQUIRE(response.statusCode == 200);
  CHECK(card::ServerCard::parse(response.body).version() == "1.2.0");
  runner.stop();

  // A server name that is not reverse-DNS cannot contradict the card name.
  const Implementation plain("weather-server", "1.2.0", std::string("Weather"), std::string("Forecasts for any city."));
  const card::ServerCard named = card::ServerCardBuilder(plain).name("com.example/weather").remote(publicRemote()).build();
  CHECK_FALSE(errorOf([&named, &plain]() -> void { (void)card::ServerCardPublisher(named).routes(*serverWith(plain), "/mcp"); }).has_value());

  // Protocol versions may be a subset of what server/discover reports.
  const card::ServerCard subset = card::ServerCardBuilder(identity()).remote(publicRemote({"2026-07-28"})).build();
  CHECK(subset.contradictions(identity(), {std::begin(mcp::sdk::kSupportedProtocolVersions), std::end(mcp::sdk::kSupportedProtocolVersions)}).empty());
}

TEST_CASE("CRD-05: a card that contradicts server/discover is rejected at server start", "[ext][ext_server_card][CRD-N-050]")
{
  struct Contradiction
  {
    std::string label;
    Implementation serverInfo;
    card::ServerCard card;
    std::string problem;
  };

  const card::ServerCard consistent = cardFor(identity());
  const std::vector<Contradiction> contradictions = {
    {"name", Implementation("com.example/other", "1.2.0", std::string("Weather"), std::string("Forecasts for any city.")), consistent, "name:"},
    {"version", Implementation("com.example/weather", "1.3.0", std::string("Weather"), std::string("Forecasts for any city.")), consistent, "version:"},
    {"title", Implementation("com.example/weather", "1.2.0", std::string("Climate"), std::string("Forecasts for any city.")), consistent, "title:"},
    {"description", Implementation("com.example/weather", "1.2.0", std::string("Weather"), std::string("Something else.")), consistent, "description:"},
    {"protocol versions", identity(), card::ServerCardBuilder(identity()).remote(publicRemote({"2026-07-28", "2099-01-01"})).build(), "remotes[0].supportedProtocolVersions:"},
  };

  for (const Contradiction &contradiction : contradictions)
  {
    INFO(contradiction.label);
    mcp::server::StreamableHttpServerRunnerOptions options = runnerOptions();
    const card::ServerCardPublisher publisher(contradiction.card);
    const std::optional<card::ServerCardError> error =
      errorOf([&publisher, &options, &contradiction]() -> void { publisher.attach(options, factoryWith(contradiction.serverInfo)); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kContradiction);
    REQUIRE(error->problems().size() == 1);
    CHECK(error->problems().front().rfind(contradiction.problem, 0) == 0);
    // Nothing was attached: the runner never serves the contradicting card.
    CHECK(options.routes.empty());
    CHECK_THROWS_AS(publisher.verifyConsistency(*serverWith(contradiction.serverInfo)), card::ServerCardError);
    CHECK_THROWS_AS(publisher.routes(*serverWith(contradiction.serverInfo), "/mcp"), card::ServerCardError);
  }

  mcp::server::StreamableHttpServerRunnerOptions options = runnerOptions();
  const Implementation newer("com.example/weather", "2.0.0", std::string("Weather"), std::string("Forecasts for any city."));
  CHECK_THROWS_AS(card::ServerCardPublisher(consistent).attach(options, factoryWith(newer)), card::ServerCardError);
  mcp::server::StreamableHttpServerRunner runner(factoryWith(newer), std::move(options));
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());
  const mcp_http::ServerResponse response = client.execute(request(mcp_http::ServerRequestMethod::kGet, kCardPath));
  CHECK(response.statusCode == 404);
  CHECK(response.body.find("com.example/weather") == std::string::npos);
  runner.stop();
}

// ---------------------------------------------------------------------------
// CRD-06: AI Catalog
// ---------------------------------------------------------------------------

TEST_CASE("CRD-06: the AI Catalog at /.well-known/ai-catalog.json lists the card with specVersion 0.9", "[ext][ext_server_card][CRD-P-060]")
{
  card::ServerCardPublisherOptions linked;
  linked.publishAiCatalog = true;
  linked.catalogEntryIdentifier = "urn:air:example.com:mcp:weather";
  linked.catalogCardUrl = "https://mcp.example.com/mcp/server-card";

  mcp::server::StreamableHttpServerRunnerOptions options = runnerOptions();
  const card::ServerCardPublisher publisher(cardFor(identity()), linked);
  publisher.attach(options, factoryWith(identity()));
  REQUIRE(options.routes.size() == 2);
  mcp::server::StreamableHttpServerRunner runner(factoryWith(identity()), std::move(options));
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  const mcp_http::ServerResponse response =
    client.execute(request(mcp_http::ServerRequestMethod::kGet, card::kAiCatalogPath, {{"Accept", std::string(card::kAiCatalogMediaType)}}));
  REQUIRE(response.statusCode == 200);
  CHECK(header(response, "Content-Type") == std::optional<std::string>(std::string(card::kAiCatalogMediaType)));
  expectCorsHeaders(response);
  const std::optional<std::string> etag = header(response, "ETag");
  REQUIRE(etag.has_value());

  const Json catalog = Json::parse(response.body);
  CHECK(catalog["specVersion"].as<std::string>() == "0.9");
  REQUIRE(catalog["entries"].size() == 1);
  const Json &entry = catalog["entries"][0];
  CHECK(entry["identifier"].as<std::string>() == "urn:air:example.com:mcp:weather");
  CHECK(entry["type"].as<std::string>() == card::kServerCardMediaType);
  CHECK(entry["url"].as<std::string>() == "https://mcp.example.com/mcp/server-card");
  CHECK_FALSE(entry.contains("data"));

  const mcp_http::ServerResponse revalidated = client.execute(request(mcp_http::ServerRequestMethod::kGet, card::kAiCatalogPath, {{"If-None-Match", *etag}}));
  CHECK(revalidated.statusCode == 304);
  runner.stop();

  // Without a card URL the entry embeds the card.
  card::ServerCardPublisherOptions inlined;
  inlined.publishAiCatalog = true;
  inlined.catalogEntryIdentifier = "urn:air:example.com:mcp:weather";
  const card::ServerCardPublisher inlinePublisher(cardFor(identity()), inlined);
  const std::vector<mcp_http::HttpRoute> routes = inlinePublisher.routes(*serverWith(identity()), "/mcp");
  REQUIRE(routes.size() == 2);
  CHECK(routes[1].path == card::kAiCatalogPath);
  CHECK(routes[1].servedBeforeAuthorization);
  const Json inlineCatalog = Json::parse(routes[1].handler(request(mcp_http::ServerRequestMethod::kGet, card::kAiCatalogPath)).body);
  CHECK(inlineCatalog["entries"][0]["data"] == inlinePublisher.card().toJson());
  CHECK_FALSE(inlineCatalog["entries"][0].contains("url"));
}

TEST_CASE("CRD-06: no AI Catalog is served unless enabled, and incomplete catalog options are refused", "[ext][ext_server_card][CRD-N-060]")
{
  mcp::server::StreamableHttpServerRunnerOptions options = runnerOptions();
  const card::ServerCardPublisher publisher(cardFor(identity()));
  publisher.attach(options, factoryWith(identity()));
  REQUIRE(options.routes.size() == 1);
  mcp::server::StreamableHttpServerRunner runner(factoryWith(identity()), std::move(options));
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());
  const mcp_http::ServerResponse response = client.execute(request(mcp_http::ServerRequestMethod::kGet, card::kAiCatalogPath));
  CHECK(response.statusCode == 404);
  CHECK(response.body.find("specVersion") == std::string::npos);
  runner.stop();

  card::ServerCardPublisherOptions withoutIdentifier;
  withoutIdentifier.publishAiCatalog = true;
  const std::optional<card::ServerCardError> missing = errorOf([&withoutIdentifier]() -> void { const card::ServerCardPublisher refused(cardFor(identity()), withoutIdentifier); });
  REQUIRE(missing.has_value());
  CHECK(missing->code() == card::ServerCardErrorCode::kInvalidArgument);

  card::ServerCardPublisherOptions badUrl;
  badUrl.publishAiCatalog = true;
  badUrl.catalogEntryIdentifier = "urn:air:example.com:mcp:weather";
  badUrl.catalogCardUrl = "server-card";
  const std::optional<card::ServerCardError> relative = errorOf([&badUrl]() -> void { const card::ServerCardPublisher refused(cardFor(identity()), badUrl); });
  REQUIRE(relative.has_value());
  CHECK(relative->code() == card::ServerCardErrorCode::kInvalidArgument);

  badUrl.catalogCardUrl = "https://10.1.2.3/mcp/server-card";
  const std::optional<card::ServerCardError> internal = errorOf([&badUrl]() -> void { const card::ServerCardPublisher refused(cardFor(identity()), badUrl); });
  REQUIRE(internal.has_value());
  CHECK(internal->code() == card::ServerCardErrorCode::kDisclosure);
}
