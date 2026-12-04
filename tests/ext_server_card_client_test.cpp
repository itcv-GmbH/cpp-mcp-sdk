// CRD Server Cards, client side: fetching, validating, resolving and caching
// cards (CRD-07), the trust rule for extensionsInfo (CRD-08), runtime values
// winning over the card (CRD-09), and a real HTTP round trip between the
// SDK's card client and a card served by the SDK's runner.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/streambuf.hpp>
#include <boost/asio/write.hpp>
#include <catch2/catch_test_macros.hpp>
#include <jsoncons/json.hpp>
#include <mcp/auth/discovery_header.hpp>
#include <mcp/auth/discovery_http_request.hpp>
#include <mcp/auth/discovery_http_response.hpp>
#include <mcp/auth/discovery_http_types.hpp>
#include <mcp/auth/discovery_security_policy.hpp>
#include <mcp/client/discover_result.hpp>
#include <mcp/ext/server_card/all.hpp>
#include <mcp/lifecycle/session/implementation.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>

#ifndef MCP_TEST_SERVER_CARD_FIXTURE_DIR
#  error "MCP_TEST_SERVER_CARD_FIXTURE_DIR must point at ext-server-card/examples/ServerCard"
#endif

namespace
{

namespace card = mcp::ext::server_card;
namespace auth = mcp::auth;
using Json = jsoncons::json;
using mcp::lifecycle::session::Implementation;
using Clock = std::chrono::steady_clock;

constexpr std::string_view kCardUrl = "https://mcp.example.com/mcp/server-card";
constexpr std::string_view kRemoteUrl = "https://mcp.example.com/mcp";
constexpr std::string_view kEventsId = "io.modelcontextprotocol/events";

using Handler = std::function<auth::DiscoveryHttpResponse(const auth::DiscoveryHttpRequest &)>;

/// Scripted web: URL -> handler, and every request the client sent.
struct FakeWeb
{
  std::map<std::string, Handler> routes;
  std::vector<auth::DiscoveryHttpRequest> requests;
};

auto fetcherFor(const std::shared_ptr<FakeWeb> &web) -> auth::DiscoveryHttpFetcher
{
  return [web](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
  {
    web->requests.push_back(request);
    const auto route = web->routes.find(request.url);
    if (route == web->routes.end())
    {
      return auth::DiscoveryHttpResponse {404, {}, "not found"};
    }
    return route->second(request);
  };
}

auto publicDns() -> auth::DiscoveryDnsResolver
{
  return [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
}

auto options(const std::shared_ptr<FakeWeb> &web) -> card::ServerCardClientOptions
{
  card::ServerCardClientOptions result;
  result.httpFetcher = fetcherFor(web);
  result.dnsResolver = publicDns();
  return result;
}

auto ok(std::string body, std::vector<auth::DiscoveryHeader> headers = {}) -> Handler
{
  return [body = std::move(body), headers = std::move(headers)](const auth::DiscoveryHttpRequest &) -> auth::DiscoveryHttpResponse
  { return auth::DiscoveryHttpResponse {200, headers, body}; };
}

auto redirectTo(std::string location) -> Handler
{
  return [location = std::move(location)](const auth::DiscoveryHttpRequest &) -> auth::DiscoveryHttpResponse
  { return auth::DiscoveryHttpResponse {302, {{"Location", location}}, ""}; };
}

auto requestHeader(const auth::DiscoveryHttpRequest &request, std::string_view name) -> std::optional<std::string>
{
  for (const auth::DiscoveryHeader &header : request.headers)
  {
    if (header.name == name)
    {
      return header.value;
    }
  }
  return std::nullopt;
}

auto readFixture(std::string_view relativePath) -> std::string
{
  std::ifstream stream(std::string(MCP_TEST_SERVER_CARD_FIXTURE_DIR) + "/" + std::string(relativePath), std::ios::binary);
  REQUIRE(stream.good());
  std::ostringstream text;
  text << stream.rdbuf();
  return text.str();
}

auto eventsInfo() -> Json
{
  return Json::parse(R"({"webhooks":{"egressIpRanges":["203.0.113.0/24"],"ratio":0.5,"unset":null}})");
}

/// A card whose single remote is @p remoteUrl and carries events extensionsInfo.
auto cardBody(std::string remoteUrl) -> std::string
{
  card::Remote remote;
  remote.url = std::move(remoteUrl);
  remote.supportedProtocolVersions = std::vector<std::string> {"2026-07-28"};
  remote.extensionsInfo = std::map<std::string, Json> {{std::string(kEventsId), eventsInfo()}};
  return card::ServerCardBuilder("com.example/weather", "1.2.0", "Forecasts for any city.").remote(remote).build().serialize();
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

auto variables(std::map<std::string, std::string> values) -> card::RemoteInputValues
{
  card::RemoteInputValues result;
  result.variables = std::move(values);
  return result;
}

/// An AI Catalog whose entries are @p entries (JSON objects), as text.
auto catalogText(const std::vector<Json> &entries) -> std::string
{
  Json catalog = Json::object();
  catalog["specVersion"] = "0.9";
  catalog["entries"] = Json::array();
  for (const Json &entry : entries)
  {
    catalog["entries"].push_back(entry);
  }
  std::string text;
  catalog.dump(text);
  return text;
}

auto urlEntry(const std::string &identifier, const std::string &url) -> Json
{
  Json entry = Json::object();
  entry["identifier"] = identifier;
  entry["type"] = std::string(card::kServerCardMediaType);
  entry["url"] = url;
  return entry;
}

auto requestedUrls(const FakeWeb &web) -> std::vector<std::string>
{
  std::vector<std::string> urls;
  for (const auth::DiscoveryHttpRequest &request : web.requests)
  {
    urls.push_back(request.url);
  }
  return urls;
}

}  // namespace

// ---------------------------------------------------------------------------
// CRD-07: fetch, validate, resolve, cache
// ---------------------------------------------------------------------------

TEST_CASE("CRD-07: fetch asks for the card media type and returns the validated card with its provenance", "[ext][ext_server_card][CRD-P-070]")
{
  const auto web = std::make_shared<FakeWeb>();
  web->routes[std::string(kCardUrl)] = ok(cardBody(std::string(kRemoteUrl)), {{"ETag", "\"v1\""}, {"Content-Type", std::string(card::kServerCardMediaType)}});
  card::ServerCardClient client(options(web));

  const card::RetrievedServerCard retrieved = client.fetch(std::string(kCardUrl));
  REQUIRE(web->requests.size() == 1);
  CHECK(web->requests.front().method == "GET");
  CHECK(requestHeader(web->requests.front(), "Accept") == std::optional<std::string>(std::string(card::kServerCardMediaType)));
  CHECK_FALSE(requestHeader(web->requests.front(), "If-None-Match").has_value());

  CHECK(retrieved.card().name() == "com.example/weather");
  CHECK(retrieved.card().remotes().front().url == kRemoteUrl);
  CHECK(retrieved.urlChain() == std::vector<std::string> {std::string(kCardUrl)});
  CHECK(retrieved.retrievedFrom() == std::optional<std::string>(std::string(kCardUrl)));
  CHECK(retrieved.etag() == std::optional<std::string>("\"v1\""));
  CHECK_FALSE(retrieved.fromInlineCatalogEntry());
  CHECK_FALSE(retrieved.catalogUrl().has_value());

  // The reserved location of a Streamable HTTP endpoint.
  CHECK(card::ServerCardClient::serverCardUrl("https://mcp.example.com/mcp") == "https://mcp.example.com/mcp/server-card");
  CHECK(card::ServerCardClient::serverCardUrl("https://mcp.example.com/mcp/?session=1#frag") == "https://mcp.example.com/mcp/server-card");
  CHECK(card::ServerCardClient::serverCardUrl("https://mcp.example.com") == "https://mcp.example.com/server-card");
  CHECK(card::ServerCardClient::serverCardUrl("https://MCP.Example.com:8443/api/mcp") == "https://mcp.example.com:8443/api/mcp/server-card");
}

TEST_CASE("CRD-07: remote URL templates, variables and headers resolve from defaults, pre-set values and supplied inputs", "[ext][ext_server_card][CRD-P-071]")
{
  const card::ServerCard templated = card::ServerCard::parse(readFixture("valid/templated-remote.json"));
  const card::Remote &remote = templated.remotes().front();

  const card::ResolvedRemote withDefault = card::resolveRemote(remote, variables({{"token", "abc123"}}));
  CHECK(withDefault.type == card::RemoteType::kStreamableHttp);
  CHECK(withDefault.url == "https://default.example.com/mcp");
  REQUIRE(withDefault.headers.size() == 1);
  CHECK(withDefault.headers.front().name == "Authorization");
  CHECK(withDefault.headers.front().value == "Bearer abc123");
  CHECK(withDefault.supportedProtocolVersions == std::optional<std::vector<std::string>>({"2025-06-18", "2025-11-25"}));

  CHECK(card::resolveRemote(remote, variables({{"token", "abc123"}, {"tenant", "acme"}})).url == "https://acme.example.com/mcp");

  card::Remote custom;
  custom.url = "https://{region}.example.com/{path}";
  card::Input region;
  region.choices = std::vector<std::string> {"eu", "us"};
  region.defaultValue = "eu";
  card::Input path;
  path.value = "mcp";
  custom.variables = std::map<std::string, card::Input> {{"region", region}, {"path", path}};

  card::KeyValueInput regionHeader;
  regionHeader.name = "X-Region";
  regionHeader.choices = std::vector<std::string> {"eu", "us"};
  card::KeyValueInput debugHeader;
  debugHeader.name = "X-Debug";
  debugHeader.format = "boolean";
  debugHeader.defaultValue = "false";
  card::KeyValueInput optionalHeader;
  optionalHeader.name = "X-Optional";
  card::KeyValueInput traceHeader;
  traceHeader.name = "X-Trace";
  traceHeader.value = "trace-{id}";
  card::Input traceId;
  traceId.defaultValue = "0";
  traceHeader.variables = std::map<std::string, card::Input> {{"id", traceId}};
  custom.headers = std::vector<card::KeyValueInput> {regionHeader, debugHeader, optionalHeader, traceHeader};

  card::RemoteInputValues values = variables({{"region", "us"}, {"path", "ignored"}});
  values.headers = {{"x-region", "us"}};
  const card::ResolvedRemote resolved = card::resolveRemote(custom, values);
  // The pre-set `path` value wins over the supplied one.
  CHECK(resolved.url == "https://us.example.com/mcp");
  REQUIRE(resolved.headers.size() == 3);
  CHECK(resolved.headers[0].name == "X-Region");
  CHECK(resolved.headers[0].value == "us");
  CHECK(resolved.headers[1].name == "X-Debug");
  CHECK(resolved.headers[1].value == "false");
  CHECK(resolved.headers[2].name == "X-Trace");
  CHECK(resolved.headers[2].value == "trace-0");
}

TEST_CASE("CRD-07: unresolvable or unsafe inputs are refused without echoing their values", "[ext][ext_server_card][CRD-N-071]")
{
  const card::ServerCard templated = card::ServerCard::parse(readFixture("valid/templated-remote.json"));
  const card::Remote &remote = templated.remotes().front();

  const std::optional<card::ServerCardError> noToken = errorOf([&remote]() -> void { (void)card::resolveRemote(remote, {}); });
  REQUIRE(noToken.has_value());
  CHECK(noToken->code() == card::ServerCardErrorCode::kUnresolvedInput);
  CHECK(std::string(noToken->what()).find("variable token") != std::string::npos);

  const std::string secret = "s3cr3t-token-value";
  const std::optional<card::ServerCardError> badTenant =
    errorOf([&remote, &secret]() -> void { (void)card::resolveRemote(remote, variables({{"token", secret}, {"tenant", "bad tenant"}})); });
  REQUIRE(badTenant.has_value());
  CHECK(badTenant->code() == card::ServerCardErrorCode::kUnresolvedInput);
  CHECK(std::string(badTenant->what()).find(secret) == std::string::npos);
  CHECK(std::string(badTenant->what()).find("bad tenant") == std::string::npos);

  card::Remote custom;
  custom.url = "https://{region}.example.com/mcp";
  card::Input region;
  region.choices = std::vector<std::string> {"eu", "us"};
  custom.variables = std::map<std::string, card::Input> {{"region", region}};
  card::KeyValueInput note;
  note.name = "X-Note";
  card::KeyValueInput debug;
  debug.name = "X-Debug";
  debug.format = "boolean";
  card::KeyValueInput required;
  required.name = "X-Required";
  required.isRequired = true;
  custom.headers = std::vector<card::KeyValueInput> {note, debug, required};

  const auto refusal = [&custom](card::RemoteInputValues values) -> std::string
  {
    const std::optional<card::ServerCardError> error = errorOf([&custom, &values]() -> void { (void)card::resolveRemote(custom, values); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kUnresolvedInput);
    return error->what();
  };

  CHECK(refusal(variables({{"region", "mars"}})).find("not one of the allowed choices") != std::string::npos);

  card::RemoteInputValues injection = variables({{"region", "eu"}});
  injection.headers = {{"X-Note", "ok\r\nInjected: 1"}, {"X-Debug", "true"}, {"X-Required", "x"}};
  const std::string injected = refusal(injection);
  CHECK(injected.find("control characters") != std::string::npos);
  CHECK(injected.find("Injected") == std::string::npos);

  card::RemoteInputValues badFormat = variables({{"region", "eu"}});
  badFormat.headers = {{"X-Debug", "maybe"}, {"X-Required", "x"}};
  CHECK(refusal(badFormat).find("does not match format boolean") != std::string::npos);

  CHECK(refusal(variables({{"region", "eu"}})).find("header X-Required: required") != std::string::npos);

  card::Remote leading;
  leading.url = "{base}/mcp";
  CHECK_THROWS_AS(card::resolveRemote(leading, variables({{"base", "ftp://files.example.com"}})), card::ServerCardError);
}

TEST_CASE("CRD-07: a fresh card is reused without a request and a stale one is revalidated with If-None-Match", "[ext][ext_server_card][CRD-P-072]")
{
  const auto web = std::make_shared<FakeWeb>();
  const std::string body = cardBody(std::string(kRemoteUrl));
  web->routes[std::string(kCardUrl)] = [body](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
  {
    const std::vector<auth::DiscoveryHeader> headers {{"ETag", "\"v1\""}, {"Cache-Control", "public, max-age=60"}};
    if (requestHeader(request, "If-None-Match") == std::optional<std::string>("\"v1\""))
    {
      return auth::DiscoveryHttpResponse {304, headers, ""};
    }
    return auth::DiscoveryHttpResponse {200, headers, body};
  };
  const auto now = std::make_shared<Clock::time_point>(Clock::time_point {} + std::chrono::hours(1));
  card::ServerCardClientOptions clientOptions = options(web);
  clientOptions.clock = [now]() -> Clock::time_point { return *now; };
  card::ServerCardClient client(std::move(clientOptions));

  const card::RetrievedServerCard first = client.fetch(std::string(kCardUrl));
  REQUIRE(web->requests.size() == 1);

  *now += std::chrono::seconds(30);
  const card::RetrievedServerCard fresh = client.fetch(std::string(kCardUrl));
  CHECK(web->requests.size() == 1);
  CHECK(fresh.card().toJson() == first.card().toJson());

  *now += std::chrono::seconds(31);
  const card::RetrievedServerCard revalidated = client.fetch(std::string(kCardUrl));
  REQUIRE(web->requests.size() == 2);
  CHECK(requestHeader(web->requests[1], "If-None-Match") == std::optional<std::string>("\"v1\""));
  CHECK(requestHeader(web->requests[1], "Accept") == std::optional<std::string>(std::string(card::kServerCardMediaType)));
  CHECK(revalidated.card().toJson() == first.card().toJson());
  CHECK(revalidated.etag() == std::optional<std::string>("\"v1\""));

  // The 304 renewed the freshness lifetime.
  (void)client.fetch(std::string(kCardUrl));
  CHECK(web->requests.size() == 2);
}

TEST_CASE("CRD-07: no-store is never cached, no-cache always revalidates, and a card without validators is refetched", "[ext][ext_server_card][CRD-N-072]")
{
  const auto web = std::make_shared<FakeWeb>();
  const std::string body = cardBody(std::string(kRemoteUrl));
  web->routes["https://mcp.example.com/no-store"] = ok(body, {{"ETag", "\"v1\""}, {"Cache-Control", "no-store"}});
  web->routes["https://mcp.example.com/plain"] = ok(body);
  web->routes["https://mcp.example.com/no-cache"] = [body](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
  {
    const std::vector<auth::DiscoveryHeader> headers {{"ETag", "\"v2\""}, {"Cache-Control", "no-cache, max-age=600"}};
    if (requestHeader(request, "If-None-Match").has_value())
    {
      return auth::DiscoveryHttpResponse {304, headers, ""};
    }
    return auth::DiscoveryHttpResponse {200, headers, body};
  };
  card::ServerCardClient client(options(web));

  for (const std::string url : {"https://mcp.example.com/no-store", "https://mcp.example.com/plain"})
  {
    INFO(url);
    web->requests.clear();
    (void)client.fetch(url);
    (void)client.fetch(url);
    REQUIRE(web->requests.size() == 2);
    CHECK_FALSE(requestHeader(web->requests[1], "If-None-Match").has_value());
  }

  web->requests.clear();
  (void)client.fetch("https://mcp.example.com/no-cache");
  const card::RetrievedServerCard again = client.fetch("https://mcp.example.com/no-cache");
  REQUIRE(web->requests.size() == 2);
  CHECK(requestHeader(web->requests[1], "If-None-Match") == std::optional<std::string>("\"v2\""));
  CHECK(again.card().name() == "com.example/weather");
}

TEST_CASE("CRD-07: an invalid card, an error status or an oversized body yields no card and nothing is cached", "[ext][ext_server_card][CRD-N-070]")
{
  const auto web = std::make_shared<FakeWeb>();
  Json missingName = Json::parse(cardBody(std::string(kRemoteUrl)));
  missingName.erase("name");
  std::string invalidBody;
  missingName.dump(invalidBody);
  web->routes["https://mcp.example.com/invalid"] = ok(invalidBody, {{"ETag", "\"x\""}, {"Cache-Control", "max-age=600"}});
  web->routes["https://mcp.example.com/html"] = ok("<html>login</html>");
  web->routes["https://mcp.example.com/error"] = [](const auth::DiscoveryHttpRequest &) -> auth::DiscoveryHttpResponse { return {500, {}, "oops"}; };
  web->routes["https://mcp.example.com/large"] = ok(cardBody(std::string(kRemoteUrl)));
  web->routes["https://mcp.example.com/unsolicited"] = [](const auth::DiscoveryHttpRequest &) -> auth::DiscoveryHttpResponse { return {304, {}, ""}; };

  card::ServerCardClientOptions clientOptions = options(web);
  clientOptions.maxDocumentBytes = 64;
  card::ServerCardClient small(std::move(clientOptions));
  card::ServerCardClient client(options(web));

  const std::vector<std::pair<std::string, card::ServerCardErrorCode>> failures = {
    {"https://mcp.example.com/invalid", card::ServerCardErrorCode::kInvalidDocument},
    {"https://mcp.example.com/html", card::ServerCardErrorCode::kInvalidDocument},
    {"https://mcp.example.com/error", card::ServerCardErrorCode::kHttpFailure},
    {"https://mcp.example.com/unsolicited", card::ServerCardErrorCode::kHttpFailure},
  };
  for (const auto &failure : failures)
  {
    const std::string &url = failure.first;
    INFO(url);
    const std::optional<card::ServerCardError> error = errorOf([&client, &url]() -> void { (void)client.fetch(url); });
    REQUIRE(error.has_value());
    CHECK(error->code() == failure.second);
  }

  const std::optional<card::ServerCardError> oversized = errorOf([&small]() -> void { (void)small.fetch("https://mcp.example.com/large"); });
  REQUIRE(oversized.has_value());
  CHECK(oversized->code() == card::ServerCardErrorCode::kHttpFailure);

  // The invalid card was not cached despite its max-age: a retry asks again.
  web->requests.clear();
  CHECK_THROWS_AS(client.fetch("https://mcp.example.com/invalid"), card::ServerCardError);
  CHECK(web->requests.size() == 1);
  CHECK_FALSE(requestHeader(web->requests.front(), "If-None-Match").has_value());
}

TEST_CASE("CRD-07: the security policy refuses plain HTTP, private addresses and unsafe redirects before requesting them", "[ext][ext_server_card][CRD-N-073]")
{
  const auto web = std::make_shared<FakeWeb>();
  const std::string body = cardBody(std::string(kRemoteUrl));
  web->routes["https://mcp.example.com/to-cdn"] = redirectTo("https://cdn.example.net/card");
  web->routes["https://mcp.example.com/to-http"] = redirectTo("http://mcp.example.com/card");
  web->routes["https://mcp.example.com/loop"] = redirectTo("/loop");
  web->routes["https://mcp.example.com/no-location"] = [](const auth::DiscoveryHttpRequest &) -> auth::DiscoveryHttpResponse { return {302, {}, ""}; };
  web->routes["https://cdn.example.net/card"] = ok(body);
  web->routes["http://mcp.example.com/card"] = ok(body);
  card::ServerCardClient client(options(web));

  for (const std::string url : {"http://mcp.example.com/mcp/server-card",
                                "https://127.0.0.1/mcp/server-card",
                                "https://localhost/mcp/server-card",
                                "https://api.localhost/mcp/server-card",
                                "https://[fd00::1]/mcp/server-card",
                                "https://169.254.169.254/latest/meta-data"})
  {
    INFO(url);
    web->requests.clear();
    const std::optional<card::ServerCardError> error = errorOf([&client, &url]() -> void { (void)client.fetch(url); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kSecurityPolicy);
    CHECK(web->requests.empty());
  }

  card::ServerCardClientOptions privateDns = options(web);
  privateDns.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34", "10.1.2.3"}; };
  card::ServerCardClient rebinding(std::move(privateDns));
  web->requests.clear();
  CHECK_THROWS_AS(rebinding.fetch(std::string(kCardUrl)), card::ServerCardError);
  CHECK(web->requests.empty());

  for (const std::string url : {"https://mcp.example.com/to-cdn", "https://mcp.example.com/to-http"})
  {
    INFO(url);
    web->requests.clear();
    const std::optional<card::ServerCardError> error = errorOf([&client, &url]() -> void { (void)client.fetch(url); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kSecurityPolicy);
    // The redirect target was never requested.
    CHECK(web->requests.size() == 1);
  }

  web->requests.clear();
  const std::optional<card::ServerCardError> loop = errorOf([&client]() -> void { (void)client.fetch("https://mcp.example.com/loop"); });
  REQUIRE(loop.has_value());
  CHECK(loop->code() == card::ServerCardErrorCode::kSecurityPolicy);
  CHECK(web->requests.size() == auth::DiscoverySecurityPolicy {}.maxRedirects + 1);

  const std::optional<card::ServerCardError> noLocation = errorOf([&client]() -> void { (void)client.fetch("https://mcp.example.com/no-location"); });
  REQUIRE(noLocation.has_value());
  CHECK(noLocation->code() == card::ServerCardErrorCode::kHttpFailure);
}

TEST_CASE("CRD-07: an AI Catalog yields its url and inline Server Card entries and ignores other artifact types", "[ext][ext_server_card][CRD-P-074]")
{
  const auto web = std::make_shared<FakeWeb>();
  const std::string body = cardBody(std::string(kRemoteUrl));
  Json catalog = Json::parse(R"({
    "specVersion": "0.9",
    "host": {"displayName": "Example"},
    "entries": [
      {"identifier": "urn:air:example.com:mcp:weather", "type": "application/mcp-server-card+json", "url": "https://mcp.example.com/mcp/server-card"},
      {"identifier": "urn:air:example.com:mcp:inline", "type": "application/mcp-server-card+json", "data": {}},
      {"identifier": "urn:air:example.com:research:a2a", "type": "application/a2a-agent-card+json", "url": "https://agents.example.com/research"}
    ]
  })");
  catalog["entries"][1]["data"] = Json::parse(body);
  std::string catalogText;
  catalog.dump(catalogText);
  web->routes["https://example.com/.well-known/ai-catalog.json"] = ok(catalogText, {{"Content-Type", std::string(card::kAiCatalogMediaType)}});
  web->routes[std::string(kCardUrl)] = ok(body);
  web->routes["https://older.example.com/catalog.json"] = ok(
    R"({"specVersion":"1.0","entries":[{"identifier":"urn:air:older.example.com:mcp:weather","type":"application/mcp-server-card+json","url":"https://mcp.example.com/mcp/server-card"}]})");
  card::ServerCardClient client(options(web));

  const card::CatalogDiscoveryResult result = client.discoverDomain("example.com");
  CHECK(result.problems.empty());
  REQUIRE(web->requests.size() == 2);
  CHECK(web->requests[0].url == "https://example.com/.well-known/ai-catalog.json");
  CHECK(requestHeader(web->requests[0], "Accept") == std::optional<std::string>(std::string(card::kAiCatalogMediaType)));
  CHECK(web->requests[1].url == kCardUrl);

  REQUIRE(result.cards.size() == 2);
  const card::RetrievedServerCard &linked = result.cards[0];
  CHECK(linked.catalogUrl() == std::optional<std::string>("https://example.com/.well-known/ai-catalog.json"));
  CHECK(linked.catalogEntryIdentifier() == std::optional<std::string>("urn:air:example.com:mcp:weather"));
  CHECK_FALSE(linked.fromInlineCatalogEntry());
  CHECK(linked.retrievedFrom() == std::optional<std::string>(std::string(kCardUrl)));

  const card::RetrievedServerCard &embedded = result.cards[1];
  CHECK(embedded.fromInlineCatalogEntry());
  CHECK(embedded.catalogEntryIdentifier() == std::optional<std::string>("urn:air:example.com:mcp:inline"));
  CHECK(embedded.urlChain().empty());
  CHECK_FALSE(embedded.retrievedFrom().has_value());
  CHECK(embedded.card().name() == "com.example/weather");

  // "1.0" is what producers wrote before AI Catalog 0.9.
  const card::CatalogDiscoveryResult older = client.discoverCatalog("https://older.example.com/catalog.json");
  CHECK(older.problems.empty());
  CHECK(older.cards.size() == 1);
}

TEST_CASE("CRD-07: an unusable AI Catalog or entry yields no card", "[ext][ext_server_card][CRD-N-074]")
{
  const auto web = std::make_shared<FakeWeb>();
  const std::string body = cardBody(std::string(kRemoteUrl));
  web->routes["https://future.example.com/catalog.json"] = ok(
    R"({"specVersion":"2.0","entries":[{"identifier":"urn:air:future.example.com:mcp:x","type":"application/mcp-server-card+json","url":"https://mcp.example.com/mcp/server-card"}]})");
  web->routes["https://broken.example.com/catalog.json"] = ok(R"({"specVersion":"0.9"})");
  web->routes[std::string(kCardUrl)] = ok(body);
  web->routes["https://mcp.example.com/fails"] = [](const auth::DiscoveryHttpRequest &) -> auth::DiscoveryHttpResponse { return {500, {}, ""}; };

  Json invalidInline = Json::parse(body);
  invalidInline.erase("$schema");
  Json catalog = Json::parse(R"({"specVersion":"0.9","entries":[
    {"identifier":"urn:air:example.com:mcp:both","type":"application/mcp-server-card+json","url":"https://mcp.example.com/mcp/server-card","data":{}},
    {"type":"application/mcp-server-card+json","url":"https://mcp.example.com/mcp/server-card"},
    {"identifier":"urn:air:example.com:mcp:invalid","type":"application/mcp-server-card+json","data":{}},
    {"identifier":"urn:air:example.com:mcp:fails","type":"application/mcp-server-card+json","url":"https://mcp.example.com/fails"}
  ]})");
  catalog["entries"][2]["data"] = invalidInline;
  std::string catalogText;
  catalog.dump(catalogText);
  web->routes["https://example.com/catalog.json"] = ok(catalogText);
  card::ServerCardClient client(options(web));

  for (const std::string url : {"https://future.example.com/catalog.json", "https://broken.example.com/catalog.json"})
  {
    INFO(url);
    web->requests.clear();
    const std::optional<card::ServerCardError> error = errorOf([&client, &url]() -> void { (void)client.discoverCatalog(url); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kInvalidDocument);
    // No entry of an unusable catalog is followed.
    CHECK(web->requests.size() == 1);
  }

  web->requests.clear();
  const card::CatalogDiscoveryResult result = client.discoverCatalog("https://example.com/catalog.json");
  CHECK(result.cards.empty());
  REQUIRE(result.problems.size() == 4);
  CHECK(result.problems[0].rfind("entries[0]: exactly one of url or data", 0) == 0);
  CHECK(result.problems[1].rfind("entries[1]: identifier is required", 0) == 0);
  CHECK(result.problems[2].find("$schema") != std::string::npos);
  CHECK(result.problems[3].rfind("entries[3] (urn:air:example.com:mcp:fails)", 0) == 0);
  // Only the catalog and the failing url entry were requested.
  REQUIRE(web->requests.size() == 2);
  CHECK(web->requests[1].url == "https://mcp.example.com/fails");

  web->requests.clear();
  CHECK_THROWS_AS(client.discoverDomain("example.com/evil"), card::ServerCardError);
  CHECK(web->requests.empty());
}

TEST_CASE("CRD-07: header names that are RFC 9110 tokens resolve unchanged, from a fetched card too", "[ext][ext_server_card][CRD-P-076]")
{
  card::Remote remote;
  remote.url = std::string(kRemoteUrl);
  card::KeyValueInput apiKey;
  apiKey.name = "X-Api-Key";
  apiKey.isSecret = true;
  card::KeyValueInput tenant;
  tenant.name = "x_tenant.v2";
  tenant.value = "acme";
  card::KeyValueInput language;
  language.name = "Accept-Language";
  language.defaultValue = "en";
  remote.headers = std::vector<card::KeyValueInput> {apiKey, tenant, language};

  card::RemoteInputValues values;
  values.headers = {{"x-api-key", "k-1"}};
  const card::ResolvedRemote resolved = card::resolveRemote(remote, values);
  REQUIRE(resolved.headers.size() == 3);
  CHECK(resolved.headers[0].name == "X-Api-Key");
  CHECK(resolved.headers[0].value == "k-1");
  CHECK(resolved.headers[1].name == "x_tenant.v2");
  CHECK(resolved.headers[1].value == "acme");
  CHECK(resolved.headers[2].name == "Accept-Language");
  CHECK(resolved.headers[2].value == "en");

  const auto web = std::make_shared<FakeWeb>();
  web->routes[std::string(kCardUrl)] = ok(card::ServerCardBuilder("com.example/weather", "1.2.0", "Forecasts.").remote(remote).build().serialize());
  card::ServerCardClient client(options(web));
  const card::RetrievedServerCard fetched = client.fetch(std::string(kCardUrl));
  const card::ResolvedRemote fromWire = card::resolveRemote(fetched.card().remotes().front(), values);
  REQUIRE(fromWire.headers.size() == 3);
  CHECK(fromWire.headers[1].name == "x_tenant.v2");
}

TEST_CASE("CRD-07: a remote's hop-by-hop, framing or non-token header names are never resolved into headers", "[ext][ext_server_card][CRD-N-076]")
{
  for (const std::string name :
       {"Connection", "keep-alive", "Proxy-Connection", "TE", "Trailer", "Transfer-Encoding", "Upgrade", "Content-Length", "HOST", "X-A\r\nInjected: 1", "X Bad", ""})
  {
    INFO(name);
    card::Remote remote;
    remote.url = std::string(kRemoteUrl);
    card::KeyValueInput header;
    header.name = name;
    header.value = "1";
    remote.headers = std::vector<card::KeyValueInput> {header};

    std::optional<card::ResolvedRemote> resolved;
    const std::optional<card::ServerCardError> error = errorOf([&remote, &resolved]() -> void { resolved = card::resolveRemote(remote, {}); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kInvalidDocument);
    CHECK_FALSE(resolved.has_value());
    CHECK(std::string(error->what()).find("Injected") == std::string::npos);
  }

  // A value the caller supplies for a forbidden header is refused as well.
  card::Remote supplied;
  supplied.url = std::string(kRemoteUrl);
  card::KeyValueInput host;
  host.name = "Host";
  supplied.headers = std::vector<card::KeyValueInput> {host};
  card::RemoteInputValues values;
  values.headers = {{"Host", "internal.example"}};
  const std::optional<card::ServerCardError> hostError = errorOf([&supplied, &values]() -> void { (void)card::resolveRemote(supplied, values); });
  REQUIRE(hostError.has_value());
  CHECK(hostError->code() == card::ServerCardErrorCode::kInvalidDocument);

  // A fetched card declaring a CRLF in a header name is not returned at all;
  // one declaring Content-Length is returned, but never resolves.
  Json injected = Json::parse(cardBody(std::string(kRemoteUrl)));
  injected["remotes"][0]["headers"] = Json::parse(R"([{"name":"X-A\r\nInjected: 1","value":"1"}])");
  std::string injectedBody;
  injected.dump(injectedBody);
  Json framing = Json::parse(cardBody(std::string(kRemoteUrl)));
  framing["remotes"][0]["headers"] = Json::parse(R"([{"name":"Content-Length","value":"0"}])");
  std::string framingBody;
  framing.dump(framingBody);

  const auto web = std::make_shared<FakeWeb>();
  web->routes["https://mcp.example.com/injected"] = ok(injectedBody);
  web->routes["https://mcp.example.com/framing"] = ok(framingBody);
  card::ServerCardClient client(options(web));

  std::optional<card::RetrievedServerCard> injectedCard;
  const std::optional<card::ServerCardError> invalid = errorOf([&client, &injectedCard]() -> void { injectedCard = client.fetch("https://mcp.example.com/injected"); });
  REQUIRE(invalid.has_value());
  CHECK(invalid->code() == card::ServerCardErrorCode::kInvalidDocument);
  CHECK_FALSE(injectedCard.has_value());

  const card::RetrievedServerCard framingCard = client.fetch("https://mcp.example.com/framing");
  std::optional<card::ResolvedRemote> framingRemote;
  const std::optional<card::ServerCardError> refused =
    errorOf([&framingCard, &framingRemote]() -> void { framingRemote = card::resolveRemote(framingCard.card().remotes().front(), {}); });
  REQUIRE(refused.has_value());
  CHECK(refused->code() == card::ServerCardErrorCode::kInvalidDocument);
  CHECK_FALSE(framingRemote.has_value());
}

TEST_CASE("CRD-07: allowLoopbackHttp fetches a card over plain HTTP from a loopback host", "[ext][ext_server_card][CRD-P-077]")
{
  const auto web = std::make_shared<FakeWeb>();
  const std::string body = cardBody(std::string(kRemoteUrl));
  const std::vector<std::string> urls = {"http://127.0.0.1:8080/mcp/server-card", "http://localhost:8080/mcp/server-card", "http://[::1]:8080/mcp/server-card"};
  for (const std::string &url : urls)
  {
    web->routes[url] = ok(body);
  }
  web->routes["http://127.0.0.1:8080/moved"] = redirectTo("/mcp/server-card");

  card::ServerCardClientOptions clientOptions = options(web);
  clientOptions.securityPolicy.allowLoopbackHttp = true;
  REQUIRE(clientOptions.securityPolicy.requireHttps);
  REQUIRE_FALSE(clientOptions.securityPolicy.allowPrivateAndLocalAddresses);
  card::ServerCardClient client(std::move(clientOptions));

  for (const std::string &url : urls)
  {
    INFO(url);
    web->requests.clear();
    const card::RetrievedServerCard retrieved = client.fetch(url);
    REQUIRE(web->requests.size() == 1);
    CHECK(web->requests.front().url == url);
    CHECK(retrieved.card().name() == "com.example/weather");
    // Plain HTTP: extensionsInfo is still never trusted.
    CHECK(retrieved.extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kNotHttps);
  }

  web->requests.clear();
  const card::RetrievedServerCard moved = client.fetch("http://127.0.0.1:8080/moved");
  CHECK(moved.urlChain() == std::vector<std::string> {"http://127.0.0.1:8080/moved", "http://127.0.0.1:8080/mcp/server-card"});
  CHECK(web->requests.size() == 2);

  // A loopback catalog's loopback entries are fetched under the same opt-in,
  // during discovery and on demand.
  const std::string localCatalog = "http://127.0.0.1:8080/.well-known/ai-catalog.json";
  web->routes[localCatalog] =
    ok(catalogText({urlEntry("urn:air:local:1", "http://127.0.0.1:8080/mcp/server-card"), urlEntry("urn:air:local:2", "http://localhost:8080/mcp/server-card")}));
  card::ServerCardClientOptions catalogOptions = options(web);
  catalogOptions.securityPolicy.allowLoopbackHttp = true;
  catalogOptions.maxCatalogEntryFetches = 1;
  card::ServerCardClient catalogClient(std::move(catalogOptions));
  web->requests.clear();
  const card::CatalogDiscoveryResult discovered = catalogClient.discoverCatalog(localCatalog);
  CHECK(discovered.problems.empty());
  REQUIRE(discovered.cards.size() == 1);
  CHECK(discovered.cards.front().retrievedFrom() == std::optional<std::string>("http://127.0.0.1:8080/mcp/server-card"));
  REQUIRE(discovered.unresolved.size() == 1);
  CHECK(discovered.unresolved.front().catalogUrl == localCatalog);
  const card::RetrievedServerCard picked = catalogClient.fetchCatalogEntry(discovered.unresolved.front());
  CHECK(picked.retrievedFrom() == std::optional<std::string>("http://localhost:8080/mcp/server-card"));
  CHECK(requestedUrls(*web) == std::vector<std::string> {localCatalog, "http://127.0.0.1:8080/mcp/server-card", "http://localhost:8080/mcp/server-card"});
}

TEST_CASE("CRD-07: allowLoopbackHttp opens neither plain HTTP to other hosts nor private addresses", "[ext][ext_server_card][CRD-N-077]")
{
  const auto web = std::make_shared<FakeWeb>();
  const std::string body = cardBody(std::string(kRemoteUrl));
  for (const std::string url : {"http://127.0.0.1:8080/mcp/server-card",
                                "http://mcp.example.com/mcp/server-card",
                                "http://10.0.0.5/mcp/server-card",
                                "https://10.0.0.5/mcp/server-card",
                                "https://192.168.1.10/mcp/server-card"})
  {
    web->routes[url] = ok(body);
  }
  web->routes["http://127.0.0.1:8080/to-public"] = redirectTo("http://mcp.example.com/mcp/server-card");
  web->routes["http://127.0.0.1:8080/to-private"] = redirectTo("http://10.0.0.5/mcp/server-card");
  web->routes["http://127.0.0.1:8080/to-private-https"] = redirectTo("https://192.168.1.10/mcp/server-card");

  // Without the opt-in, loopback plain HTTP stays refused.
  card::ServerCardClient strict(options(web));
  const std::optional<card::ServerCardError> loopback = errorOf([&strict]() -> void { (void)strict.fetch("http://127.0.0.1:8080/mcp/server-card"); });
  REQUIRE(loopback.has_value());
  CHECK(loopback->code() == card::ServerCardErrorCode::kSecurityPolicy);
  CHECK(web->requests.empty());

  card::ServerCardClientOptions clientOptions = options(web);
  clientOptions.securityPolicy.allowLoopbackHttp = true;
  clientOptions.securityPolicy.requireSameOriginRedirects = false;
  card::ServerCardClient client(std::move(clientOptions));

  for (const std::string url : {"http://mcp.example.com/mcp/server-card", "http://10.0.0.5/mcp/server-card", "https://10.0.0.5/mcp/server-card"})
  {
    INFO(url);
    web->requests.clear();
    const std::optional<card::ServerCardError> error = errorOf([&client, &url]() -> void { (void)client.fetch(url); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kSecurityPolicy);
    CHECK(web->requests.empty());
  }

  for (const std::string url : {"http://127.0.0.1:8080/to-public", "http://127.0.0.1:8080/to-private", "http://127.0.0.1:8080/to-private-https"})
  {
    INFO(url);
    web->requests.clear();
    const std::optional<card::ServerCardError> error = errorOf([&client, &url]() -> void { (void)client.fetch(url); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kSecurityPolicy);
    // Only the loopback hop was requested, never the redirect target.
    REQUIRE(web->requests.size() == 1);
    CHECK(web->requests.front().url == url);
  }

  // The opt-in holds only when the card or catalog URL the caller asked for
  // is itself loopback: a remote catalog's loopback entries are refused
  // before any request, during discovery, on demand and from the cache.
  const std::string localCard = "http://127.0.0.1:8080/mcp/server-card";
  web->routes[localCard] = ok(body, {{"Cache-Control", "max-age=600"}});
  const std::string remoteCatalog = "https://catalog.example/.well-known/ai-catalog.json";
  web->routes[remoteCatalog] = ok(catalogText({urlEntry("urn:air:catalog.example:1", "http://127.0.0.1:6379/"),
                                               urlEntry("urn:air:catalog.example:2", localCard),
                                               urlEntry("urn:air:catalog.example:3", "https://127.0.0.1:6379/"),
                                               urlEntry("urn:air:catalog.example:4", "http://localhost:6379/")}));
  card::ServerCardClientOptions catalogOptions = options(web);
  catalogOptions.securityPolicy.allowLoopbackHttp = true;
  catalogOptions.maxCatalogEntryFetches = 2;
  card::ServerCardClient catalogClient(std::move(catalogOptions));
  // A direct fetch of the loopback card is allowed, and caches it.
  (void)catalogClient.fetch(localCard);

  web->requests.clear();
  const card::CatalogDiscoveryResult discovered = catalogClient.discoverCatalog(remoteCatalog);
  CHECK(discovered.cards.empty());
  CHECK(discovered.problems.size() == 2);
  REQUIRE(discovered.unresolved.size() == 2);
  std::vector<card::UnresolvedCatalogEntry> entries = discovered.unresolved;
  // The caller's own copy of the cached entry does not unlock it either.
  entries.push_back(card::UnresolvedCatalogEntry {remoteCatalog, "urn:air:catalog.example:2", localCard});
  for (const card::UnresolvedCatalogEntry &entry : entries)
  {
    INFO(entry.url);
    const std::optional<card::ServerCardError> error = errorOf([&catalogClient, &entry]() -> void { (void)catalogClient.fetchCatalogEntry(entry); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kSecurityPolicy);
  }
  CHECK(requestedUrls(*web) == std::vector<std::string> {remoteCatalog});
}

namespace
{

constexpr std::string_view kCatalogUrl = "https://example.com/.well-known/ai-catalog.json";

/// Four url entries (cards/1 to cards/4) with an inline entry after the second.
auto limitedCatalogWeb() -> std::shared_ptr<FakeWeb>
{
  const auto web = std::make_shared<FakeWeb>();
  const std::string body = cardBody(std::string(kRemoteUrl));
  Json inlineEntry = Json::object();
  inlineEntry["identifier"] = "urn:air:example.com:mcp:inline";
  inlineEntry["type"] = std::string(card::kServerCardMediaType);
  inlineEntry["data"] = Json::parse(body);
  web->routes[std::string(kCatalogUrl)] = ok(catalogText({urlEntry("urn:air:example.com:mcp:1", "https://mcp.example.com/cards/1"),
                                                          urlEntry("urn:air:example.com:mcp:2", "https://mcp.example.com/cards/2"),
                                                          inlineEntry,
                                                          urlEntry("urn:air:example.com:mcp:3", "https://mcp.example.com/cards/3"),
                                                          urlEntry("urn:air:example.com:mcp:4", "https://mcp.example.com/cards/4")}));
  for (const std::string url : {"https://mcp.example.com/cards/1", "https://mcp.example.com/cards/2", "https://mcp.example.com/cards/3", "https://mcp.example.com/cards/4"})
  {
    web->routes[url] = ok(body);
  }
  return web;
}

}  // namespace

TEST_CASE("CRD-07: catalog url entries beyond the fetch limit are returned unresolved and fetched on demand", "[ext][ext_server_card][CRD-P-078]")
{
  const auto web = limitedCatalogWeb();
  card::ServerCardClientOptions clientOptions = options(web);
  clientOptions.maxCatalogEntryFetches = 2;
  card::ServerCardClient client(std::move(clientOptions));

  const card::CatalogDiscoveryResult result = client.discoverCatalog(std::string(kCatalogUrl));
  CHECK(result.problems.empty());
  REQUIRE(result.cards.size() == 3);
  CHECK(result.cards[0].catalogEntryIdentifier() == std::optional<std::string>("urn:air:example.com:mcp:1"));
  CHECK(result.cards[0].retrievedFrom() == std::optional<std::string>("https://mcp.example.com/cards/1"));
  CHECK(result.cards[1].catalogEntryIdentifier() == std::optional<std::string>("urn:air:example.com:mcp:2"));
  CHECK(result.cards[2].fromInlineCatalogEntry());

  REQUIRE(result.unresolved.size() == 2);
  CHECK(result.unresolved[0].catalogUrl == kCatalogUrl);
  CHECK(result.unresolved[0].identifier == "urn:air:example.com:mcp:3");
  CHECK(result.unresolved[0].url == "https://mcp.example.com/cards/3");
  CHECK(result.unresolved[1].identifier == "urn:air:example.com:mcp:4");
  CHECK(result.unresolved[1].url == "https://mcp.example.com/cards/4");

  // The caller fetches the entry it picks; the card keeps its catalog provenance.
  web->requests.clear();
  const card::RetrievedServerCard picked = client.fetchCatalogEntry(result.unresolved[1]);
  CHECK(requestedUrls(*web) == std::vector<std::string> {"https://mcp.example.com/cards/4"});
  CHECK(picked.card().name() == "com.example/weather");
  CHECK(picked.catalogUrl() == std::optional<std::string>(std::string(kCatalogUrl)));
  CHECK(picked.catalogEntryIdentifier() == std::optional<std::string>("urn:air:example.com:mcp:4"));
  CHECK_FALSE(picked.fromInlineCatalogEntry());
  CHECK(picked.retrievedFrom() == std::optional<std::string>("https://mcp.example.com/cards/4"));

  // A limit of 0 returns every url entry unresolved; inline entries still count.
  card::ServerCardClientOptions unresolvedOptions = options(web);
  unresolvedOptions.maxCatalogEntryFetches = 0;
  card::ServerCardClient lazy(std::move(unresolvedOptions));
  const card::CatalogDiscoveryResult listed = lazy.discoverCatalog(std::string(kCatalogUrl));
  REQUIRE(listed.unresolved.size() == 4);
  CHECK(listed.unresolved[0].identifier == "urn:air:example.com:mcp:1");
  CHECK(listed.unresolved[3].identifier == "urn:air:example.com:mcp:4");
  REQUIRE(listed.cards.size() == 1);
  CHECK(listed.cards.front().fromInlineCatalogEntry());
}

TEST_CASE("CRD-07: discovering a catalog never requests more url entries than the fetch limit", "[ext][ext_server_card][CRD-N-078]")
{
  const auto web = limitedCatalogWeb();
  // A failing fetch counts against the limit too.
  web->routes["https://mcp.example.com/cards/1"] = [](const auth::DiscoveryHttpRequest &) -> auth::DiscoveryHttpResponse { return {500, {}, ""}; };
  card::ServerCardClientOptions clientOptions = options(web);
  clientOptions.maxCatalogEntryFetches = 2;
  card::ServerCardClient client(std::move(clientOptions));

  const card::CatalogDiscoveryResult result = client.discoverCatalog(std::string(kCatalogUrl));
  CHECK(requestedUrls(*web) == std::vector<std::string> {std::string(kCatalogUrl), "https://mcp.example.com/cards/1", "https://mcp.example.com/cards/2"});
  REQUIRE(result.problems.size() == 1);
  CHECK(result.problems.front().rfind("entries[0] (urn:air:example.com:mcp:1)", 0) == 0);
  for (const card::RetrievedServerCard &found : result.cards)
  {
    CHECK(found.retrievedFrom() != std::optional<std::string>("https://mcp.example.com/cards/3"));
    CHECK(found.retrievedFrom() != std::optional<std::string>("https://mcp.example.com/cards/4"));
  }

  // A limit of 0 requests nothing but the catalog.
  web->requests.clear();
  card::ServerCardClientOptions noFetchOptions = options(web);
  noFetchOptions.maxCatalogEntryFetches = 0;
  card::ServerCardClient noFetch(std::move(noFetchOptions));
  (void)noFetch.discoverCatalog(std::string(kCatalogUrl));
  CHECK(requestedUrls(*web) == std::vector<std::string> {std::string(kCatalogUrl)});

  // The default options bound the fetches too: one entry more than the
  // default limit leaves exactly that entry unrequested.
  const auto many = std::make_shared<FakeWeb>();
  std::vector<Json> entries;
  for (std::size_t index = 0; index <= card::kDefaultMaxCatalogEntryFetches; ++index)
  {
    const std::string url = "https://mcp.example.com/cards/" + std::to_string(index);
    entries.push_back(urlEntry("urn:air:example.com:mcp:" + std::to_string(index), url));
    many->routes[url] = ok(cardBody(std::string(kRemoteUrl)));
  }
  many->routes[std::string(kCatalogUrl)] = ok(catalogText(entries));
  card::ServerCardClient defaults(options(many));
  const card::CatalogDiscoveryResult bounded = defaults.discoverCatalog(std::string(kCatalogUrl));
  CHECK(many->requests.size() == card::kDefaultMaxCatalogEntryFetches + 1);
  REQUIRE(bounded.unresolved.size() == 1);
  CHECK(bounded.unresolved.front().url == "https://mcp.example.com/cards/" + std::to_string(card::kDefaultMaxCatalogEntryFetches));
}

namespace
{

/// Cards /a, /b and /c, each fresh for ten minutes and carrying an ETag.
auto cacheableWeb() -> std::shared_ptr<FakeWeb>
{
  const auto web = std::make_shared<FakeWeb>();
  const std::string body = cardBody(std::string(kRemoteUrl));
  for (const std::string url : {"https://mcp.example.com/a", "https://mcp.example.com/b", "https://mcp.example.com/c"})
  {
    web->routes[url] = ok(body, {{"ETag", "\"v1\""}, {"Cache-Control", "max-age=600"}});
  }
  return web;
}

auto boundedCacheOptions(const std::shared_ptr<FakeWeb> &web, std::size_t maxCachedCards) -> card::ServerCardClientOptions
{
  card::ServerCardClientOptions clientOptions = options(web);
  clientOptions.maxCachedCards = maxCachedCards;
  clientOptions.clock = []() -> Clock::time_point { return Clock::time_point {} + std::chrono::hours(1); };
  return clientOptions;
}

}  // namespace

TEST_CASE("CRD-07: the most recently used cards stay cached up to maxCachedCards", "[ext][ext_server_card][CRD-P-079]")
{
  const auto web = cacheableWeb();
  card::ServerCardClient client(boundedCacheOptions(web, 2));

  (void)client.fetch("https://mcp.example.com/a");
  (void)client.fetch("https://mcp.example.com/b");
  REQUIRE(web->requests.size() == 2);
  (void)client.fetch("https://mcp.example.com/a");
  (void)client.fetch("https://mcp.example.com/b");
  CHECK(web->requests.size() == 2);

  // /c evicts the least recently used card (/a); /b and /c stay cached.
  (void)client.fetch("https://mcp.example.com/c");
  REQUIRE(web->requests.size() == 3);
  const card::RetrievedServerCard cachedB = client.fetch("https://mcp.example.com/b");
  const card::RetrievedServerCard cachedC = client.fetch("https://mcp.example.com/c");
  CHECK(web->requests.size() == 3);
  CHECK(cachedB.retrievedFrom() == std::optional<std::string>("https://mcp.example.com/b"));
  CHECK(cachedC.card().name() == "com.example/weather");
}

TEST_CASE("CRD-07: the card cache never holds more than maxCachedCards", "[ext][ext_server_card][CRD-N-079]")
{
  const auto web = cacheableWeb();
  card::ServerCardClient client(boundedCacheOptions(web, 2));

  for (const std::string url : {"https://mcp.example.com/a", "https://mcp.example.com/b", "https://mcp.example.com/c"})
  {
    (void)client.fetch(url);
  }
  REQUIRE(web->requests.size() == 3);

  // /a was evicted: fetched again, unconditionally (no validator was kept).
  web->requests.clear();
  (void)client.fetch("https://mcp.example.com/a");
  REQUIRE(requestedUrls(*web) == std::vector<std::string> {"https://mcp.example.com/a"});
  CHECK_FALSE(requestHeader(web->requests.front(), "If-None-Match").has_value());

  // Caching /a again evicted /b, the least recently used.
  web->requests.clear();
  (void)client.fetch("https://mcp.example.com/b");
  CHECK(requestedUrls(*web) == std::vector<std::string> {"https://mcp.example.com/b"});

  // maxCachedCards = 0 stores nothing.
  const auto uncachedWeb = cacheableWeb();
  card::ServerCardClient uncached(boundedCacheOptions(uncachedWeb, 0));
  (void)uncached.fetch("https://mcp.example.com/a");
  (void)uncached.fetch("https://mcp.example.com/a");
  REQUIRE(uncachedWeb->requests.size() == 2);
  CHECK_FALSE(requestHeader(uncachedWeb->requests[1], "If-None-Match").has_value());
}

namespace
{

/// A card URL whose answer, a redirect to kCardUrl, takes 150 ms.
constexpr std::string_view kSlowRedirectUrl = "https://mcp.example.com/old-card";

auto slowRedirectWeb() -> std::shared_ptr<FakeWeb>
{
  const auto web = std::make_shared<FakeWeb>();
  web->routes[std::string(kSlowRedirectUrl)] = [](const auth::DiscoveryHttpRequest &) -> auth::DiscoveryHttpResponse
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    return auth::DiscoveryHttpResponse {302, {{"Location", "/mcp/server-card"}}, ""};
  };
  web->routes[std::string(kCardUrl)] = ok(cardBody(std::string(kRemoteUrl)));
  return web;
}

/// A loopback HTTP peer for one connection: it reads the request head,
/// writes @p answer and then sends nothing more until it is destroyed, or
/// for at most three seconds, so a client without a deadline fails late
/// instead of hanging.
class SilentLoopbackPeer
{
public:
  explicit SilentLoopbackPeer(std::string answer)
    : acceptor_(io_, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0))
    , socket_(io_)
  {
    worker_ = std::thread(
      [this, reply = std::move(answer)]() -> void
      {
        boost::system::error_code error;
        acceptor_.accept(socket_, error);
        accepted_ = true;
        if (!error)
        {
          boost::asio::streambuf head;
          boost::asio::read_until(socket_, head, "\r\n\r\n", error);
          if (!error && !reply.empty())
          {
            boost::asio::write(socket_, boost::asio::buffer(reply), error);
          }
        }

        std::unique_lock<std::mutex> lock(mutex_);
        released_.wait_for(lock, std::chrono::seconds(3), [this]() -> bool { return stopping_; });
        socket_.close(error);
      });
  }

  SilentLoopbackPeer(const SilentLoopbackPeer &) = delete;
  SilentLoopbackPeer(SilentLoopbackPeer &&) = delete;
  auto operator=(const SilentLoopbackPeer &) -> SilentLoopbackPeer & = delete;
  auto operator=(SilentLoopbackPeer &&) -> SilentLoopbackPeer & = delete;

  ~SilentLoopbackPeer()
  {
    {
      const std::scoped_lock lock(mutex_);
      stopping_ = true;
    }
    released_.notify_all();
    if (!accepted_)
    {
      // Unblock the pending accept with a connection of our own.
      boost::system::error_code error;
      boost::asio::ip::tcp::socket poke(io_);
      poke.connect(acceptor_.local_endpoint(), error);
    }
    worker_.join();
  }

  [[nodiscard]] auto url() const -> std::string { return "http://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port()) + "/mcp/server-card"; }

private:
  boost::asio::io_context io_;
  boost::asio::ip::tcp::acceptor acceptor_;
  boost::asio::ip::tcp::socket socket_;
  std::mutex mutex_;
  std::condition_variable released_;
  bool stopping_ = false;
  std::atomic<bool> accepted_ {false};
  std::thread worker_;
};

/// The built-in fetcher, allowed to reach a loopback peer over plain HTTP.
auto builtInLoopbackOptions(std::chrono::milliseconds requestTimeout) -> card::ServerCardClientOptions
{
  card::ServerCardClientOptions result;
  result.securityPolicy.allowLoopbackHttp = true;
  result.securityPolicy.requestTimeout = requestTimeout;
  return result;
}

}  // namespace

TEST_CASE("CRD-07: a custom fetcher receives the request deadline and the document limit, and a redirect hop only the time left", "[ext][ext_server_card][CRD-P-170]")
{
  const auto web = slowRedirectWeb();
  card::ServerCardClientOptions clientOptions = options(web);
  clientOptions.securityPolicy.requestTimeout = std::chrono::milliseconds(400);
  clientOptions.maxDocumentBytes = 65536;
  card::ServerCardClient client(std::move(clientOptions));

  const card::RetrievedServerCard retrieved = client.fetch(std::string(kSlowRedirectUrl));
  CHECK(retrieved.retrievedFrom() == std::optional<std::string>(std::string(kCardUrl)));
  REQUIRE(requestedUrls(*web) == std::vector<std::string> {std::string(kSlowRedirectUrl), std::string(kCardUrl)});
  CHECK(web->requests[0].maxResponseBytes == 65536);
  CHECK(web->requests[1].maxResponseBytes == 65536);
  CHECK(web->requests[0].timeout > std::chrono::milliseconds(250));
  CHECK(web->requests[0].timeout <= std::chrono::milliseconds(400));
  // The first hop took 150 ms of the 400.
  CHECK(web->requests[1].timeout > std::chrono::milliseconds(0));
  CHECK(web->requests[1].timeout <= std::chrono::milliseconds(250));

  // Zero disables the deadline: every hop is sent without one.
  web->requests.clear();
  card::ServerCardClientOptions unboundedOptions = options(web);
  unboundedOptions.securityPolicy.requestTimeout = std::chrono::milliseconds(0);
  card::ServerCardClient unbounded(std::move(unboundedOptions));
  (void)unbounded.fetch(std::string(kSlowRedirectUrl));
  REQUIRE(web->requests.size() == 2);
  CHECK(web->requests[0].timeout == std::chrono::milliseconds(0));
  CHECK(web->requests[1].timeout == std::chrono::milliseconds(0));
  CHECK(web->requests[1].maxResponseBytes == card::kDefaultMaxServerCardDocumentBytes);
}

TEST_CASE("CRD-07: a redirect hop is never requested once the request deadline has passed", "[ext][ext_server_card][CRD-N-170]")
{
  const auto web = slowRedirectWeb();
  card::ServerCardClientOptions clientOptions = options(web);
  clientOptions.securityPolicy.requestTimeout = std::chrono::milliseconds(100);
  card::ServerCardClient client(std::move(clientOptions));

  const std::optional<card::ServerCardError> error = errorOf([&client]() -> void { (void)client.fetch(std::string(kSlowRedirectUrl)); });
  REQUIRE(error.has_value());
  CHECK(error->code() == card::ServerCardErrorCode::kHttpFailure);
  CHECK(requestedUrls(*web) == std::vector<std::string> {std::string(kSlowRedirectUrl)});
}

TEST_CASE("CRD-07: the built-in fetcher gives up on a card host that never answers or announces an oversized body", "[ext][ext_server_card][CRD-N-171]")
{
  // Without the deadline this fetch would last until the peer closes, three
  // seconds later.
  const SilentLoopbackPeer silent {std::string()};
  card::ServerCardClient client(builtInLoopbackOptions(std::chrono::milliseconds(300)));
  Clock::time_point started = Clock::now();
  const std::optional<card::ServerCardError> stalled = errorOf([&client, &silent]() -> void { (void)client.fetch(silent.url()); });
  CHECK(Clock::now() - started < std::chrono::seconds(2));
  REQUIRE(stalled.has_value());
  CHECK(stalled->code() == card::ServerCardErrorCode::kHttpFailure);

  // 1 MiB announced, one byte sent, then silence: within a 10 s deadline
  // only the 1 KiB document limit can end this early.
  const SilentLoopbackPeer oversized {"HTTP/1.1 200 OK\r\nContent-Type: application/mcp-server-card+json\r\nContent-Length: 1048576\r\n\r\n{"};
  card::ServerCardClientOptions limitedOptions = builtInLoopbackOptions(std::chrono::seconds(10));
  limitedOptions.maxDocumentBytes = 1024;
  card::ServerCardClient limited(std::move(limitedOptions));
  started = Clock::now();
  const std::optional<card::ServerCardError> refused = errorOf([&limited, &oversized]() -> void { (void)limited.fetch(oversized.url()); });
  CHECK(Clock::now() - started < std::chrono::seconds(2));
  REQUIRE(refused.has_value());
  CHECK(refused->code() == card::ServerCardErrorCode::kHttpFailure);
}

// ---------------------------------------------------------------------------
// CRD-08: trusted extensionsInfo
// ---------------------------------------------------------------------------

TEST_CASE("CRD-08: extensionsInfo is trusted for an HTTPS card from the remote's origin, same-origin redirects included", "[ext][ext_server_card][CRD-P-080]")
{
  const auto web = std::make_shared<FakeWeb>();
  web->routes[std::string(kCardUrl)] = ok(cardBody(std::string(kRemoteUrl)));
  web->routes["https://mcp.example.com/moved"] = redirectTo("/cards/v2");
  web->routes["https://mcp.example.com/cards/v2"] = ok(cardBody(std::string(kRemoteUrl)));
  web->routes["https://acme.example.com/mcp/server-card"] = ok(cardBody("https://{tenant}.example.com/mcp"));
  web->routes["https://mcp.example.com/bare"] = ok(card::ServerCardBuilder("com.example/weather", "1.2.0", "Forecasts.")
                                                     .remote(card::Remote {card::RemoteType::kStreamableHttp, std::string(kRemoteUrl), {}, {}, {}, {}})
                                                     .build()
                                                     .serialize());
  card::ServerCardClient client(options(web));

  const card::RetrievedServerCard direct = client.fetch(std::string(kCardUrl));
  CHECK(direct.extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kTrusted);
  const std::optional<std::map<std::string, Json>> info = direct.trustedExtensionsInfo(0);
  REQUIRE(info.has_value());
  CHECK(info->at(std::string(kEventsId)) == eventsInfo());

  const card::RetrievedServerCard moved = client.fetch("https://mcp.example.com/moved");
  CHECK(moved.urlChain() == std::vector<std::string> {"https://mcp.example.com/moved", "https://mcp.example.com/cards/v2"});
  CHECK(moved.extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kTrusted);
  CHECK(moved.trustedExtensionsInfo(0).has_value());

  // The remote URL is compared after variable substitution.
  const card::RetrievedServerCard tenant = client.fetch("https://acme.example.com/mcp/server-card");
  CHECK(tenant.extensionsInfoTrust(0, variables({{"tenant", "acme"}})) == card::ExtensionsInfoTrust::kTrusted);
  REQUIRE(tenant.trustedExtensionsInfo(0, variables({{"tenant", "acme"}})).has_value());

  // Trusted without extensionsInfo: an empty map, which never implies support.
  const card::RetrievedServerCard bare = client.fetch("https://mcp.example.com/bare");
  const std::optional<std::map<std::string, Json>> none = bare.trustedExtensionsInfo(0);
  REQUIRE(none.has_value());
  CHECK(none->empty());
}

TEST_CASE("CRD-08: extensionsInfo from a card embedded in a catalog entry is never trusted", "[ext][ext_server_card][CRD-N-080]")
{
  const auto web = std::make_shared<FakeWeb>();
  Json catalog = Json::parse(R"({"specVersion":"0.9","entries":[{"identifier":"urn:air:mcp.example.com:mcp:weather","type":"application/mcp-server-card+json","data":{}}]})");
  catalog["entries"][0]["data"] = Json::parse(cardBody(std::string(kRemoteUrl)));
  std::string catalogText;
  catalog.dump(catalogText);
  // Same origin as the remote, over HTTPS: only the inline embedding is wrong.
  web->routes["https://mcp.example.com/.well-known/ai-catalog.json"] = ok(catalogText);
  card::ServerCardClient client(options(web));

  const card::CatalogDiscoveryResult result = client.discoverDomain("mcp.example.com");
  REQUIRE(result.cards.size() == 1);
  CHECK(result.cards.front().extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kInlineCatalogEntry);
  CHECK_FALSE(result.cards.front().trustedExtensionsInfo(0).has_value());
}

TEST_CASE("CRD-08: extensionsInfo from a card fetched over plain HTTP is never trusted", "[ext][ext_server_card][CRD-N-081]")
{
  const auto web = std::make_shared<FakeWeb>();
  web->routes["http://mcp.example.com/mcp/server-card"] = ok(cardBody("http://mcp.example.com/mcp"));
  web->routes["https://mcp.example.com/via-http"] = redirectTo("http://mcp.example.com/hop");
  web->routes["http://mcp.example.com/hop"] = redirectTo("https://mcp.example.com/mcp/server-card");
  web->routes[std::string(kCardUrl)] = ok(cardBody(std::string(kRemoteUrl)));
  card::ServerCardClientOptions clientOptions = options(web);
  clientOptions.securityPolicy.requireHttps = false;
  clientOptions.securityPolicy.requireSameOriginRedirects = false;
  card::ServerCardClient client(std::move(clientOptions));

  // Same (http) origin as the remote: still not trusted.
  const card::RetrievedServerCard plain = client.fetch("http://mcp.example.com/mcp/server-card");
  CHECK(plain.extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kNotHttps);
  CHECK_FALSE(plain.trustedExtensionsInfo(0).has_value());

  // An HTTPS card reached through a plain HTTP hop.
  const card::RetrievedServerCard hopped = client.fetch("https://mcp.example.com/via-http");
  REQUIRE(hopped.urlChain().size() == 3);
  CHECK(hopped.extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kNotHttps);
  CHECK_FALSE(hopped.trustedExtensionsInfo(0).has_value());
}

TEST_CASE("CRD-08: extensionsInfo is not trusted after a redirect through another origin", "[ext][ext_server_card][CRD-N-082]")
{
  const auto web = std::make_shared<FakeWeb>();
  web->routes[std::string(kCardUrl)] = redirectTo("https://cdn.example.net/weather");
  web->routes["https://cdn.example.net/weather"] = redirectTo("https://mcp.example.com/mcp/card-v2");
  web->routes["https://mcp.example.com/mcp/card-v2"] = ok(cardBody(std::string(kRemoteUrl)));
  card::ServerCardClientOptions clientOptions = options(web);
  clientOptions.securityPolicy.requireSameOriginRedirects = false;
  card::ServerCardClient client(std::move(clientOptions));

  // The chain ends on the remote's own origin; only the detour is wrong.
  const card::RetrievedServerCard detoured = client.fetch(std::string(kCardUrl));
  CHECK(detoured.retrievedFrom() == std::optional<std::string>("https://mcp.example.com/mcp/card-v2"));
  CHECK(detoured.extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kCrossOriginRedirect);
  CHECK_FALSE(detoured.trustedExtensionsInfo(0).has_value());
}

TEST_CASE("CRD-08: extensionsInfo is not trusted when the card is served from another origin than the remote", "[ext][ext_server_card][CRD-N-083]")
{
  const auto web = std::make_shared<FakeWeb>();
  web->routes["https://cards.example.com/weather.json"] = ok(cardBody(std::string(kRemoteUrl)));
  web->routes["https://mcp.example.com:8443/mcp/server-card"] = ok(cardBody(std::string(kRemoteUrl)));
  web->routes["https://acme.example.com/mcp/server-card"] = ok(cardBody("https://{tenant}.example.com/mcp"));
  card::ServerCardClient client(options(web));

  const card::RetrievedServerCard otherHost = client.fetch("https://cards.example.com/weather.json");
  CHECK(otherHost.extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kDifferentOrigin);
  CHECK_FALSE(otherHost.trustedExtensionsInfo(0).has_value());

  const card::RetrievedServerCard otherPort = client.fetch("https://mcp.example.com:8443/mcp/server-card");
  CHECK(otherPort.extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kDifferentOrigin);
  CHECK_FALSE(otherPort.trustedExtensionsInfo(0).has_value());

  // A variable that moves the remote to another host breaks the match.
  const card::RetrievedServerCard tenant = client.fetch("https://acme.example.com/mcp/server-card");
  CHECK(tenant.extensionsInfoTrust(0, variables({{"tenant", "evil-acme"}})) == card::ExtensionsInfoTrust::kDifferentOrigin);
  CHECK_FALSE(tenant.trustedExtensionsInfo(0, variables({{"tenant", "evil-acme"}})).has_value());
}

// ---------------------------------------------------------------------------
// CRD-09: runtime values win
// ---------------------------------------------------------------------------

TEST_CASE("CRD-09: server/discover values replace the card's and the contradictions are reported", "[ext][ext_server_card][CRD-P-090]")
{
  card::Remote remote;
  remote.url = std::string(kRemoteUrl);
  remote.supportedProtocolVersions = std::vector<std::string> {"2025-11-25"};
  const card::ServerCard advertised = card::ServerCardBuilder("com.example/weather", "1.0.0", "Card description.").title("Card title").remote(remote).build();

  mcp::client::DiscoverResult discover;
  discover.supportedVersions = {"2026-07-28"};
  discover.serverInfo = Implementation("com.example/weather", "1.1.0", std::string("Runtime title"));

  const card::ReconciledServerInfo info = card::reconcileWithDiscover(advertised, discover);
  CHECK(info.name == "com.example/weather");
  CHECK(info.version == "1.1.0");
  CHECK(info.title == std::optional<std::string>("Runtime title"));
  // The runtime reported no description, so the card's fills the gap.
  CHECK(info.description == std::optional<std::string>("Card description."));
  CHECK(info.supportedProtocolVersions == std::vector<std::string> {"2026-07-28"});
  REQUIRE(info.discrepancies.size() == 3);
  CHECK(info.discrepancies[0].rfind("version:", 0) == 0);
  CHECK(info.discrepancies[1].rfind("title:", 0) == 0);
  CHECK(info.discrepancies[2].rfind("remotes[0].supportedProtocolVersions:", 0) == 0);
}

TEST_CASE("CRD-09: card values never override or extend what server/discover reports", "[ext][ext_server_card][CRD-N-090]")
{
  card::Remote remote;
  remote.url = std::string(kRemoteUrl);
  remote.supportedProtocolVersions = std::vector<std::string> {"2026-07-28", "2099-01-01"};
  const card::ServerCard advertised = card::ServerCardBuilder("com.example/weather", "1.0.0", "Card description.").title("Card title").remote(remote).build();

  mcp::client::DiscoverResult discover;
  discover.supportedVersions = {"2026-07-28", "2025-11-25"};
  discover.serverInfo = Implementation("weather-server", "1.0.0", std::string("Runtime title"), std::string("Runtime description."));

  const card::ReconciledServerInfo info = card::reconcileWithDiscover(advertised, discover);
  CHECK(info.name == "weather-server");
  CHECK(info.title == std::optional<std::string>("Runtime title"));
  CHECK(info.description == std::optional<std::string>("Runtime description."));
  // The version the card claims beyond server/discover is not offered.
  CHECK(info.supportedProtocolVersions == std::vector<std::string> {"2026-07-28", "2025-11-25"});
  CHECK(std::find(info.supportedProtocolVersions.begin(), info.supportedProtocolVersions.end(), "2099-01-01") == info.supportedProtocolVersions.end());
  // A non-reverse-DNS runtime name cannot contradict the card name; the
  // title, description and the extra version do.
  REQUIRE(info.discrepancies.size() == 3);
  CHECK(info.discrepancies[0].rfind("title:", 0) == 0);
  CHECK(info.discrepancies[1].rfind("description:", 0) == 0);
  CHECK(info.discrepancies[2].find("2099-01-01") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Real HTTP round trip between the SDK's card client and the SDK's runner
// ---------------------------------------------------------------------------

namespace
{

/// Records the status of every response the card routes produced; shared
/// with the runner's worker threads.
struct RouteLog
{
  std::mutex mutex;
  std::vector<std::string> entries;
};

auto runnerWithCard(const card::ServerCardPublisher &publisher, const std::shared_ptr<RouteLog> &log) -> std::unique_ptr<mcp::server::StreamableHttpServerRunner>
{
  const Implementation serverInfo("com.example/weather", "1.2.0", std::string("Weather"), std::string("Forecasts for any city."));
  const mcp::server::ServerFactory factory = [serverInfo]() -> std::shared_ptr<mcp::server::Server>
  {
    mcp::server::ServerConfiguration configuration;
    configuration.serverInfo = serverInfo;
    return mcp::server::Server::create(std::move(configuration));
  };

  mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
  runnerOptions.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  runnerOptions.transportOptions.http.endpoint.path = "/mcp";
  runnerOptions.transportOptions.http.endpoint.port = 0;
  publisher.attach(runnerOptions, factory);
  for (mcp::transport::http::HttpRoute &route : runnerOptions.routes)
  {
    route.handler = [inner = route.handler, path = route.path, log](const mcp::transport::http::ServerRequest &request) -> mcp::transport::http::ServerResponse
    {
      mcp::transport::http::ServerResponse response = inner(request);
      const std::scoped_lock lock(log->mutex);
      log->entries.push_back(path + " " + std::to_string(response.statusCode));
      return response;
    };
  }
  return std::make_unique<mcp::server::StreamableHttpServerRunner>(factory, std::move(runnerOptions));
}

auto loopbackClientOptions(const std::shared_ptr<Clock::time_point> &now) -> card::ServerCardClientOptions
{
  card::ServerCardClientOptions clientOptions;
  clientOptions.securityPolicy.requireHttps = false;
  clientOptions.securityPolicy.allowPrivateAndLocalAddresses = true;
  clientOptions.clock = [now]() -> Clock::time_point { return *now; };
  return clientOptions;
}

auto logEntries(const std::shared_ptr<RouteLog> &log) -> std::vector<std::string>
{
  const std::scoped_lock lock(log->mutex);
  return log->entries;
}

}  // namespace

TEST_CASE("CRD-07: the SDK card client fetches, caches and revalidates a card served by the SDK runner over real HTTP", "[ext][ext_server_card][CRD-P-073]")
{
  const Implementation serverInfo("com.example/weather", "1.2.0", std::string("Weather"), std::string("Forecasts for any city."));
  card::Remote remote;
  remote.url = std::string(kRemoteUrl);
  remote.supportedProtocolVersions = std::vector<std::string> {"2026-07-28"};
  remote.extensionsInfo = std::map<std::string, Json> {{std::string(kEventsId), eventsInfo()}};
  const card::ServerCardPublisher publisher(card::ServerCardBuilder(serverInfo).remote(remote).build());

  const auto log = std::make_shared<RouteLog>();
  const auto runner = runnerWithCard(publisher, log);
  runner->start();
  const std::string cardUrl = card::ServerCardClient::serverCardUrl("http://127.0.0.1:" + std::to_string(runner->localPort()) + "/mcp");
  CHECK(cardUrl == "http://127.0.0.1:" + std::to_string(runner->localPort()) + "/mcp/server-card");

  const auto now = std::make_shared<Clock::time_point>(Clock::time_point {} + std::chrono::hours(1));
  card::ServerCardClient client(loopbackClientOptions(now));

  const card::RetrievedServerCard first = client.fetch(cardUrl);
  CHECK(first.card().toJson() == publisher.card().toJson());
  CHECK(first.etag() == std::optional<std::string>(publisher.etag()));
  CHECK(first.retrievedFrom() == std::optional<std::string>(cardUrl));
  CHECK(logEntries(log) == std::vector<std::string> {"/mcp/server-card 200"});

  // Fresh for an hour (Cache-Control: public, max-age=3600): no request.
  *now += std::chrono::minutes(30);
  (void)client.fetch(cardUrl);
  CHECK(logEntries(log).size() == 1);

  // Stale: revalidated with If-None-Match and answered 304 over the wire.
  *now += std::chrono::hours(1);
  const card::RetrievedServerCard revalidated = client.fetch(cardUrl);
  CHECK(logEntries(log) == std::vector<std::string> {"/mcp/server-card 200", "/mcp/server-card 304"});
  CHECK(revalidated.card().toJson() == publisher.card().toJson());

  // Served over plain HTTP from another origin than the remote: untrusted.
  CHECK(first.extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kNotHttps);
  CHECK_FALSE(first.trustedExtensionsInfo(0).has_value());

  runner->stop();
}

TEST_CASE("CRD-06: the SDK card client discovers the card through the AI Catalog the SDK runner serves", "[ext][ext_server_card][CRD-P-075]")
{
  const Implementation serverInfo("com.example/weather", "1.2.0", std::string("Weather"), std::string("Forecasts for any city."));
  card::ServerCardPublisherOptions publisherOptions;
  publisherOptions.publishAiCatalog = true;
  publisherOptions.catalogEntryIdentifier = "urn:air:example.com:mcp:weather";
  const card::ServerCardPublisher publisher(card::ServerCardBuilder(serverInfo).build(), publisherOptions);

  const auto log = std::make_shared<RouteLog>();
  const auto runner = runnerWithCard(publisher, log);
  runner->start();
  const std::string catalogUrl = "http://127.0.0.1:" + std::to_string(runner->localPort()) + std::string(card::kAiCatalogPath);

  const auto now = std::make_shared<Clock::time_point>(Clock::time_point {} + std::chrono::hours(1));
  card::ServerCardClient client(loopbackClientOptions(now));
  const card::CatalogDiscoveryResult result = client.discoverCatalog(catalogUrl);
  CHECK(result.problems.empty());
  REQUIRE(result.cards.size() == 1);
  CHECK(result.cards.front().card().toJson() == publisher.card().toJson());
  CHECK(result.cards.front().fromInlineCatalogEntry());
  CHECK(result.cards.front().catalogEntryIdentifier() == std::optional<std::string>("urn:air:example.com:mcp:weather"));
  CHECK(logEntries(log) == std::vector<std::string> {"/.well-known/ai-catalog.json 200"});

  runner->stop();
}

// ---------------------------------------------------------------------------
// Review regression tests (blocking 4 & important 8)
// ---------------------------------------------------------------------------

TEST_CASE("CRD-07: component-aware URL expansion accepts valid host labels including punycode and percent-encodes path and query values", "[ext][ext_server_card][CRD-P-580]")
{
  card::Remote hostRemote;
  hostRemote.url = "https://{tenant}.victim.example/mcp";
  CHECK(card::resolveRemote(hostRemote, variables({{"tenant", "acme-42"}})).url == "https://acme-42.victim.example/mcp");
  CHECK(card::resolveRemote(hostRemote, variables({{"tenant", "xn--bcher-kva"}})).url == "https://xn--bcher-kva.victim.example/mcp");

  card::Remote partialLabelRemote;
  partialLabelRemote.url = "https://{env}-{id}.example.com/mcp";
  CHECK(card::resolveRemote(partialLabelRemote, variables({{"env", "prod"}, {"id", "eu1"}})).url == "https://prod-eu1.example.com/mcp");

  card::Remote pathRemote;
  pathRemote.url = "https://example.com/tenants/{workspace}/mcp";
  CHECK(card::resolveRemote(pathRemote, variables({{"workspace", "my workspace"}})).url == "https://example.com/tenants/my%20workspace/mcp");
  CHECK(card::resolveRemote(pathRemote, variables({{"workspace", "../../admin"}})).url == "https://example.com/tenants/..%2F..%2Fadmin/mcp");
  CHECK(card::resolveRemote(pathRemote, variables({{"workspace", "v1?admin=1#frag"}})).url == "https://example.com/tenants/v1%3Fadmin%3D1%23frag/mcp");
  CHECK(card::resolveRemote(pathRemote, variables({{"workspace", "a%2Fb"}})).url == "https://example.com/tenants/a%252Fb/mcp");

  card::Remote queryRemote;
  queryRemote.url = "https://example.com/mcp?tenant={tenant}&mode=ro";
  CHECK(card::resolveRemote(queryRemote, variables({{"tenant", "a&admin=1"}})).url == "https://example.com/mcp?tenant=a%26admin%3D1&mode=ro");

  card::Remote portRemote;
  portRemote.url = "https://example.com:{port}/mcp";
  CHECK(card::resolveRemote(portRemote, variables({{"port", "8443"}})).url == "https://example.com:8443/mcp");
}

TEST_CASE("CRD-07: URL template expansion refuses scheme, host-boundary, userinfo, port, backslash, encoded-slash and non-ASCII IDN injections",
          "[ext][ext_server_card][CRD-N-580]")
{
  const auto expectRefused = [](const card::Remote &remote, const card::RemoteInputValues &values, std::string_view secretValue) -> void
  {
    const std::optional<card::ServerCardError> error = errorOf([&remote, &values]() -> void { (void)card::resolveRemote(remote, values); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kUnresolvedInput);
    if (!secretValue.empty())
    {
      CHECK(std::string(error->what()).find(secretValue) == std::string::npos);
    }
  };

  // Variables in the scheme or spanning the scheme/authority boundary.
  {
    card::Remote leading;
    leading.url = "{base}/mcp";
    expectRefused(leading, variables({{"base", "http://169.254.169.254/latest/meta-data"}}), "169.254.169.254");
    expectRefused(leading, variables({{"base", "http://mcp.example.com"}}), "mcp.example.com");
    card::Remote schemeVar;
    schemeVar.url = "{scheme}://mcp.example.com/mcp";
    expectRefused(schemeVar, variables({{"scheme", "https"}}), "");

    card::Remote partialScheme;
    partialScheme.url = "http{suffix}://mcp.example.com/mcp";
    expectRefused(partialScheme, variables({{"suffix", "s"}}), "");
  }

  // Host-label injection attacks via caller-supplied values.
  card::Remote tenantRemote;
  tenantRemote.url = "https://{tenant}.victim.example/mcp";
  const std::vector<std::string> badHostValues = {
    "attacker.example/mcp#",
    "attacker.example#",
    "a@evil",
    "x:8443",
    "evil\\mcp",
    "evil%2fmcp",
    "evil%2Fmcp",
    "a.b",
    "",
    "-bad",
    "bad-",
    std::string(64, 'a'),
    "[::1]",
    "x?q=1",
    "x#frag",
    "b\xC3\xBC"
    "cher",
    "evil\xE3\x80\x82"
    "example",
  };
  for (const std::string &attack : badHostValues)
  {
    INFO(attack);
    expectRefused(tenantRemote, variables({{"tenant", attack}}), attack);
  }

  // Untrusted peer defaults, pre-set values and choices go through the same checks.
  {
    card::Remote cardDefault = tenantRemote;
    card::Input tenant;
    tenant.defaultValue = "attacker.example#";
    cardDefault.variables = std::map<std::string, card::Input> {{"tenant", tenant}};
    expectRefused(cardDefault, {}, "attacker.example");

    card::Remote cardChoices = tenantRemote;
    card::Input choiceTenant;
    choiceTenant.choices = std::vector<std::string> {"attacker.example#", "a@evil"};
    choiceTenant.defaultValue = "attacker.example#";
    cardChoices.variables = std::map<std::string, card::Input> {{"tenant", choiceTenant}};
    expectRefused(cardChoices, {}, "attacker.example");
    expectRefused(cardChoices, variables({{"tenant", "a@evil"}}), "a@evil");

    card::Remote cardPreset = tenantRemote;
    card::Input presetTenant;
    presetTenant.value = "attacker.example/mcp#";
    cardPreset.variables = std::map<std::string, card::Input> {{"tenant", presetTenant}};
    expectRefused(cardPreset, {}, "attacker.example");
  }

  // Path dot-segments, fragments, userinfo, unexpanded placeholders and bad ports.
  {
    card::Remote pathSeg;
    pathSeg.url = "https://example.com/api/{seg}/mcp";
    expectRefused(pathSeg, variables({{"seg", ".."}}), "");
    expectRefused(pathSeg, variables({{"seg", "."}}), "");

    card::Remote withFragment;
    withFragment.url = "https://example.com/mcp#frag";
    expectRefused(withFragment, {}, "");

    card::Remote withUserinfo;
    withUserinfo.url = "https://user@example.com/mcp";
    expectRefused(withUserinfo, {}, "");

    card::Remote badPlaceholder;
    badPlaceholder.url = "https://example.com/{1bad}/mcp";
    expectRefused(badPlaceholder, {}, "");

    card::Remote unclosedPlaceholder;
    unclosedPlaceholder.url = "https://example.com/{unclosed/mcp";
    expectRefused(unclosedPlaceholder, {}, "");

    card::Remote badPort;
    badPort.url = "https://example.com:{port}/mcp";
    expectRefused(badPort, variables({{"port", "8443/evil"}}), "8443/evil");
    expectRefused(badPort, variables({{"port", "0"}}), "");
    expectRefused(badPort, variables({{"port", "99999"}}), "99999");
  }
}

TEST_CASE("CRD-08: host-injection defaults or variables in a remote template never forge extensionsInfo trust", "[ext][ext_server_card][CRD-N-581]")
{
  const auto web = std::make_shared<FakeWeb>();

  const auto attackerCard = [](std::string remoteUrl, std::optional<std::map<std::string, card::Input>> remoteVariables) -> std::string
  {
    card::Remote remote;
    remote.url = std::move(remoteUrl);
    remote.variables = std::move(remoteVariables);
    remote.extensionsInfo = std::map<std::string, Json> {{std::string(kEventsId), eventsInfo()}};
    return card::ServerCardBuilder("com.example/weather", "1.2.0", "Forecasts.").remote(remote).build().serialize();
  };

  card::Input defaultAttack;
  defaultAttack.defaultValue = "attacker.example#";
  web->routes["https://attacker.example/default-hash"] = ok(attackerCard("https://{tenant}.victim.example/mcp", std::map<std::string, card::Input> {{"tenant", defaultAttack}}));

  card::Input defaultPathAttack;
  defaultPathAttack.defaultValue = "attacker.example/mcp#";
  web->routes["https://attacker.example/default-path-hash"] =
    ok(attackerCard("https://{tenant}.victim.example/mcp", std::map<std::string, card::Input> {{"tenant", defaultPathAttack}}));

  web->routes["https://attacker.example/caller-attack"] = ok(attackerCard("https://{tenant}.victim.example/mcp", std::nullopt));

  card::Input baseAttack;
  baseAttack.defaultValue = "https://attacker.example#";
  web->routes["https://attacker.example/leading-base"] = ok(attackerCard("{base}/mcp", std::map<std::string, card::Input> {{"base", baseAttack}}));

  card::ServerCardClient client(options(web));

  for (const std::string url : {"https://attacker.example/default-hash", "https://attacker.example/default-path-hash", "https://attacker.example/leading-base"})
  {
    INFO(url);
    const card::RetrievedServerCard retrieved = client.fetch(url);
    const std::optional<card::ServerCardError> trustErr = errorOf([&retrieved]() -> void { (void)retrieved.extensionsInfoTrust(0); });
    REQUIRE(trustErr.has_value());
    CHECK(trustErr->code() == card::ServerCardErrorCode::kUnresolvedInput);

    const std::optional<card::ServerCardError> infoErr = errorOf([&retrieved]() -> void { (void)retrieved.trustedExtensionsInfo(0); });
    REQUIRE(infoErr.has_value());
    CHECK(infoErr->code() == card::ServerCardErrorCode::kUnresolvedInput);
  }

  const card::RetrievedServerCard callerCard = client.fetch("https://attacker.example/caller-attack");
  const card::RemoteInputValues spoof = variables({{"tenant", "attacker.example#"}});
  const std::optional<card::ServerCardError> callerTrustErr = errorOf([&callerCard, &spoof]() -> void { (void)callerCard.extensionsInfoTrust(0, spoof); });
  REQUIRE(callerTrustErr.has_value());
  CHECK(callerTrustErr->code() == card::ServerCardErrorCode::kUnresolvedInput);
  const std::optional<card::ServerCardError> callerInfoErr = errorOf([&callerCard, &spoof]() -> void { (void)callerCard.trustedExtensionsInfo(0, spoof); });
  REQUIRE(callerInfoErr.has_value());
  CHECK(callerInfoErr->code() == card::ServerCardErrorCode::kUnresolvedInput);
}

TEST_CASE("CRD-07: discoverCatalog refuses deeply nested or oversized AI Catalog JSON without fetching entries", "[ext][ext_server_card][CRD-N-584]")
{
  const auto web = std::make_shared<FakeWeb>();
  constexpr std::size_t kExcessiveDepth = 80;
  std::string deepArray(kExcessiveDepth, '[');
  deepArray += '0';
  deepArray.append(kExcessiveDepth, ']');
  const std::string deepCatalog = R"({"specVersion":"0.9","extra":)" + deepArray
    + R"(,"entries":[{"identifier":"urn:air:example.com:mcp:weather","type":"application/mcp-server-card+json","url":"https://mcp.example.com/mcp/server-card"}]})";
  web->routes["https://example.com/deep-catalog.json"] = ok(deepCatalog);
  web->routes["https://example.com/big-catalog.json"] = ok(catalogText({urlEntry("urn:air:example.com:mcp:weather", std::string(kCardUrl))}));
  web->routes[std::string(kCardUrl)] = ok(cardBody(std::string(kRemoteUrl)));

  card::ServerCardClient client(options(web));
  const std::optional<card::ServerCardError> deepErr = errorOf([&client]() -> void { (void)client.discoverCatalog("https://example.com/deep-catalog.json"); });
  REQUIRE(deepErr.has_value());
  CHECK(deepErr->code() == card::ServerCardErrorCode::kInvalidDocument);
  CHECK(requestedUrls(*web) == std::vector<std::string> {"https://example.com/deep-catalog.json"});

  web->requests.clear();
  card::ServerCardClientOptions smallOptions = options(web);
  smallOptions.maxDocumentBytes = 32;
  card::ServerCardClient smallClient(std::move(smallOptions));
  const std::optional<card::ServerCardError> sizeErr = errorOf([&smallClient]() -> void { (void)smallClient.discoverCatalog("https://example.com/big-catalog.json"); });
  REQUIRE(sizeErr.has_value());
  CHECK(sizeErr->code() == card::ServerCardErrorCode::kHttpFailure);
  CHECK(requestedUrls(*web) == std::vector<std::string> {"https://example.com/big-catalog.json"});
}

TEST_CASE("CRD-07: a 304 Not Modified updates stored Cache-Control max-age and no-cache directives per RFC 9111", "[ext][ext_server_card][CRD-P-585]")
{
  const auto web = std::make_shared<FakeWeb>();
  const std::string body = cardBody(std::string(kRemoteUrl));
  const auto responseStep = std::make_shared<int>(0);
  web->routes[std::string(kCardUrl)] = [body, responseStep](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
  {
    const int step = (*responseStep)++;
    if (step == 0)
    {
      return {200, {{"ETag", "\"v1\""}, {"Cache-Control", "public, max-age=60"}}, body};
    }
    REQUIRE(requestHeader(request, "If-None-Match") == std::optional<std::string>("\"v1\""));
    if (step == 1)
    {
      return {304, {{"Cache-Control", "public, max-age=300"}}, ""};
    }
    if (step == 2)
    {
      return {304, {{"Cache-Control", "public, max-age=10"}}, ""};
    }
    if (step == 3)
    {
      return {304, {{"Cache-Control", "no-cache, max-age=600"}}, ""};
    }
    if (step == 4)
    {
      return {304, {{"Cache-Control", "public, max-age=120"}}, ""};
    }
    return {304, {}, ""};
  };

  const auto now = std::make_shared<Clock::time_point>(Clock::time_point {} + std::chrono::hours(1));
  card::ServerCardClientOptions clientOptions = options(web);
  clientOptions.clock = [now]() -> Clock::time_point { return *now; };
  card::ServerCardClient client(std::move(clientOptions));

  // Initial 200 (max-age=60).
  (void)client.fetch(std::string(kCardUrl));
  REQUIRE(web->requests.size() == 1);

  // Stale at +61s -> 304 extends max-age to 300s.
  *now += std::chrono::seconds(61);
  (void)client.fetch(std::string(kCardUrl));
  REQUIRE(web->requests.size() == 2);

  // At +120s (past old 60s, within new 300s) -> served fresh from cache.
  *now += std::chrono::seconds(120);
  (void)client.fetch(std::string(kCardUrl));
  CHECK(web->requests.size() == 2);

  // At +181s (total 301s) -> 304 shortens max-age to 10s.
  *now += std::chrono::seconds(181);
  (void)client.fetch(std::string(kCardUrl));
  REQUIRE(web->requests.size() == 3);

  // At +11s (past new 10s, well within old 300s) -> 304 sets no-cache.
  *now += std::chrono::seconds(11);
  (void)client.fetch(std::string(kCardUrl));
  REQUIRE(web->requests.size() == 4);

  // Immediately (0s elapsed) -> no-cache forces revalidation; 304 replaces policy with max-age=120.
  (void)client.fetch(std::string(kCardUrl));
  REQUIRE(web->requests.size() == 5);

  // At +30s -> served fresh under the replaced max-age=120 policy.
  *now += std::chrono::seconds(30);
  (void)client.fetch(std::string(kCardUrl));
  CHECK(web->requests.size() == 5);

  // At +91s (total 121s) -> 304 omits Cache-Control, retaining max-age=120.
  *now += std::chrono::seconds(91);
  (void)client.fetch(std::string(kCardUrl));
  REQUIRE(web->requests.size() == 6);

  *now += std::chrono::seconds(60);
  (void)client.fetch(std::string(kCardUrl));
  CHECK(web->requests.size() == 6);
}

TEST_CASE("CRD-07: a 304 Not Modified with Cache-Control no-store evicts the cached card and never re-stores it", "[ext][ext_server_card][CRD-N-585]")
{
  const auto testNoStoreOn304 = [](std::vector<auth::DiscoveryHeader> revalidationHeaders) -> void
  {
    const auto web = std::make_shared<FakeWeb>();
    const std::string body = cardBody(std::string(kRemoteUrl));
    const auto calls = std::make_shared<int>(0);
    web->routes[std::string(kCardUrl)] =
      [body, calls, revalidationHeaders = std::move(revalidationHeaders)](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
    {
      const int call = (*calls)++;
      if (call == 0)
      {
        return {200, {{"ETag", "\"v1\""}, {"Cache-Control", "public, max-age=60"}}, body};
      }
      if (call == 1)
      {
        REQUIRE(requestHeader(request, "If-None-Match") == std::optional<std::string>("\"v1\""));
        return {304, revalidationHeaders, ""};
      }
      return {200, {{"ETag", "\"v2\""}, {"Cache-Control", "public, max-age=60"}}, body};
    };

    const auto now = std::make_shared<Clock::time_point>(Clock::time_point {} + std::chrono::hours(1));
    card::ServerCardClientOptions clientOptions = options(web);
    clientOptions.clock = [now]() -> Clock::time_point { return *now; };
    card::ServerCardClient client(std::move(clientOptions));

    const card::RetrievedServerCard first = client.fetch(std::string(kCardUrl));
    CHECK(first.card().name() == "com.example/weather");
    REQUIRE(web->requests.size() == 1);

    // Expire and trigger 304 with no-store.
    *now += std::chrono::seconds(61);
    const card::RetrievedServerCard validated = client.fetch(std::string(kCardUrl));
    CHECK(validated.card().name() == "com.example/weather");
    REQUIRE(web->requests.size() == 2);

    // Nothing remains cached: an immediate refetch sends an unconditional GET without If-None-Match.
    const card::RetrievedServerCard refetched = client.fetch(std::string(kCardUrl));
    REQUIRE(web->requests.size() == 3);
    CHECK_FALSE(requestHeader(web->requests[2], "If-None-Match").has_value());
    CHECK(refetched.etag() == std::optional<std::string>("\"v2\""));
  };

  testNoStoreOn304({{"Cache-Control", "no-store"}});
  testNoStoreOn304({{"Cache-Control", "public, max-age=600"}, {"Cache-Control", "no-store"}});
}

TEST_CASE("CRD-07: discoverDomain accepts valid host names including punycode labels", "[ext][ext_server_card][CRD-P-586]")
{
  const auto web = std::make_shared<FakeWeb>();
  const std::string body = cardBody(std::string(kRemoteUrl));
  const std::string catalog = catalogText({urlEntry("urn:air:example.com:mcp:weather", std::string(kCardUrl))});
  web->routes["https://example.com/.well-known/ai-catalog.json"] = ok(catalog);
  web->routes["https://xn--bcher-kva.example/.well-known/ai-catalog.json"] = ok(catalog);
  web->routes[std::string(kCardUrl)] = ok(body);

  card::ServerCardClient client(options(web));

  const card::CatalogDiscoveryResult ascii = client.discoverDomain("example.com");
  CHECK(ascii.problems.empty());
  REQUIRE(ascii.cards.size() == 1);
  CHECK(web->requests.front().url == "https://example.com/.well-known/ai-catalog.json");

  web->requests.clear();
  const card::CatalogDiscoveryResult punycode = client.discoverDomain("xn--bcher-kva.example");
  CHECK(punycode.problems.empty());
  REQUIRE(punycode.cards.size() == 1);
  CHECK(web->requests.front().url == "https://xn--bcher-kva.example/.well-known/ai-catalog.json");
}

TEST_CASE("CRD-07: discoverDomain refuses ports, schemes, userinfo, paths, queries, fragments, brackets and invalid host labels before sending a request",
          "[ext][ext_server_card][CRD-N-586]")
{
  const auto web = std::make_shared<FakeWeb>();
  card::ServerCardClient client(options(web));

  const std::vector<std::string> invalidDomains = {
    "example.com:8443",
    "example.com:443",
    "https://example.com",
    "http:example.com",
    "user@example.com",
    "example.com/path",
    "example.com?a=1",
    "example.com#frag",
    "[::1]",
    "example.com\\evil",
    "example.com%2fevil",
    "",
    ".example.com",
    "example..com",
    "example.com.",
    "-example.com",
    "example-.com",
    "evil\xE3\x80\x82"
    "example.com",
  };

  for (const std::string &domain : invalidDomains)
  {
    INFO(domain);
    web->requests.clear();
    const std::optional<card::ServerCardError> error = errorOf([&client, &domain]() -> void { (void)client.discoverDomain(domain); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kInvalidArgument);
    CHECK(web->requests.empty());
  }
}

// ---------------------------------------------------------------------------
// Round-2 re-check regression tests (CRD-*-700..705)
// ---------------------------------------------------------------------------

TEST_CASE("CRD-07: leading base-URL templates, whole-host multi-label DNS variables and literal canonical IPv4 remotes resolve cleanly", "[ext][ext_server_card][CRD-P-700]")
{
  card::Remote bareBase;
  bareBase.url = "{baseUrl}";
  CHECK(card::resolveRemote(bareBase, variables({{"baseUrl", "https://mcp.acme.com"}})).url == "https://mcp.acme.com");
  CHECK(card::resolveRemote(bareBase, variables({{"baseUrl", "https://mcp.acme.com/mcp"}})).url == "https://mcp.acme.com/mcp");

  card::Remote basePath;
  basePath.url = "{baseUrl}/mcp";
  CHECK(card::resolveRemote(basePath, variables({{"baseUrl", "https://mcp.acme.com"}})).url == "https://mcp.acme.com/mcp");
  CHECK(card::resolveRemote(basePath, variables({{"baseUrl", "https://mcp.acme.com/"}})).url == "https://mcp.acme.com/mcp");
  CHECK(card::resolveRemote(basePath, variables({{"baseUrl", "https://mcp.acme.com/v1"}})).url == "https://mcp.acme.com/v1/mcp");
  CHECK(card::resolveRemote(basePath, variables({{"baseUrl", "https://mcp.acme.com/v1/"}})).url == "https://mcp.acme.com/v1/mcp");

  card::Remote baseWithParams;
  baseWithParams.url = "{baseUrl}/tenants/{tenant}/mcp?mode={mode}";
  CHECK(card::resolveRemote(baseWithParams, variables({{"baseUrl", "https://mcp.acme.com:8443/api"}, {"tenant", "team a"}, {"mode", "ro&x=1"}})).url
        == "https://mcp.acme.com:8443/api/tenants/team%20a/mcp?mode=ro%26x%3D1");

  card::Remote baseQuery;
  baseQuery.url = "{baseUrl}?tenant={tenant}";
  CHECK(card::resolveRemote(baseQuery, variables({{"baseUrl", "https://mcp.acme.com/mcp"}, {"tenant", "acme"}})).url == "https://mcp.acme.com/mcp?tenant=acme");

  card::Remote wholeHost;
  wholeHost.url = "https://{host}/mcp";
  CHECK(card::resolveRemote(wholeHost, variables({{"host", "mcp.acme.com"}})).url == "https://mcp.acme.com/mcp");
  CHECK(card::resolveRemote(wholeHost, variables({{"host", "xn--bcher-kva.example"}})).url == "https://xn--bcher-kva.example/mcp");

  card::Remote literalIpv4;
  literalIpv4.url = "https://93.184.216.34/mcp";
  CHECK(card::resolveRemote(literalIpv4, {}).url == "https://93.184.216.34/mcp");

  card::Remote literalLoopbackIpv4;
  literalLoopbackIpv4.url = "https://127.0.0.1:8443/mcp";
  CHECK(card::resolveRemote(literalLoopbackIpv4, {}).url == "https://127.0.0.1:8443/mcp");

  // Loopback plain HTTP is accepted in a leading base variable only with explicit opt-in.
  for (const std::string &loopbackBase : {"http://127.0.0.1:8080", "http://localhost:8080", "http://[::1]:8080"})
  {
    INFO(loopbackBase);
    card::RemoteInputValues loopbackValues = variables({{"baseUrl", loopbackBase}});
    loopbackValues.allowLoopbackHttp = true;
    CHECK(card::resolveRemote(basePath, loopbackValues).url == loopbackBase + "/mcp");
  }
}

TEST_CASE("CRD-07: leading base-URL templates refuse non-HTTPS origins, unsafe base URLs, non-delimiter suffixes and multi-label values in partial host labels",
          "[ext][ext_server_card][CRD-N-700]")
{
  const auto expectRefused = [](const card::Remote &remote, const card::RemoteInputValues &values, std::string_view secretValue) -> void
  {
    const std::optional<card::ServerCardError> error = errorOf([&remote, &values]() -> void { (void)card::resolveRemote(remote, values); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kUnresolvedInput);
    if (!secretValue.empty())
    {
      CHECK(std::string(error->what()).find(secretValue) == std::string::npos);
    }
  };

  card::Remote basePath;
  basePath.url = "{baseUrl}/mcp";
  const std::vector<std::string> badBases = {
    "http://169.254.169.254/latest/meta-data",
    "http://mcp.acme.com",
    "http://127.0.0.1:8080",
    "http://localhost:8080",
    "ftp://mcp.acme.com",
    "https://user:pass@mcp.acme.com",
    "https://mcp.acme.com#frag",
    "https://mcp.acme.com\\evil",
    "https://mcp.acme.com/a/../b",
    "https://mcp.acme.com/a/%2e%2e/b",
    "https://mcp.acme.com?q=1",
    "https://2130706433",
    "https://0x7f000001",
    "https://127.1",
    "https://0177.0.0.1",
    "https://mcp.acme.com.",
  };
  for (const std::string &badBase : badBases)
  {
    INFO(badBase);
    expectRefused(basePath, variables({{"baseUrl", badBase}}), badBase);
  }

  // Even with allowLoopbackHttp enabled, non-loopback plain HTTP origins remain refused.
  for (const std::string &nonLoopbackHttp : {"http://169.254.169.254/latest/meta-data", "http://mcp.acme.com"})
  {
    INFO(nonLoopbackHttp);
    card::RemoteInputValues loopbackValues = variables({{"baseUrl", nonLoopbackHttp}});
    loopbackValues.allowLoopbackHttp = true;
    expectRefused(basePath, loopbackValues, nonLoopbackHttp);
  }

  card::Remote baseQuery;
  baseQuery.url = "{baseUrl}?a=1";
  expectRefused(baseQuery, variables({{"baseUrl", "https://mcp.acme.com?b=2"}}), "mcp.acme.com");

  card::Remote gluedSuffix;
  gluedSuffix.url = "{baseUrl}evil.com/mcp";
  expectRefused(gluedSuffix, variables({{"baseUrl", "https://mcp.acme.com"}}), "mcp.acme.com");

  card::Remote portSuffix;
  portSuffix.url = "{baseUrl}:8443/mcp";
  expectRefused(portSuffix, variables({{"baseUrl", "https://mcp.acme.com"}}), "mcp.acme.com");

  card::Remote partialTenant;
  partialTenant.url = "https://{tenant}.victim.example/mcp";
  expectRefused(partialTenant, variables({{"tenant", "mcp.acme.com"}}), "mcp.acme.com");

  card::Remote prefixLabel;
  prefixLabel.url = "https://{env}-api.example.com/mcp";
  expectRefused(prefixLabel, variables({{"env", "prod.eu"}}), "prod.eu");

  card::Remote suffixLabel;
  suffixLabel.url = "https://api-{env}.example.com/mcp";
  expectRefused(suffixLabel, variables({{"env", "prod.eu"}}), "prod.eu");
}

TEST_CASE("CRD-08: extensionsInfo is trusted when a leading base-URL or whole-host default expands to the card's own HTTPS origin", "[ext][ext_server_card][CRD-P-701]")
{
  const auto web = std::make_shared<FakeWeb>();
  const auto buildCard = [](std::string remoteUrl, std::string varName, std::string defaultVal) -> std::string
  {
    card::Remote remote;
    remote.url = std::move(remoteUrl);
    card::Input input;
    input.defaultValue = std::move(defaultVal);
    remote.variables = std::map<std::string, card::Input> {{std::move(varName), input}};
    remote.extensionsInfo = std::map<std::string, Json> {{std::string(kEventsId), eventsInfo()}};
    return card::ServerCardBuilder("com.acme/weather", "1.2.0", "Forecasts.").remote(remote).build().serialize();
  };

  web->routes["https://mcp.acme.com/base-card"] = ok(buildCard("{baseUrl}/mcp", "baseUrl", "https://mcp.acme.com"));
  web->routes["https://mcp.acme.com/host-card"] = ok(buildCard("https://{host}/mcp", "host", "mcp.acme.com"));
  card::ServerCardClient client(options(web));

  const card::RetrievedServerCard baseCard = client.fetch("https://mcp.acme.com/base-card");
  CHECK(baseCard.extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kTrusted);
  const std::optional<std::map<std::string, Json>> baseInfo = baseCard.trustedExtensionsInfo(0);
  REQUIRE(baseInfo.has_value());
  CHECK(baseInfo->at(std::string(kEventsId)) == eventsInfo());

  const card::RetrievedServerCard hostCard = client.fetch("https://mcp.acme.com/host-card");
  CHECK(hostCard.extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kTrusted);
  const std::optional<std::map<std::string, Json>> hostInfo = hostCard.trustedExtensionsInfo(0);
  REQUIRE(hostInfo.has_value());
  CHECK(hostInfo->at(std::string(kEventsId)) == eventsInfo());
}

TEST_CASE("CRD-08: extensionsInfo is never trusted when a leading base-URL or whole-host default or choice expands to another origin or invalid URL",
          "[ext][ext_server_card][CRD-N-701]")
{
  const auto web = std::make_shared<FakeWeb>();
  const auto buildCard = [](std::string remoteUrl, std::string varName, card::Input input) -> std::string
  {
    card::Remote remote;
    remote.url = std::move(remoteUrl);
    remote.variables = std::map<std::string, card::Input> {{std::move(varName), std::move(input)}};
    remote.extensionsInfo = std::map<std::string, Json> {{std::string(kEventsId), eventsInfo()}};
    return card::ServerCardBuilder("com.acme/weather", "1.2.0", "Forecasts.").remote(remote).build().serialize();
  };

  card::Input otherBase;
  otherBase.defaultValue = "https://other.acme.com";
  web->routes["https://mcp.acme.com/other-base"] = ok(buildCard("{baseUrl}/mcp", "baseUrl", otherBase));

  card::Input choiceOtherBase;
  choiceOtherBase.choices = std::vector<std::string> {"https://other.acme.com"};
  choiceOtherBase.defaultValue = "https://other.acme.com";
  web->routes["https://mcp.acme.com/choice-other-base"] = ok(buildCard("{baseUrl}/mcp", "baseUrl", choiceOtherBase));

  card::Input sameBase;
  sameBase.defaultValue = "https://mcp.acme.com";
  web->routes["https://mcp.acme.com/same-base"] = ok(buildCard("{baseUrl}/mcp", "baseUrl", sameBase));

  card::Input otherHost;
  otherHost.defaultValue = "other.acme.com";
  web->routes["https://mcp.acme.com/other-host"] = ok(buildCard("https://{host}/mcp", "host", otherHost));

  card::Input fragmentBase;
  fragmentBase.defaultValue = "https://attacker.example#victim.example";
  web->routes["https://attacker.example/fragment-base"] = ok(buildCard("{baseUrl}/mcp", "baseUrl", fragmentBase));

  card::Input httpBase;
  httpBase.defaultValue = "http://attacker.example";
  web->routes["https://attacker.example/http-base"] = ok(buildCard("{baseUrl}/mcp", "baseUrl", httpBase));

  card::ServerCardClient client(options(web));

  for (const std::string url : {"https://mcp.acme.com/other-base", "https://mcp.acme.com/choice-other-base", "https://mcp.acme.com/other-host"})
  {
    INFO(url);
    const card::RetrievedServerCard retrieved = client.fetch(url);
    CHECK(retrieved.extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kDifferentOrigin);
    CHECK_FALSE(retrieved.trustedExtensionsInfo(0).has_value());
  }

  // Caller overrides default to another origin: untrusted.
  const card::RetrievedServerCard sameCard = client.fetch("https://mcp.acme.com/same-base");
  CHECK(sameCard.extensionsInfoTrust(0, variables({{"baseUrl", "https://other.acme.com"}})) == card::ExtensionsInfoTrust::kDifferentOrigin);
  CHECK_FALSE(sameCard.trustedExtensionsInfo(0, variables({{"baseUrl", "https://other.acme.com"}})).has_value());

  // Malformed or plain-HTTP card defaults are refused rather than trusted.
  for (const std::string url : {"https://attacker.example/fragment-base", "https://attacker.example/http-base"})
  {
    INFO(url);
    const card::RetrievedServerCard retrieved = client.fetch(url);
    const std::optional<card::ServerCardError> trustErr = errorOf([&retrieved]() -> void { (void)retrieved.extensionsInfoTrust(0); });
    REQUIRE(trustErr.has_value());
    CHECK(trustErr->code() == card::ServerCardErrorCode::kUnresolvedInput);
    const std::optional<card::ServerCardError> infoErr = errorOf([&retrieved]() -> void { (void)retrieved.trustedExtensionsInfo(0); });
    REQUIRE(infoErr.has_value());
    CHECK(infoErr->code() == card::ServerCardErrorCode::kUnresolvedInput);
  }
}

TEST_CASE("CRD-07: host variables, literal non-canonical IPv4 hosts, trailing DNS dots and discoverDomain refuse numeric and inet_aton host literals",
          "[ext][ext_server_card][CRD-N-702]")
{
  const auto expectRefused = [](const card::Remote &remote, const card::RemoteInputValues &values, std::string_view secretValue) -> void
  {
    const std::optional<card::ServerCardError> error = errorOf([&remote, &values]() -> void { (void)card::resolveRemote(remote, values); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kUnresolvedInput);
    if (!secretValue.empty())
    {
      CHECK(std::string(error->what()).find(secretValue) == std::string::npos);
    }
  };

  card::Remote wholeHost;
  wholeHost.url = "https://{host}/mcp";
  const std::vector<std::string> numericAndTrailingDotHosts = {
    "2852039166",
    "2130706433",
    "025177524776",
    "0xa9fea9fe",
    "0x7f000001",
    "127.1",
    "169.254.169.254",
    "127.0.0.1",
    "93.184.216.34",
    "0177.0.0.1",
    "127.0x1",
    "0x7f.0x0.0x0.0x1",
    "mcp.acme.com.",
  };
  for (const std::string &badHost : numericAndTrailingDotHosts)
  {
    INFO(badHost);
    expectRefused(wholeHost, variables({{"host", badHost}}), badHost);
  }

  card::Remote twoLabelVars;
  twoLabelVars.url = "https://{a}.{b}/mcp";
  expectRefused(twoLabelVars, variables({{"a", "127"}, {"b", "1"}}), "127");

  card::Remote templatedIpv4;
  templatedIpv4.url = "https://127.0.0.{octet}/mcp";
  expectRefused(templatedIpv4, variables({{"octet", "1"}}), "");

  card::Remote templatedHex;
  templatedHex.url = "https://0x{hex}/mcp";
  expectRefused(templatedHex, variables({{"hex", "7f000001"}}), "7f000001");

  const std::vector<std::string> badLiteralUrls = {
    "https://2852039166/mcp",
    "https://2130706433/mcp",
    "https://025177524776/mcp",
    "https://0xa9fea9fe/mcp",
    "https://0x7f000001/mcp",
    "https://127.1/mcp",
    "https://0177.0.0.1/mcp",
    "https://example.com./mcp",
  };
  for (const std::string &badUrl : badLiteralUrls)
  {
    INFO(badUrl);
    card::Remote literal;
    literal.url = badUrl;
    expectRefused(literal, {}, "");
  }

  const auto web = std::make_shared<FakeWeb>();
  card::ServerCardClient client(options(web));
  const std::vector<std::string> numericDomains = {
    "127.0.0.1",
    "93.184.216.34",
    "169.254.169.254",
    "2130706433",
    "2852039166",
    "025177524776",
    "0xa9fea9fe",
    "0x7f000001",
    "127.1",
    "0177.0.0.1",
    "127.0x1",
  };
  for (const std::string &domain : numericDomains)
  {
    INFO(domain);
    web->requests.clear();
    const std::optional<card::ServerCardError> error = errorOf([&client, &domain]() -> void { (void)client.discoverDomain(domain); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kInvalidArgument);
    CHECK(web->requests.empty());
  }
}

TEST_CASE("CRD-07: valid literal percent-encoding in path and query templates is preserved alongside encoded variables", "[ext][ext_server_card][CRD-P-703]")
{
  card::Remote remote;
  remote.url = "https://example.com/my%20org/{workspace}/mcp?tag=a%20b&q={q}";
  CHECK(card::resolveRemote(remote, variables({{"workspace", "v1.2"}, {"q", "c%20d"}})).url == "https://example.com/my%20org/v1.2/mcp?tag=a%20b&q=c%2520d");
}

TEST_CASE("CRD-07: path and query template expansion refuses percent-encoded dot segments, malformed or spliced percent escapes, literal encoded slashes and empty path segments",
          "[ext][ext_server_card][CRD-N-703]")
{
  const auto expectRefused = [](std::string urlTemplate, std::map<std::string, std::string> vars) -> void
  {
    INFO(urlTemplate);
    card::Remote remote;
    remote.url = std::move(urlTemplate);
    const std::optional<card::ServerCardError> error = errorOf([&remote, &vars]() -> void { (void)card::resolveRemote(remote, variables(vars)); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kUnresolvedInput);
  };

  // Percent-encoded dot segments (literal and variable-combined).
  expectRefused("https://example.com/api/%2e%2e/mcp", {});
  expectRefused("https://example.com/api/%2E%2E/mcp", {});
  expectRefused("https://example.com/api/.%2e/mcp", {});
  expectRefused("https://example.com/api/%2e./mcp", {});
  expectRefused("https://example.com/api/%2e/mcp", {});
  expectRefused("https://example.com/api/%2e{x}/mcp", {{"x", "."}});
  expectRefused("https://example.com/api/%2e{x}/mcp", {{"x", ""}});
  expectRefused("https://example.com/api/{x}%2e/mcp", {{"x", "."}});
  expectRefused("https://example.com/api/{x}{y}/mcp", {{"x", "."}, {"y", "."}});

  // Literal `%` not followed by two hex digits or spliced across a variable boundary.
  expectRefused("https://example.com/%{id}", {{"id", "2fadmin"}});
  expectRefused("https://example.com/.%2{id}/mcp", {{"id", "e"}});
  expectRefused("https://example.com/api/%2g/mcp", {});
  expectRefused("https://example.com/api/%/mcp", {});
  expectRefused("https://example.com/mcp?a=%{id}", {{"id", "26admin=1"}});
  expectRefused("https://example.com/mcp?a=%2{id}", {{"id", "6admin=1"}});
  expectRefused("https://example.com/mcp?a=%zz", {});

  // Encoded path separators in literal path spans.
  expectRefused("https://example.com/api/%2fadmin/mcp", {});
  expectRefused("https://example.com/api/%2Fadmin/mcp", {});
  expectRefused("https://example.com/api/%5cadmin/mcp", {});
  expectRefused("https://example.com/api/%5Cadmin/mcp", {});

  // Empty value collapsing a non-empty path segment into `//`.
  expectRefused("https://example.com/tenants/{tenant}/mcp", {{"tenant", ""}});
  expectRefused("https://example.com/tenants/{a}{b}/mcp", {{"a", ""}, {"b", ""}});
}

TEST_CASE("CRD-07: cache freshness deducts Age and request-to-response delay on 200 and 304 responses per RFC 9111", "[ext][ext_server_card][CRD-P-704]")
{
  const auto web = std::make_shared<FakeWeb>();
  const std::string body = cardBody(std::string(kRemoteUrl));
  const auto now = std::make_shared<Clock::time_point>(Clock::time_point {} + std::chrono::hours(1));
  const auto step = std::make_shared<int>(0);

  web->routes[std::string(kCardUrl)] = [body, now, step](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
  {
    const int currentStep = (*step)++;
    if (currentStep == 0)
    {
      return {200, {{"ETag", "\"v1\""}, {"Cache-Control", "public, max-age=60"}, {"Age", "40"}}, body};
    }
    if (currentStep == 1)
    {
      REQUIRE(requestHeader(request, "If-None-Match") == std::optional<std::string>("\"v1\""));
      // Advance clock by 15s during the round trip (response_delay = 15s).
      *now += std::chrono::seconds(15);
      return {200, {{"ETag", "\"v2\""}, {"Cache-Control", "public, max-age=60"}}, body};
    }
    REQUIRE(requestHeader(request, "If-None-Match") == std::optional<std::string>("\"v2\""));
    return {304, {{"ETag", "\"v2\""}, {"Cache-Control", "public, max-age=60"}, {"Age", "50"}}, ""};
  };

  card::ServerCardClientOptions clientOptions = options(web);
  clientOptions.clock = [now]() -> Clock::time_point { return *now; };
  card::ServerCardClient client(std::move(clientOptions));

  // Initial 200 with max-age=60 and Age=40 -> 20s remaining freshness.
  (void)client.fetch(std::string(kCardUrl));
  REQUIRE(web->requests.size() == 1);

  *now += std::chrono::seconds(19);
  (void)client.fetch(std::string(kCardUrl));
  CHECK(web->requests.size() == 1);

  // At +20s -> stale; server takes 15s and answers 200 (max-age=60) -> fresh for 45s after response.
  *now += std::chrono::seconds(1);
  (void)client.fetch(std::string(kCardUrl));
  REQUIRE(web->requests.size() == 2);

  *now += std::chrono::seconds(44);
  (void)client.fetch(std::string(kCardUrl));
  CHECK(web->requests.size() == 2);

  // At +45s after response (60s after requestTime) -> stale; 304 with max-age=60 and Age=50 -> 10s fresh.
  *now += std::chrono::seconds(1);
  (void)client.fetch(std::string(kCardUrl));
  REQUIRE(web->requests.size() == 3);

  *now += std::chrono::seconds(9);
  (void)client.fetch(std::string(kCardUrl));
  CHECK(web->requests.size() == 3);

  *now += std::chrono::seconds(1);
  (void)client.fetch(std::string(kCardUrl));
  CHECK(web->requests.size() == 4);
}

TEST_CASE("CRD-07: a 304 with a mismatched ETag never rewrites the stored validator and triggers an unconditional refetch", "[ext][ext_server_card][CRD-N-704]")
{
  const auto bodyForVersion = [](const std::string &version) -> std::string
  {
    card::Remote remote;
    remote.url = std::string(kRemoteUrl);
    return card::ServerCardBuilder("com.example/weather", version, "Forecasts.").remote(remote).build().serialize();
  };

  // Case 1: 304 returns mismatched strong ETag "v2" -> client does not pair "v2" onto "v1"'s body and refetches 200.
  {
    const auto web = std::make_shared<FakeWeb>();
    const std::string bodyV1 = bodyForVersion("1.0.0");
    const std::string bodyV2 = bodyForVersion("2.0.0");
    const auto calls = std::make_shared<int>(0);
    web->routes[std::string(kCardUrl)] = [bodyV1, bodyV2, calls](const auth::DiscoveryHttpRequest &) -> auth::DiscoveryHttpResponse
    {
      const int call = (*calls)++;
      if (call == 0)
      {
        return {200, {{"ETag", "\"v1\""}, {"Cache-Control", "public, max-age=60"}}, bodyV1};
      }
      if (call == 1)
      {
        return {304, {{"ETag", "\"v2\""}, {"Cache-Control", "public, max-age=300"}}, ""};
      }
      return {200, {{"ETag", "\"v2\""}, {"Cache-Control", "public, max-age=60"}}, bodyV2};
    };

    const auto now = std::make_shared<Clock::time_point>(Clock::time_point {} + std::chrono::hours(1));
    card::ServerCardClientOptions clientOptions = options(web);
    clientOptions.clock = [now]() -> Clock::time_point { return *now; };
    card::ServerCardClient client(std::move(clientOptions));

    const card::RetrievedServerCard first = client.fetch(std::string(kCardUrl));
    CHECK(first.card().version() == "1.0.0");
    CHECK(first.etag() == std::optional<std::string>("\"v1\""));

    *now += std::chrono::seconds(61);
    const card::RetrievedServerCard second = client.fetch(std::string(kCardUrl));
    REQUIRE(web->requests.size() == 3);
    CHECK(requestHeader(web->requests[1], "If-None-Match") == std::optional<std::string>("\"v1\""));
    CHECK_FALSE(requestHeader(web->requests[2], "If-None-Match").has_value());
    CHECK(second.card().version() == "2.0.0");
    CHECK(second.etag() == std::optional<std::string>("\"v2\""));
  }

  // Case 2: 304 returns mismatched ETag and unconditional refetch fails -> stored validator stays "v1", never rewritten to "v2".
  {
    const auto web = std::make_shared<FakeWeb>();
    const std::string bodyV1 = bodyForVersion("1.0.0");
    const auto calls = std::make_shared<int>(0);
    web->routes[std::string(kCardUrl)] = [bodyV1, calls](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
    {
      const int call = (*calls)++;
      if (call == 0)
      {
        return {200, {{"ETag", "\"v1\""}, {"Cache-Control", "public, max-age=60"}}, bodyV1};
      }
      if (call == 1)
      {
        return {304, {{"ETag", "\"v2\""}, {"Cache-Control", "public, max-age=300"}}, ""};
      }
      if (call == 2)
      {
        return {500, {}, "internal error"};
      }
      if (requestHeader(request, "If-None-Match") == std::optional<std::string>("\"v1\""))
      {
        return {304, {{"ETag", "\"v1\""}, {"Cache-Control", "public, max-age=60"}}, ""};
      }
      return {500, {}, "unexpected validator"};
    };

    const auto now = std::make_shared<Clock::time_point>(Clock::time_point {} + std::chrono::hours(1));
    card::ServerCardClientOptions clientOptions = options(web);
    clientOptions.clock = [now]() -> Clock::time_point { return *now; };
    card::ServerCardClient client(std::move(clientOptions));

    (void)client.fetch(std::string(kCardUrl));
    *now += std::chrono::seconds(61);
    const std::optional<card::ServerCardError> err = errorOf([&client]() -> void { (void)client.fetch(std::string(kCardUrl)); });
    REQUIRE(err.has_value());
    CHECK(err->code() == card::ServerCardErrorCode::kHttpFailure);
    REQUIRE(web->requests.size() == 3);
    CHECK_FALSE(requestHeader(web->requests[2], "If-None-Match").has_value());

    // Subsequent fetch must still validate with "v1", never poisoned "v2".
    const card::RetrievedServerCard recovered = client.fetch(std::string(kCardUrl));
    REQUIRE(web->requests.size() == 4);
    CHECK(requestHeader(web->requests[3], "If-None-Match") == std::optional<std::string>("\"v1\""));
    CHECK(recovered.card().version() == "1.0.0");
    CHECK(recovered.etag() == std::optional<std::string>("\"v1\""));
  }

  // Case 3: Weak validator on 304 does not match strong stored validator "v1".
  {
    const auto web = std::make_shared<FakeWeb>();
    const std::string bodyV1 = bodyForVersion("1.0.0");
    const std::string bodyV2 = bodyForVersion("2.0.0");
    const auto calls = std::make_shared<int>(0);
    web->routes[std::string(kCardUrl)] = [bodyV1, bodyV2, calls](const auth::DiscoveryHttpRequest &) -> auth::DiscoveryHttpResponse
    {
      const int call = (*calls)++;
      if (call == 0)
      {
        return {200, {{"ETag", "\"v1\""}, {"Cache-Control", "public, max-age=60"}}, bodyV1};
      }
      if (call == 1)
      {
        return {304, {{"ETag", "W/\"v1\""}, {"Cache-Control", "public, max-age=300"}}, ""};
      }
      return {200, {{"ETag", "\"v2\""}, {"Cache-Control", "public, max-age=60"}}, bodyV2};
    };

    const auto now = std::make_shared<Clock::time_point>(Clock::time_point {} + std::chrono::hours(1));
    card::ServerCardClientOptions clientOptions = options(web);
    clientOptions.clock = [now]() -> Clock::time_point { return *now; };
    card::ServerCardClient client(std::move(clientOptions));

    (void)client.fetch(std::string(kCardUrl));
    *now += std::chrono::seconds(61);
    const card::RetrievedServerCard updated = client.fetch(std::string(kCardUrl));
    REQUIRE(web->requests.size() == 3);
    CHECK_FALSE(requestHeader(web->requests[2], "If-None-Match").has_value());
    CHECK(updated.card().version() == "2.0.0");
    CHECK(updated.etag() == std::optional<std::string>("\"v2\""));
  }
}

TEST_CASE("CRD-07: an in-flight 304 revalidation never resurrects a concurrently no-store-evicted card or overwrites a newer 200 entry", "[ext][ext_server_card][CRD-N-705]")
{
  const auto bodyForVersion = [](const std::string &version) -> std::string
  {
    card::Remote remote;
    remote.url = std::string(kRemoteUrl);
    return card::ServerCardBuilder("com.example/weather", version, "Forecasts.").remote(remote).build().serialize();
  };

  struct RaceState
  {
    std::mutex mutex;
    std::condition_variable cv;
    Clock::time_point now = Clock::time_point {} + std::chrono::hours(1);
    int callCount = 0;
    bool slowRevalidateEntered = false;
    bool releaseSlowRevalidate = false;
    bool slowWaitTimedOut = false;
    std::vector<auth::DiscoveryHttpRequest> requests;
    std::optional<std::string> workerVersion;
    std::optional<std::string> workerError;
  };

  struct ThreadJoinGuard
  {
    std::shared_ptr<RaceState> state;
    std::thread worker;
    ~ThreadJoinGuard()
    {
      if (state != nullptr)
      {
        {
          const std::scoped_lock lock(state->mutex);
          state->releaseSlowRevalidate = true;
        }
        state->cv.notify_all();
      }
      if (worker.joinable())
      {
        worker.join();
      }
    }
  };

  // Sub-test A: Concurrent 304 must not resurrect an entry evicted by no-store.
  {
    const auto state = std::make_shared<RaceState>();
    const std::string bodyV1 = bodyForVersion("1.0.0");
    const std::string bodyV2 = bodyForVersion("2.0.0");

    card::ServerCardClientOptions clientOptions;
    clientOptions.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
    clientOptions.clock = [state]() -> Clock::time_point
    {
      const std::scoped_lock lock(state->mutex);
      return state->now;
    };
    clientOptions.httpFetcher = [state, bodyV1, bodyV2](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
    {
      int call = 0;
      {
        const std::scoped_lock lock(state->mutex);
        state->requests.push_back(request);
        call = state->callCount++;
      }
      if (call == 0)
      {
        return {200, {{"ETag", "\"v1\""}, {"Cache-Control", "public, max-age=60"}}, bodyV1};
      }
      if (call == 1)
      {
        // Worker thread's slow 304 revalidation pauses while main thread evicts with no-store.
        std::unique_lock lock(state->mutex);
        state->slowRevalidateEntered = true;
        state->cv.notify_all();
        const bool released = state->cv.wait_for(lock, std::chrono::seconds(5), [&state]() -> bool { return state->releaseSlowRevalidate; });
        if (!released)
        {
          state->slowWaitTimedOut = true;
        }
        return {304, {{"ETag", "\"v1\""}, {"Cache-Control", "public, max-age=300"}}, ""};
      }
      if (call == 2)
      {
        return {304, {{"ETag", "\"v1\""}, {"Cache-Control", "no-store"}}, ""};
      }
      return {200, {{"ETag", "\"v2\""}, {"Cache-Control", "public, max-age=60"}}, bodyV2};
    };

    card::ServerCardClient client(std::move(clientOptions));
    (void)client.fetch(std::string(kCardUrl));
    {
      const std::scoped_lock lock(state->mutex);
      state->now += std::chrono::seconds(61);
    }

    {
      ThreadJoinGuard guard {state,
                             std::thread(
                               [&client, state]() -> void
                               {
                                 try
                                 {
                                   const card::RetrievedServerCard result = client.fetch(std::string(kCardUrl));
                                   const std::scoped_lock lock(state->mutex);
                                   state->workerVersion = result.card().version();
                                 }
                                 catch (const std::exception &error)
                                 {
                                   const std::scoped_lock lock(state->mutex);
                                   state->workerError = error.what();
                                 }
                               })};

      bool entered = false;
      {
        std::unique_lock lock(state->mutex);
        entered = state->cv.wait_for(lock, std::chrono::seconds(5), [&state]() -> bool { return state->slowRevalidateEntered; });
      }
      REQUIRE(entered);

      // Main thread receives 304 with no-store, evicting the cached card while worker is still in flight.
      (void)client.fetch(std::string(kCardUrl));

      {
        const std::scoped_lock lock(state->mutex);
        state->releaseSlowRevalidate = true;
      }
      state->cv.notify_all();
    }

    CHECK_FALSE(state->slowWaitTimedOut);
    CHECK_FALSE(state->workerError.has_value());
    CHECK(state->workerVersion == std::optional<std::string>("1.0.0"));

    // Cache must remain empty: next fetch sends an unconditional GET and gets v2.
    const card::RetrievedServerCard afterRace = client.fetch(std::string(kCardUrl));
    REQUIRE(state->requests.size() == 4);
    CHECK_FALSE(requestHeader(state->requests[3], "If-None-Match").has_value());
    CHECK(afterRace.card().version() == "2.0.0");
    CHECK(afterRace.etag() == std::optional<std::string>("\"v2\""));
  }

  // Sub-test B: Concurrent 304 must not overwrite a newer 200 entry stored while it was in flight.
  {
    const auto state = std::make_shared<RaceState>();
    const std::string bodyV1 = bodyForVersion("1.0.0");
    const std::string bodyV2 = bodyForVersion("2.0.0");

    card::ServerCardClientOptions clientOptions;
    clientOptions.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
    clientOptions.clock = [state]() -> Clock::time_point
    {
      const std::scoped_lock lock(state->mutex);
      return state->now;
    };
    clientOptions.httpFetcher = [state, bodyV1, bodyV2](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
    {
      int call = 0;
      {
        const std::scoped_lock lock(state->mutex);
        state->requests.push_back(request);
        call = state->callCount++;
      }
      if (call == 0)
      {
        return {200, {{"ETag", "\"v1\""}, {"Cache-Control", "public, max-age=60"}}, bodyV1};
      }
      if (call == 1)
      {
        std::unique_lock lock(state->mutex);
        state->slowRevalidateEntered = true;
        state->cv.notify_all();
        const bool released = state->cv.wait_for(lock, std::chrono::seconds(5), [&state]() -> bool { return state->releaseSlowRevalidate; });
        if (!released)
        {
          state->slowWaitTimedOut = true;
        }
        return {304, {{"ETag", "\"v1\""}, {"Cache-Control", "public, max-age=300"}}, ""};
      }
      return {200, {{"ETag", "\"v2\""}, {"Cache-Control", "public, max-age=300"}}, bodyV2};
    };

    card::ServerCardClient client(std::move(clientOptions));
    (void)client.fetch(std::string(kCardUrl));
    {
      const std::scoped_lock lock(state->mutex);
      state->now += std::chrono::seconds(61);
    }

    {
      ThreadJoinGuard guard {state,
                             std::thread(
                               [&client, state]() -> void
                               {
                                 try
                                 {
                                   const card::RetrievedServerCard result = client.fetch(std::string(kCardUrl));
                                   const std::scoped_lock lock(state->mutex);
                                   state->workerVersion = result.card().version();
                                 }
                                 catch (const std::exception &error)
                                 {
                                   const std::scoped_lock lock(state->mutex);
                                   state->workerError = error.what();
                                 }
                               })};

      bool entered = false;
      {
        std::unique_lock lock(state->mutex);
        entered = state->cv.wait_for(lock, std::chrono::seconds(5), [&state]() -> bool { return state->slowRevalidateEntered; });
      }
      REQUIRE(entered);

      // Main thread stores a newer 200 ("v2") while worker's 304 ("v1") is still in flight.
      const card::RetrievedServerCard newer = client.fetch(std::string(kCardUrl));
      CHECK(newer.card().version() == "2.0.0");

      {
        const std::scoped_lock lock(state->mutex);
        state->releaseSlowRevalidate = true;
      }
      state->cv.notify_all();
    }

    CHECK_FALSE(state->slowWaitTimedOut);
    CHECK_FALSE(state->workerError.has_value());
    CHECK(state->workerVersion == std::optional<std::string>("1.0.0"));

    // Next fetch must serve the fresh "v2" from cache, never overwritten by worker's stale "v1".
    const card::RetrievedServerCard cachedAfterRace = client.fetch(std::string(kCardUrl));
    CHECK(state->requests.size() == 3);
    CHECK(cachedAfterRace.card().version() == "2.0.0");
    CHECK(cachedAfterRace.etag() == std::optional<std::string>("\"v2\""));
  }
}

namespace
{

struct RebindListener
{
  RebindListener()
    : acceptor(ioContext, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0))
    , acceptedConnections(std::make_shared<std::atomic<int>>(0))
  {
    startAccept();
    worker = std::thread([this]() -> void { ioContext.run(); });
  }

  ~RebindListener()
  {
    boost::system::error_code ignored;
    acceptor.close(ignored);
    ioContext.stop();
    if (worker.joinable())
    {
      worker.join();
    }
  }

  RebindListener(const RebindListener &) = delete;
  RebindListener(RebindListener &&) = delete;
  auto operator=(const RebindListener &) -> RebindListener & = delete;
  auto operator=(RebindListener &&) -> RebindListener & = delete;

  [[nodiscard]] auto port() const -> std::uint16_t { return acceptor.local_endpoint().port(); }

  auto startAccept() -> void
  {
    auto socket = std::make_shared<boost::asio::ip::tcp::socket>(ioContext);
    acceptor.async_accept(*socket,
                          [this, socket, counter = acceptedConnections](const boost::system::error_code &error) -> void
                          {
                            if (!error)
                            {
                              counter->fetch_add(1);
                              boost::system::error_code closeError;
                              socket->close(closeError);
                              startAccept();
                            }
                          });
  }

  boost::asio::io_context ioContext;
  boost::asio::ip::tcp::acceptor acceptor;
  std::shared_ptr<std::atomic<int>> acceptedConnections;
  std::thread worker;
};

}  // namespace

TEST_CASE("CRD-07: ServerCardClient blocks trailing-dot localhost names and IPv6 transition literals before DNS", "[ext][ext_server_card][CRD-N-311]")
{
  for (const std::string url : {
         "https://localhost./mcp/server-card",
         "https://sub.localhost./mcp/server-card",
         "https://[64:ff9b::127.0.0.1]/mcp/server-card",
         "https://[2002:7f00:0001::]/mcp/server-card",
         "https://[fe80::1%25eth0]/mcp/server-card",
       })
  {
    INFO(url);
    const auto web = std::make_shared<FakeWeb>();
    int dnsCalls = 0;
    card::ServerCardClientOptions clientOptions = options(web);
    clientOptions.dnsResolver = [&dnsCalls](std::string_view) -> std::vector<std::string>
    {
      ++dnsCalls;
      return {"93.184.216.34"};
    };
    card::ServerCardClient client(std::move(clientOptions));

    const std::optional<card::ServerCardError> error = errorOf([&client, &url]() -> void { (void)client.fetch(url); });
    REQUIRE(error.has_value());
    const bool expectedCode = error->code() == card::ServerCardErrorCode::kSecurityPolicy || error->code() == card::ServerCardErrorCode::kInvalidArgument;
    CHECK(expectedCode);
    CHECK(dnsCalls == 0);
    CHECK(web->requests.empty());
  }
}

TEST_CASE("CRD-07: ServerCardClient built-in fetcher blocks DNS rebinding to loopback before connecting", "[ext][ext_server_card][CRD-N-313]")
{
  const RebindListener listener;
  const auto resolverCalls = std::make_shared<std::atomic<int>>(0);
  card::ServerCardClientOptions clientOptions;
  clientOptions.dnsResolver = [resolverCalls](std::string_view) -> std::vector<std::string>
  {
    resolverCalls->fetch_add(1);
    return std::vector<std::string> {"127.0.0.1"};
  };
  card::ServerCardClient client(std::move(clientOptions));

  const std::string url = "https://rebind.example:" + std::to_string(listener.port()) + "/mcp/server-card";
  const std::optional<card::ServerCardError> error = errorOf([&client, &url]() -> void { (void)client.fetch(url); });
  REQUIRE(error.has_value());
  REQUIRE(error->code() == card::ServerCardErrorCode::kSecurityPolicy);
  REQUIRE(resolverCalls->load() == 1);
  REQUIRE(listener.acceptedConnections->load() == 0);
}

TEST_CASE("CRD-07: ServerCardClient built-in fetcher connects to an allowed address of a dual-homed host in one DNS lookup while custom fetchers keep strict preflight",
          "[ext][ext_server_card][CRD-P-680]")
{
  // Part 1: built-in fetcher resolves DNS once and connects to the allowed address when a
  // dual-homed host also advertises blocked private/link-local addresses.
  {
    const std::string body = cardBody(std::string(kRemoteUrl));
    mcp::transport::http::HttpServerOptions serverOptions;
    serverOptions.endpoint.bindAddress = "127.0.0.1";
    serverOptions.endpoint.port = 0;
    mcp::transport::http::HttpServerRuntime server(serverOptions);
    const auto requests = std::make_shared<std::atomic<int>>(0);
    server.setRequestHandler(
      [requests, body](const mcp::transport::http::ServerRequest &) -> mcp::transport::http::ServerResponse
      {
        requests->fetch_add(1);
        mcp::transport::http::ServerResponse response;
        response.statusCode = 200;
        response.headers.push_back(mcp::transport::http::Header {"Content-Type", "application/json"});
        response.body = body;
        return response;
      });
    server.start();
    struct StopGuard
    {
      mcp::transport::http::HttpServerRuntime *target;
      ~StopGuard() noexcept { target->stop(); }
    };
    const StopGuard stopGuard {&server};

    const auto resolverCalls = std::make_shared<std::atomic<int>>(0);
    card::ServerCardClientOptions clientOptions;
    clientOptions.securityPolicy.allowLoopbackHttp = true;
    clientOptions.dnsResolver = [resolverCalls](std::string_view) -> std::vector<std::string>
    {
      resolverCalls->fetch_add(1);
      return {"10.255.255.1", "169.254.169.254", "127.0.0.1"};
    };
    card::ServerCardClient client(std::move(clientOptions));

    const std::string url = "http://localhost:" + std::to_string(server.localPort()) + "/mcp/server-card";
    const card::RetrievedServerCard retrieved = client.fetch(url);
    REQUIRE(retrieved.card().name() == "com.example/weather");
    REQUIRE(resolverCalls->load() == 1);
    REQUIRE(requests->load() == 1);
  }

  // Part 2: custom fetcher keeps strict preflight and rejects dual-homed hosts containing a blocked IP.
  {
    const auto web = std::make_shared<FakeWeb>();
    card::ServerCardClientOptions clientOptions = options(web);
    clientOptions.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"10.0.0.1", "93.184.216.34"}; };
    card::ServerCardClient client(std::move(clientOptions));

    const std::optional<card::ServerCardError> error = errorOf([&client]() -> void { (void)client.fetch("https://dual.example/mcp/server-card"); });
    REQUIRE(error.has_value());
    REQUIRE(error->code() == card::ServerCardErrorCode::kSecurityPolicy);
    REQUIRE(web->requests.empty());
  }
}
