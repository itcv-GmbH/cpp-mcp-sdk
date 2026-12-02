// JWV-09 (JWKS retrieval, cache, refetch throttle, outage rule) of plan section 6.8, plus the
// cache side of JWV-12 (retrievals run on the calling thread).

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/discovery_header.hpp>
#include <mcp/auth/jwt/all.hpp>
#include <mcp/transport/all.hpp>

#include "auth_oauth_client_jwt_test_support.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

using namespace jwt_test;  // NOLINT(google-build-using-namespace)
using jwt::VerificationFailure;
using std::chrono::seconds;

/// Answers per URL, for redirect scenarios. Shared state, copied into the fetcher.
class RoutingEndpoint
{
public:
  struct Route
  {
    std::uint16_t status = 200;
    std::vector<mcp::auth::DiscoveryHeader> headers;
    std::string body;
  };

  struct State
  {
    std::mutex mutex;
    std::map<std::string, Route> routes;
    std::vector<std::string> urls;
  };

  RoutingEndpoint()
    : state_(std::make_shared<State>())
  {
  }

  auto route(std::string url, Route answer) -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->routes[std::move(url)] = std::move(answer);
  }

  [[nodiscard]] auto fetcher() const -> mcp::auth::DiscoveryHttpFetcher
  {
    const std::shared_ptr<State> state = state_;
    return [state](const mcp::auth::DiscoveryHttpRequest &request) -> mcp::auth::DiscoveryHttpResponse
    {
      const std::scoped_lock lock(state->mutex);
      state->urls.push_back(request.url);
      const auto found = state->routes.find(request.url);
      mcp::auth::DiscoveryHttpResponse response;
      if (found == state->routes.end())
      {
        response.statusCode = 404;
        return response;
      }

      response.statusCode = found->second.status;
      response.headers = found->second.headers;
      response.body = found->second.body;
      return response;
    };
  }

  [[nodiscard]] auto urls() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->urls;
  }

private:
  std::shared_ptr<State> state_;
};

auto redirectTo(std::string location) -> RoutingEndpoint::Route
{
  RoutingEndpoint::Route route;
  route.status = 302;
  route.headers.push_back(mcp::auth::DiscoveryHeader {"Location", std::move(location)});
  return route;
}

auto serving(std::string body) -> RoutingEndpoint::Route
{
  RoutingEndpoint::Route route;
  route.body = std::move(body);
  return route;
}

auto rotatedToken() -> std::string
{
  return token(header(secondRsaKey(), "rsa-2"), claims(), secondRsaKey());
}

auto requireConstructionRefused(const jwt::JwksCacheOptions &options) -> void
{
  REQUIRE_THROWS_AS(jwt::JwksCache(options), std::invalid_argument);
}

}  // namespace

// ------------------------------------------------------------------------------ positive, JWV-09

TEST_CASE("JWV retrieves the JWKS once from the configured HTTPS URI and serves later tokens from cache", "[jwv][JWV-P-300][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  requireAccepted(fixture.verify(ecToken()));
  fixture.clocks.advance(seconds(599));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.urls() == std::vector<std::string> {std::string(kJwksUri)});
}

TEST_CASE("JWV picks up a rotated signing key with exactly one refetch", "[jwv][JWV-P-301][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId))}));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 1U);

  // The authorization server starts signing with a new key and publishes both.
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId)), secondRsaKey().publicJwk("rsa-2")}));
  fixture.clocks.advance(seconds(31));
  requireAccepted(fixture.verify(rotatedToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 2U);

  // A still-valid token signed with the old key keeps verifying, without another fetch.
  requireAccepted(fixture.verify(rsaToken()));
  requireAccepted(fixture.verify(rotatedToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV refreshes the key set once the refresh interval has passed", "[jwv][JWV-P-302][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  fixture.clocks.advance(seconds(599));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
  fixture.clocks.advance(seconds(1));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV keeps verifying with cached keys while the JWKS endpoint is down within the maximum age", "[jwv][JWV-P-303][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  fixture.endpoint.setDown(true);
  fixture.clocks.advance(seconds(700));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
  fixture.clocks.advance(seconds(2800));
  requireAccepted(fixture.verify(ecToken()));
}

TEST_CASE("JWV verifies again once the JWKS endpoint recovers after the maximum age", "[jwv][JWV-P-304][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  fixture.endpoint.setDown(true);
  fixture.clocks.advance(seconds(3600));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetExpired);
  fixture.endpoint.setDown(false);
  fixture.clocks.advance(seconds(30));
  requireAccepted(fixture.verify(rsaToken()));
}

TEST_CASE("JWV follows a same-origin redirect under the discovery policy", "[jwv][JWV-P-305][JWV-09]")
{
  VerifierFixture fixture;
  RoutingEndpoint routes;
  routes.route(std::string(kJwksUri), redirectTo("/keys/current"));
  routes.route("https://as.example.com/keys/current", serving(defaultJwks()));
  fixture.cacheOptions.httpFetcher = routes.fetcher();
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(routes.urls() == std::vector<std::string> {std::string(kJwksUri), "https://as.example.com/keys/current"});
}

TEST_CASE("JWV shares one in-flight retrieval between concurrent lookups of a new key", "[jwv][JWV-P-306][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId))}));
  requireAccepted(fixture.verify(rsaToken()));
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId)), secondRsaKey().publicJwk("rsa-2")}));
  fixture.endpoint.setDelay(std::chrono::milliseconds(200));
  fixture.clocks.advance(seconds(31));

  const std::string tokenText = rotatedToken();
  const std::shared_ptr<jwt::AccessTokenVerifier> verifier = fixture.verifier;
  auto outcomes = std::make_shared<std::vector<jwt::VerificationOutcome>>(8U);
  std::vector<std::thread> workers;
  for (std::size_t index = 0; index < outcomes->size(); ++index)
  {
    workers.emplace_back([verifier, outcomes, index, tokenText]() -> void { (*outcomes)[index] = verifier->verify(tokenText, kAudience, {}); });
  }

  for (std::thread &worker : workers)
  {
    worker.join();
  }

  for (const jwt::VerificationOutcome &outcome : *outcomes)
  {
    requireAccepted(outcome);
  }

  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV uses a JWK's n and e and ignores its x5c chain", "[jwv][JWV-P-307][JWV-09]")
{
  VerifierFixture fixture;
  JsonValue jwk = rsaKey().publicJwk(std::string(kRsaKeyId));
  jwk["x5c"] = JsonValue::array();
  jwk["x5c"].push_back("MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAnot-a-certificate");
  jwk["x5t"] = "not-a-thumbprint";
  fixture.endpoint.serve(jwks({jwk}));
  requireAccepted(fixture.verify(rsaToken()));
}

TEST_CASE("JWV retrieves keys on the thread that calls verify", "[jwv][JWV-P-308][JWV-12]")
{
  VerifierFixture fixture;
  fixture.build();
  const std::shared_ptr<jwt::AccessTokenVerifier> verifier = fixture.verifier;
  const std::string tokenText = rsaToken();
  auto outcome = std::make_shared<std::optional<jwt::VerificationOutcome>>();
  auto callerThread = std::make_shared<std::thread::id>();
  std::thread caller(
    [verifier, outcome, callerThread, tokenText]() -> void
    {
      *callerThread = std::this_thread::get_id();
      *outcome = verifier->verify(tokenText, kAudience, {});
    });
  caller.join();

  requireAccepted(**outcome);
  REQUIRE(fixture.endpoint.threads() == std::vector<std::thread::id> {*callerThread});
}

// ------------------------------------------------------------------------------ negative, JWV-09

TEST_CASE("JWV refetches at most once per interval for unknown kids", "[jwv][JWV-N-300][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  fixture.clocks.advance(seconds(31));
  requireRefused(fixture.verify(token(header(rsaKey(), "rotated-a"), claims(), rsaKey())), VerificationFailure::kUnknownKey);
  REQUIRE(fixture.endpoint.fetchCount() == 2U);

  fixture.clocks.advance(seconds(10));
  requireRefused(fixture.verify(token(header(rsaKey(), "rotated-b"), claims(), rsaKey())), VerificationFailure::kUnknownKey);
  requireRefused(fixture.verify(token(header(rsaKey(), "rotated-a"), claims(), rsaKey())), VerificationFailure::kUnknownKey);
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV refuses an uncached kid while the JWKS endpoint is down", "[jwv][JWV-N-301][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  fixture.endpoint.setDown(true);
  fixture.clocks.advance(seconds(31));
  requireRefused(fixture.verify(rotatedToken()), VerificationFailure::kUnknownKey);
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV refuses every token once the cached set exceeds the maximum age during an outage", "[jwv][JWV-N-302][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  fixture.endpoint.setDown(true);
  fixture.clocks.advance(seconds(3599));
  requireAccepted(fixture.verify(rsaToken()));
  fixture.clocks.advance(seconds(1));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetExpired);
  requireRefused(fixture.verify(ecToken()), VerificationFailure::kKeySetExpired);
}

TEST_CASE("JWV refuses every token while the JWKS endpoint is down and nothing is cached", "[jwv][JWV-N-303][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.setDown(true);
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  requireRefused(fixture.verify(ecToken()), VerificationFailure::kKeySetUnavailable);
  // Retries are spaced by the minimum fetch interval.
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
  fixture.clocks.advance(seconds(30));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV refuses a plain-HTTP or non-HTTP jwks_uri before any fetch", "[jwv][JWV-N-304][JWV-09]")
{
  VerifierFixture fixture;
  for (const std::string_view uri : {std::string_view("http://as.example.com/jwks"),
                                     std::string_view("ftp://as.example.com/jwks"),
                                     std::string_view("file:///etc/passwd"),
                                     std::string_view("/jwks"),
                                     std::string_view("")})
  {
    CAPTURE(uri);
    jwt::JwksCacheOptions options = fixture.cacheOptions;
    options.jwksUri = std::string(uri);
    requireConstructionRefused(options);
  }

  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses a redirect from HTTPS to HTTP without contacting the target", "[jwv][JWV-N-305][JWV-09]")
{
  VerifierFixture fixture;
  RoutingEndpoint routes;
  routes.route(std::string(kJwksUri), redirectTo("http://as.example.com/jwks"));
  routes.route("http://as.example.com/jwks", serving(defaultJwks()));
  fixture.cacheOptions.httpFetcher = routes.fetcher();
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  REQUIRE(routes.urls() == std::vector<std::string> {std::string(kJwksUri)});
}

TEST_CASE("JWV refuses a cross-origin redirect without contacting the target", "[jwv][JWV-N-306][JWV-09]")
{
  VerifierFixture fixture;
  RoutingEndpoint routes;
  routes.route(std::string(kJwksUri), redirectTo("https://keys.attacker.example/jwks"));
  routes.route("https://keys.attacker.example/jwks", serving(defaultJwks()));
  fixture.cacheOptions.httpFetcher = routes.fetcher();
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  REQUIRE(routes.urls() == std::vector<std::string> {std::string(kJwksUri)});
}

TEST_CASE("JWV refuses a JWKS response above the size limit", "[jwv][JWV-N-307][JWV-09]")
{
  VerifierFixture fixture;
  const std::string document = defaultJwks();
  fixture.cacheOptions.maxDocumentBytes = document.size() + 16U;
  fixture.endpoint.serve(document + std::string(17U, ' '));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  // Control: at the limit the same keys are accepted.
  fixture.endpoint.serve(document + std::string(16U, ' '));
  fixture.clocks.advance(seconds(30));
  requireAccepted(fixture.verify(rsaToken()));
}

TEST_CASE("JWV refuses a JWKS response with a status other than 200", "[jwv][JWV-N-308][JWV-09]")
{
  for (const std::uint16_t status : {std::uint16_t {204}, std::uint16_t {404}, std::uint16_t {500}, std::uint16_t {503}})
  {
    CAPTURE(status);
    VerifierFixture fixture;
    fixture.endpoint.respond(status, {}, defaultJwks());
    requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  }
}

TEST_CASE("JWV refuses a jwks_uri that resolves to a private or loopback address before fetching", "[jwv][JWV-N-309][JWV-09]")
{
  for (const std::string_view address : {std::string_view("10.0.0.5"), std::string_view("127.0.0.1"), std::string_view("169.254.169.254"), std::string_view("::1")})
  {
    CAPTURE(address);
    VerifierFixture fixture;
    const std::string resolved(address);
    fixture.cacheOptions.dnsResolver = [resolved](std::string_view /*host*/) -> std::vector<std::string> { return {resolved}; };
    requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
    REQUIRE(fixture.endpoint.fetchCount() == 0U);
  }
}

TEST_CASE("JWV cannot use a JWK that offers only an x5c chain", "[jwv][JWV-N-310][JWV-09]")
{
  VerifierFixture fixture;
  JsonValue jwk = JsonValue::object();
  jwk["kty"] = "RSA";
  jwk["kid"] = std::string(kRsaKeyId);
  jwk["x5c"] = JsonValue::array();
  jwk["x5c"].push_back("MIIC+DCCAeCgAwIBAgIJBIGjYW6hFpn2MA0GCSqGSIb3DQEBBQUAMCMxITAfBgNVBAMTGGN1c3RvbWVy");
  fixture.endpoint.serve(jwks({jwk}));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kUnknownKey);
}

TEST_CASE("JWV refuses a JWKS document with more members than the key limit", "[jwv][JWV-N-311][JWV-09]")
{
  VerifierFixture fixture;
  fixture.cacheOptions.maxKeys = 4U;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId)),
                               ecKey().publicJwk(std::string(kEcKeyId)),
                               secondRsaKey().publicJwk("a"),
                               secondEcKey().publicJwk("b"),
                               thirdEcKey().publicJwk("c")}));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
}

TEST_CASE("JWV refuses inconsistent cache and verifier configuration", "[jwv][JWV-N-312][JWV-09]")
{
  VerifierFixture fixture;
  jwt::JwksCacheOptions options = fixture.cacheOptions;
  options.refreshInterval = seconds(0);
  requireConstructionRefused(options);
  options = fixture.cacheOptions;
  options.maximumAge = seconds(599);
  requireConstructionRefused(options);
  options = fixture.cacheOptions;
  options.minimumFetchInterval = seconds(-1);
  requireConstructionRefused(options);
  options = fixture.cacheOptions;
  options.maxDocumentBytes = 0U;
  requireConstructionRefused(options);
  options = fixture.cacheOptions;
  options.jwksUri = " https://as.example.com/jwks";
  requireConstructionRefused(options);

  jwt::AccessTokenVerifierOptions verifierOptions = fixture.options;
  REQUIRE_THROWS_AS(jwt::AccessTokenVerifier(verifierOptions), std::invalid_argument);
  verifierOptions.keys = std::make_shared<const jwt::JwksCache>(fixture.cacheOptions);
  verifierOptions.issuer = "  ";
  REQUIRE_THROWS_AS(jwt::AccessTokenVerifier(verifierOptions), std::invalid_argument);
  verifierOptions.issuer = std::string(kIssuer);
  verifierOptions.algorithms.clear();
  REQUIRE_THROWS_AS(jwt::AccessTokenVerifier(verifierOptions), std::invalid_argument);
  verifierOptions.algorithms = {jose::JwsAlgorithm::kRs256};
  verifierOptions.leeway = seconds(-1);
  REQUIRE_THROWS_AS(jwt::AccessTokenVerifier(verifierOptions), std::invalid_argument);
  verifierOptions.leeway = seconds(0);
  verifierOptions.audiences = {""};
  REQUIRE_THROWS_AS(jwt::AccessTokenVerifier(verifierOptions), std::invalid_argument);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses a key the authorization server removed once the cache refreshes", "[jwv][JWV-N-313][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId)), secondRsaKey().publicJwk("rsa-2")}));
  requireAccepted(fixture.verify(rotatedToken()));
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId))}));
  fixture.clocks.advance(seconds(600));
  requireRefused(fixture.verify(rotatedToken()), VerificationFailure::kUnknownKey);
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV keeps the cached set when a refresh returns an unusable document", "[jwv][JWV-N-314][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId))}));
  requireAccepted(fixture.verify(rsaToken()));
  // A broken response must neither erase the cached keys nor introduce keys from it.
  fixture.endpoint.serve(R"({"keys":[)" + compact(secondRsaKey().publicJwk("rsa-2")) + R"(],"keys":[]})");
  fixture.clocks.advance(seconds(600));
  requireRefused(fixture.verify(rotatedToken()), VerificationFailure::kUnknownKey);
  requireAccepted(fixture.verify(rsaToken()));
}

#if MCP_SDK_ENABLE_TLS

namespace
{

auto tlsFixturePath(const std::string &name) -> std::string
{
  return std::string(MCP_TEST_TLS_FIXTURE_DIR) + "/" + name;
}

/// A loopback HTTPS server presenting the test certificate for "localhost", issued by the test
/// CA that no system trust store contains. It counts the HTTP requests that reach it.
struct LoopbackJwksServer
{
  LoopbackJwksServer()
    : requests(std::make_shared<std::atomic<int>>(0))
  {
    mcp::transport::http::HttpServerOptions options;
    options.endpoint.path = "/jwks";
    options.endpoint.bindAddress = "127.0.0.1";
    options.endpoint.bindLocalhostOnly = true;
    options.endpoint.port = 0;
    mcp::transport::http::ServerTlsConfiguration tls;
    tls.certificateChainFile = tlsFixturePath("tls-localhost-cert.pem");
    tls.privateKeyFile = tlsFixturePath("tls-localhost-key.pem");
    options.tls = std::move(tls);
    server = std::make_unique<mcp::transport::http::HttpServerRuntime>(std::move(options));
    const std::shared_ptr<std::atomic<int>> counter = requests;
    const std::string document = defaultJwks();
    server->setRequestHandler(
      [counter, document](const mcp::transport::http::ServerRequest & /*request*/) -> mcp::transport::http::ServerResponse
      {
        counter->fetch_add(1);
        mcp::transport::http::ServerResponse response;
        response.statusCode = 200;
        response.body = document;
        mcp::transport::http::setHeader(response.headers, mcp::transport::http::kHeaderContentType, "application/jwk-set+json");
        return response;
      });
    server->start();
  }

  [[nodiscard]] auto uri() const -> std::string { return "https://localhost:" + std::to_string(server->localPort()) + "/jwks"; }

  std::shared_ptr<std::atomic<int>> requests;
  std::unique_ptr<mcp::transport::http::HttpServerRuntime> server;
};

/// Loopback test fixture policy: HTTPS still required, private addresses allowed.
auto loopbackFixture(const LoopbackJwksServer &server) -> VerifierFixture
{
  VerifierFixture fixture;
  fixture.cacheOptions.jwksUri = server.uri();
  fixture.cacheOptions.securityPolicy.allowPrivateAndLocalAddresses = true;
  fixture.cacheOptions.dnsResolver = {};
  return fixture;
}

}  // namespace

TEST_CASE("JWV retrieves a JWKS over HTTPS when the fetcher trusts the server certificate", "[jwv][JWV-P-309][JWV-09]")
{
  LoopbackJwksServer server;
  VerifierFixture fixture = loopbackFixture(server);
  // The same discovery policy path as the SDK fetcher, with the test CA as the trust anchor.
  fixture.cacheOptions.httpFetcher = [](const mcp::auth::DiscoveryHttpRequest &request) -> mcp::auth::DiscoveryHttpResponse
  {
    mcp::transport::http::HttpClientOptions options;
    options.endpointUrl = request.url;
    options.tls.caCertificateFile = tlsFixturePath("tls-ca-cert.pem");
    const mcp::transport::http::HttpClientRuntime client(std::move(options));
    mcp::transport::http::ServerRequest get;
    get.method = mcp::transport::http::ServerRequestMethod::kGet;
    const mcp::transport::http::ServerResponse answer = client.execute(get);
    mcp::auth::DiscoveryHttpResponse response;
    response.statusCode = answer.statusCode;
    response.body = answer.body;
    return response;
  };
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(server.requests->load() == 1);
}

TEST_CASE("JWV refuses a JWKS endpoint whose certificate the SDK fetcher does not trust", "[jwv][JWV-N-315][JWV-09]")
{
  LoopbackJwksServer server;
  VerifierFixture fixture = loopbackFixture(server);
  fixture.cacheOptions.httpFetcher = {};
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  // The TLS handshake failed: no HTTP request reached the server.
  REQUIRE(server.requests->load() == 0);
}

#endif

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
