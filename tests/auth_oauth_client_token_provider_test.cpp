#include <chrono>
#include <cstdint>
#include <functional>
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
#include <mcp/auth/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/transport/all.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

namespace auth = mcp::auth;
namespace http = mcp::transport::http;

constexpr std::string_view kIssuerA = "https://as-a.example.com";
constexpr std::string_view kIssuerB = "https://as-b.example.com";
constexpr std::string_view kChallenge = R"(Bearer error="invalid_token", resource_metadata="https://mcp.example.com/.well-known/oauth-protected-resource/mcp")";

using StatusPolicy = std::function<std::uint16_t(const http::ServerRequest &)>;

struct RecordingResourceServer
{
  std::shared_ptr<std::vector<http::ServerRequest>> requests = std::make_shared<std::vector<http::ServerRequest>>();
  StatusPolicy status = [](const http::ServerRequest &) -> std::uint16_t { return 200; };

  [[nodiscard]] auto executor() const -> http::StreamableHttpClient::RequestExecutor
  {
    return [captured = requests, decide = status](const http::ServerRequest &request) -> http::ServerResponse
    {
      captured->push_back(request);
      http::ServerResponse response;
      response.statusCode = decide(request);
      if (response.statusCode == 200)
      {
        http::setHeader(response.headers, http::kHeaderContentType, "application/json");
        response.body = R"({"jsonrpc":"2.0","id":1,"result":{}})";
      }
      else if (response.statusCode == 401)
      {
        http::setHeader(response.headers, http::kHeaderWwwAuthenticate, std::string(kChallenge));
      }

      return response;
    };
  }

  [[nodiscard]] auto authorizationAt(std::size_t index) const -> std::optional<std::string> { return http::getHeader(requests->at(index).headers, http::kHeaderAuthorization); }
};

struct FakeAuthorizationServer
{
  std::string issuer;
  std::string mintedIssuer;
  std::string tokenType = "Bearer";
  std::optional<std::chrono::seconds> expiresIn = std::chrono::seconds(3600);
  std::shared_ptr<int> acquisitions = std::make_shared<int>(0);

  explicit FakeAuthorizationServer(std::string_view issuerValue)
    : issuer(issuerValue)
    , mintedIssuer(issuerValue)
  {
  }

  [[nodiscard]] auto acquirer() const -> std::function<auth::OAuthTokenResult()>
  {
    return [count = acquisitions, prefix = issuer.substr(8, 4), minted = mintedIssuer, type = tokenType, lifetime = expiresIn]() -> auth::OAuthTokenResult
    {
      ++*count;
      auth::OAuthTokenSuccess success;
      success.accessToken = prefix + "-tok-" + std::to_string(*count);
      success.tokenType = type;
      success.expiresIn = lifetime;
      success.issuer = minted;
      return success;
    };
  }
};

struct FakeClock
{
  std::shared_ptr<std::chrono::system_clock::time_point> now = std::make_shared<std::chrono::system_clock::time_point>(std::chrono::seconds(1800000000));

  [[nodiscard]] auto clock() const -> auth::OAuthClock
  {
    return [current = now]() -> std::chrono::system_clock::time_point { return *current; };
  }

  auto advance(std::chrono::seconds by) const -> void { *now += by; }
};

/// Delegates to a CachingAccessTokenProvider and records every 401 report.
class RecordingProvider final : public auth::AccessTokenProvider
{
public:
  explicit RecordingProvider(std::shared_ptr<auth::CachingAccessTokenProvider> inner)
    : inner_(std::move(inner))
  {
  }

  [[nodiscard]] auto accessToken() -> std::optional<std::string> override { return inner_->accessToken(); }

  auto handleUnauthorized(const auth::AccessTokenRejection &rejection) -> void override
  {
    {
      const std::scoped_lock lock(mutex_);
      rejections_.push_back(rejection);
    }
    inner_->handleUnauthorized(rejection);
  }

  [[nodiscard]] auto rejections() const -> std::vector<auth::AccessTokenRejection>
  {
    const std::scoped_lock lock(mutex_);
    return rejections_;
  }

private:
  std::shared_ptr<auth::CachingAccessTokenProvider> inner_;
  mutable std::mutex mutex_;
  std::vector<auth::AccessTokenRejection> rejections_;
};

auto makeProvider(const FakeAuthorizationServer &server, const FakeClock &clock) -> std::shared_ptr<auth::CachingAccessTokenProvider>
{
  auth::CachingAccessTokenProviderOptions options;
  options.issuer = server.issuer;
  options.acquireToken = server.acquirer();
  options.clock = clock.clock();
  return std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));
}

auto makeClient(std::shared_ptr<auth::AccessTokenProvider> provider, const RecordingResourceServer &server) -> std::unique_ptr<http::StreamableHttpClient>
{
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.accessTokenProvider = std::move(provider);
  return std::make_unique<http::StreamableHttpClient>(std::move(options), server.executor());
}

auto ping() -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Request request;
  request.id = std::int64_t {1};
  request.method = "ping";
  return mcp::jsonrpc::Message {request};
}

auto bearer(std::string_view token) -> std::optional<std::string>
{
  return "Bearer " + std::string(token);
}

}  // namespace

TEST_CASE("The transport attaches the provider token as a Bearer Authorization header", "[auth][oauth][token_provider][AU0-P-060]")
{
  const FakeClock clock;
  const FakeAuthorizationServer authorizationServer(kIssuerA);
  const RecordingResourceServer resourceServer;
  const auto client = makeClient(makeProvider(authorizationServer, clock), resourceServer);

  REQUIRE(client->send(ping()).response.has_value());
  REQUIRE(client->send(ping()).response.has_value());

  REQUIRE(resourceServer.requests->size() == 2U);
  REQUIRE(resourceServer.authorizationAt(0) == bearer("as-a-tok-1"));
  REQUIRE(resourceServer.authorizationAt(1) == bearer("as-a-tok-1"));
  REQUIRE(*authorizationServer.acquisitions == 1);
}

TEST_CASE("A token is re-acquired before expiry on the injected clock", "[auth][oauth][token_provider][AU0-P-061]")
{
  const FakeClock clock;
  FakeAuthorizationServer authorizationServer(kIssuerA);
  authorizationServer.expiresIn = std::chrono::seconds(100);
  const RecordingResourceServer resourceServer;
  const auto client = makeClient(makeProvider(authorizationServer, clock), resourceServer);

  static_cast<void>(client->send(ping()));
  clock.advance(std::chrono::seconds(70));
  static_cast<void>(client->send(ping()));

  REQUIRE(*authorizationServer.acquisitions == 2);
  REQUIRE(resourceServer.authorizationAt(0) == bearer("as-a-tok-1"));
  REQUIRE(resourceServer.authorizationAt(1) == bearer("as-a-tok-2"));
}

TEST_CASE("A 401 triggers exactly one re-acquisition and one retry", "[auth][oauth][token_provider][AU0-P-062]")
{
  const FakeClock clock;
  const FakeAuthorizationServer authorizationServer(kIssuerA);
  RecordingResourceServer resourceServer;
  resourceServer.status = [](const http::ServerRequest &request) -> std::uint16_t
  { return http::getHeader(request.headers, http::kHeaderAuthorization) == std::optional<std::string>("Bearer as-a-tok-1") ? 401 : 200; };
  const auto provider = std::make_shared<RecordingProvider>(makeProvider(authorizationServer, clock));
  const auto client = makeClient(provider, resourceServer);

  const http::StreamableHttpSendResult result = client->send(ping());

  REQUIRE(result.statusCode == 200);
  REQUIRE(result.response.has_value());
  REQUIRE(resourceServer.requests->size() == 2U);
  REQUIRE(resourceServer.authorizationAt(0) == bearer("as-a-tok-1"));
  REQUIRE(resourceServer.authorizationAt(1) == bearer("as-a-tok-2"));
  REQUIRE(resourceServer.requests->at(0).body == resourceServer.requests->at(1).body);
  REQUIRE(*authorizationServer.acquisitions == 2);

  const std::vector<auth::AccessTokenRejection> rejections = provider->rejections();
  REQUIRE(rejections.size() == 1U);
  REQUIRE(rejections.front().rejectedToken == std::optional<std::string>("as-a-tok-1"));
  REQUIRE(rejections.front().wwwAuthenticate == std::vector<std::string> {std::string(kChallenge)});
}

TEST_CASE("Static bearer tokens keep working without a provider", "[auth][oauth][token_provider][AU0-P-063]")
{
  const RecordingResourceServer resourceServer;
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.bearerToken = "static-token-1";
  http::StreamableHttpClient client(std::move(options), resourceServer.executor());

  REQUIRE(client.send(ping()).response.has_value());
  REQUIRE(resourceServer.authorizationAt(0) == bearer("static-token-1"));
}

TEST_CASE("After rebinding, only tokens minted by the new issuer are sent", "[auth][oauth][token_provider][AU0-P-064]")
{
  const FakeClock clock;
  const FakeAuthorizationServer serverA(kIssuerA);
  const FakeAuthorizationServer serverB(kIssuerB);
  const RecordingResourceServer resourceServer;
  const auto provider = makeProvider(serverA, clock);
  const auto client = makeClient(provider, resourceServer);

  static_cast<void>(client->send(ping()));
  provider->rebind(serverB.issuer, serverB.acquirer());
  static_cast<void>(client->send(ping()));

  REQUIRE(provider->issuer() == kIssuerB);
  REQUIRE(resourceServer.authorizationAt(0) == bearer("as-a-tok-1"));
  REQUIRE(resourceServer.authorizationAt(1) == bearer("as-b-tok-1"));
}

TEST_CASE("The provider acquires through the token endpoint client and the transport sends that token", "[auth][oauth][token_provider][AU0-P-065]")
{
  auth::OAuthTokenRequest tokenRequest;
  tokenRequest.authorizationServerMetadata.issuer = std::string(kIssuerA);
  tokenRequest.authorizationServerMetadata.tokenEndpoint = std::string(kIssuerA) + "/token";
  tokenRequest.grantType = std::string(auth::kGrantTypeClientCredentials);
  tokenRequest.resource = "https://mcp.example.com/mcp";
  tokenRequest.client.clientId = "client";
  tokenRequest.client.issuer = std::string(kIssuerA);
  tokenRequest.client.clientSecret = std::string("secret");

  const auto tokenRequests = std::make_shared<int>(0);
  const auth::OAuthHttpRequestExecutor tokenEndpoint = [tokenRequests](const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse
  {
    ++*tokenRequests;
    auth::OAuthHttpResponse response;
    response.statusCode = 200;
    response.body = R"({"access_token":"eyJhbGciOiJFUzI1NiJ9.e30.c2ln","token_type":"bearer","expires_in":300})";
    return response;
  };

  auth::CachingAccessTokenProviderOptions options;
  options.issuer = std::string(kIssuerA);
  options.acquireToken = [tokenRequest, tokenEndpoint]() -> auth::OAuthTokenResult { return auth::requestToken(tokenRequest, tokenEndpoint); };
  const RecordingResourceServer resourceServer;
  const auto client = makeClient(std::make_shared<auth::CachingAccessTokenProvider>(std::move(options)), resourceServer);

  REQUIRE(client->send(ping()).response.has_value());
  REQUIRE(*tokenRequests == 1);
  REQUIRE(resourceServer.authorizationAt(0) == bearer("eyJhbGciOiJFUzI1NiJ9.e30.c2ln"));
}

TEST_CASE("A second 401 is returned without another retry", "[auth][oauth][token_provider][AU0-N-060]")
{
  const FakeClock clock;
  const FakeAuthorizationServer authorizationServer(kIssuerA);
  RecordingResourceServer resourceServer;
  resourceServer.status = [](const http::ServerRequest &) -> std::uint16_t { return 401; };
  const auto client = makeClient(makeProvider(authorizationServer, clock), resourceServer);

  std::string message;
  try
  {
    static_cast<void>(client->send(ping()));
    FAIL("Expected the send to fail after the retried request was rejected");
  }
  catch (const std::runtime_error &error)
  {
    message = error.what();
  }

  REQUIRE(message.find("401") != std::string::npos);
  REQUIRE(message.find("tok-") == std::string::npos);
  REQUIRE(resourceServer.requests->size() == 2U);
  REQUIRE(*authorizationServer.acquisitions == 2);
}

TEST_CASE("A static bearer token is not retried after a 401", "[auth][oauth][token_provider][AU0-N-061]")
{
  RecordingResourceServer resourceServer;
  resourceServer.status = [](const http::ServerRequest &) -> std::uint16_t { return 401; };
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.bearerToken = "static-token-1";
  http::StreamableHttpClient client(std::move(options), resourceServer.executor());

  REQUIRE_THROWS_AS(client.send(ping()), std::runtime_error);
  REQUIRE(resourceServer.requests->size() == 1U);
}

TEST_CASE("A token is not re-acquired while it is still fresh", "[auth][oauth][token_provider][AU0-N-062]")
{
  const FakeClock clock;
  FakeAuthorizationServer authorizationServer(kIssuerA);
  authorizationServer.expiresIn = std::chrono::seconds(100);
  const RecordingResourceServer resourceServer;
  const auto client = makeClient(makeProvider(authorizationServer, clock), resourceServer);

  static_cast<void>(client->send(ping()));
  clock.advance(std::chrono::seconds(69));
  static_cast<void>(client->send(ping()));

  REQUIRE(*authorizationServer.acquisitions == 1);
  REQUIRE(resourceServer.authorizationAt(1) == bearer("as-a-tok-1"));
}

TEST_CASE("A token from AS A is never sent after switching to AS B", "[auth][oauth][token_provider][AU0-N-063]")
{
  const FakeClock clock;
  const FakeAuthorizationServer serverA(kIssuerA);
  const RecordingResourceServer resourceServer;
  const auto provider = makeProvider(serverA, clock);
  const auto client = makeClient(provider, resourceServer);

  static_cast<void>(client->send(ping()));
  REQUIRE(resourceServer.authorizationAt(0) == bearer("as-a-tok-1"));

  // AS B cannot issue a token right now: the cached AS A token must not be reused instead.
  provider->rebind(std::string(kIssuerB), []() -> auth::OAuthTokenResult { throw std::runtime_error("authorization server B unreachable"); });
  REQUIRE_THROWS_AS(client->send(ping()), std::runtime_error);

  // A misbehaving acquirer that hands back AS A's token under AS B is refused as well.
  FakeAuthorizationServer impostor(kIssuerB);
  impostor.mintedIssuer = std::string(kIssuerA);
  provider->rebind(std::string(kIssuerB), impostor.acquirer());
  try
  {
    static_cast<void>(client->send(ping()));
    FAIL("Expected a token minted by AS A to be refused after switching to AS B");
  }
  catch (const auth::OAuthClientError &error)
  {
    REQUIRE(error.code() == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
  }

  REQUIRE(resourceServer.requests->size() == 1U);
}

TEST_CASE("A token minted by another issuer is refused and never sent", "[auth][oauth][token_provider][AU0-N-064]")
{
  const FakeClock clock;
  FakeAuthorizationServer authorizationServer(kIssuerA);
  authorizationServer.mintedIssuer = std::string(kIssuerB);
  const RecordingResourceServer resourceServer;
  const auto client = makeClient(makeProvider(authorizationServer, clock), resourceServer);

  try
  {
    static_cast<void>(client->send(ping()));
    FAIL("Expected the provider to refuse a token from another issuer");
  }
  catch (const auth::OAuthClientError &error)
  {
    REQUIRE(error.code() == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
  }

  REQUIRE(resourceServer.requests->empty());
}

TEST_CASE("The token never travels in the request URL or body", "[auth][oauth][token_provider][AU0-N-065]")
{
  const FakeClock clock;
  const FakeAuthorizationServer authorizationServer(kIssuerA);
  const RecordingResourceServer resourceServer;
  const auto client = makeClient(makeProvider(authorizationServer, clock), resourceServer);

  static_cast<void>(client->send(ping()));

  const http::ServerRequest &request = resourceServer.requests->front();
  REQUIRE(request.path == "/mcp");
  REQUIRE(request.path.find("tok-") == std::string::npos);
  REQUIRE(request.body.find("tok-") == std::string::npos);
  for (const http::Header &header : request.headers)
  {
    if (header.name != http::kHeaderAuthorization)
    {
      REQUIRE(header.value.find("tok-") == std::string::npos);
    }
  }
}

TEST_CASE("Non-Bearer token types are refused and nothing is sent", "[auth][oauth][token_provider][AU0-N-066]")
{
  const FakeClock clock;
  FakeAuthorizationServer authorizationServer(kIssuerA);
  authorizationServer.tokenType = "DPoP";
  const RecordingResourceServer resourceServer;
  const auto client = makeClient(makeProvider(authorizationServer, clock), resourceServer);

  try
  {
    static_cast<void>(client->send(ping()));
    FAIL("Expected a DPoP token type to be refused");
  }
  catch (const auth::OAuthClientError &error)
  {
    REQUIRE(error.code() == auth::OAuthClientErrorCode::kInvalidTokenResponse);
  }

  REQUIRE(resourceServer.requests->empty());
}

TEST_CASE("Token endpoint errors surface as typed errors and nothing is sent", "[auth][oauth][token_provider][AU0-N-067]")
{
  auth::CachingAccessTokenProviderOptions options;
  options.issuer = std::string(kIssuerA);
  options.acquireToken = []() -> auth::OAuthTokenResult
  {
    auth::OAuthTokenErrorResponse error;
    error.statusCode = 401;
    error.error = "invalid_client";
    return error;
  };
  const RecordingResourceServer resourceServer;
  const auto client = makeClient(std::make_shared<auth::CachingAccessTokenProvider>(std::move(options)), resourceServer);

  try
  {
    static_cast<void>(client->send(ping()));
    FAIL("Expected OAuthTokenEndpointError");
  }
  catch (const auth::OAuthTokenEndpointError &error)
  {
    REQUIRE(error.code() == auth::OAuthClientErrorCode::kTokenEndpointError);
    REQUIRE(error.response().error == "invalid_client");
    REQUIRE(error.response().statusCode == 401);
  }

  REQUIRE(resourceServer.requests->empty());
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
