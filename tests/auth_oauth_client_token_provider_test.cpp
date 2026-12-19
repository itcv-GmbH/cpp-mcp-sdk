#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/auth/detail/captured_exception.hpp>
#include <mcp/auth/detail/token_endpoint_policy.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/version.hpp>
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

  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override { return inner_->authorizationContext(); }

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

/// Provider that never has a token, for checking that nothing else is sent in its place.
class TokenlessProvider final : public auth::AccessTokenProvider
{
public:
  [[nodiscard]] auto accessToken() -> std::optional<std::string> override { return std::nullopt; }

  auto handleUnauthorized(const auth::AccessTokenRejection & /*rejection*/) -> void override {}

  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override { return std::nullopt; }
};

/// The SDK's HTTP server on 127.0.0.1 in front of a scripted 2026-07-28 MCP endpoint. It
/// records the Authorization header of every request by JSON-RPC method and answers
/// tools/list with a private result that may be cached for a minute.
class LoopbackMcpServer
{
public:
  LoopbackMcpServer()
  {
    streamable_->setRequestHandler(
      [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> http::StreamableRequestResult
      {
        mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
        result["resultType"] = "complete";
        if (request.method == "server/discover")
        {
          result["supportedVersions"] = mcp::jsonrpc::JsonValue::array();
          result["supportedVersions"].push_back(std::string(mcp::sdk::kProtocolVersion20260728));
          result["capabilities"] = mcp::jsonrpc::JsonValue::object();
          result["capabilities"]["tools"] = mcp::jsonrpc::JsonValue::object();
        }
        else if (request.method == "tools/list")
        {
          result["tools"] = mcp::jsonrpc::JsonValue::array();
          result["ttlMs"] = std::int64_t {60000};
          result["cacheScope"] = "private";
        }

        mcp::jsonrpc::SuccessResponse response;
        response.id = request.id;
        response.result = std::move(result);
        http::StreamableRequestResult handled;
        handled.response = mcp::jsonrpc::Response {std::move(response)};
        return handled;
      });

    http::HttpServerOptions options;
    options.endpoint.path = "/mcp";
    options.endpoint.bindAddress = "127.0.0.1";
    options.endpoint.bindLocalhostOnly = true;
    options.endpoint.port = 0;
    runtime_ = std::make_unique<http::HttpServerRuntime>(options);
    runtime_->setRequestHandler(
      [state = state_, streamable = streamable_](const http::ServerRequest &request) -> http::ServerResponse
      {
        std::string method = "-";
        try
        {
          const mcp::jsonrpc::JsonValue message = mcp::jsonrpc::JsonValue::parse(request.body);
          if (message.is_object() && message.contains("method"))
          {
            method = message["method"].as<std::string>();
          }
        }
        catch (const std::exception &)
        {
          // Not a JSON-RPC body (GET): recorded as "-".
        }

        {
          const std::scoped_lock lock(state->mutex);
          state->authorizations[method].push_back(http::getHeader(request.headers, http::kHeaderAuthorization));
        }
        return streamable->handleRequest(request);
      });
    runtime_->start();
  }

  LoopbackMcpServer(const LoopbackMcpServer &) = delete;
  LoopbackMcpServer(LoopbackMcpServer &&) = delete;
  auto operator=(const LoopbackMcpServer &) -> LoopbackMcpServer & = delete;
  auto operator=(LoopbackMcpServer &&) -> LoopbackMcpServer & = delete;
  ~LoopbackMcpServer() { runtime_->stop(); }

  [[nodiscard]] auto url() const -> std::string { return "http://127.0.0.1:" + std::to_string(runtime_->localPort()) + "/mcp"; }

  /// Authorization header of each request for `method`, in arrival order.
  [[nodiscard]] auto authorizations(const std::string &method) const -> std::vector<std::optional<std::string>>
  {
    const std::scoped_lock lock(state_->mutex);
    const auto found = state_->authorizations.find(method);
    return found == state_->authorizations.end() ? std::vector<std::optional<std::string>> {} : found->second;
  }

  /// Every Authorization header received, whatever the method.
  [[nodiscard]] auto allAuthorizations() const -> std::vector<std::optional<std::string>>
  {
    const std::scoped_lock lock(state_->mutex);
    std::vector<std::optional<std::string>> all;
    for (const auto &entry : state_->authorizations)
    {
      all.insert(all.end(), entry.second.begin(), entry.second.end());
    }

    return all;
  }

private:
  struct State
  {
    std::mutex mutex;
    std::map<std::string, std::vector<std::optional<std::string>>> authorizations;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
  std::shared_ptr<http::StreamableHttpServer> streamable_ = std::make_shared<http::StreamableHttpServer>();
  std::unique_ptr<http::HttpServerRuntime> runtime_;
};

/// A stateless Client connected through Client::connectHttp(HttpClientOptions), so requests
/// travel through HttpClientRuntime over a real socket.
auto connectThroughRuntime(const LoopbackMcpServer &server, std::shared_ptr<auth::AccessTokenProvider> provider, std::optional<std::string> bearerToken = std::nullopt)
  -> std::shared_ptr<mcp::client::Client>
{
  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  http::HttpClientOptions options;
  options.endpointUrl = server.url();
  options.enableGetListen = false;
  options.accessTokenProvider = std::move(provider);
  options.bearerToken = std::move(bearerToken);
  client->connectHttp(options);
  client->start();
  return client;
}

/// Bound for an effect that must happen.
constexpr std::chrono::milliseconds kMustHappen {5000};
/// Safety net of every wait inside acquireToken or a sync hook; a case releases them long before.
constexpr std::chrono::milliseconds kGateSafety {30000};

/// One-shot signal with bounded waits.
class Signal
{
public:
  auto open() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      open_ = true;
    }
    cv_.notify_all();
  }

  [[nodiscard]] auto isOpen() const -> bool
  {
    const std::scoped_lock lock(mutex_);
    return open_;
  }

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit) const -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, limit, [this]() -> bool { return open_; });
  }

private:
  mutable std::mutex mutex_;
  mutable std::condition_variable cv_;
  bool open_ = false;
};

/// Counts events and waits for a number of them.
class EventCounter
{
public:
  auto add() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      ++count_;
    }
    cv_.notify_all();
  }

  [[nodiscard]] auto count() const -> int
  {
    const std::scoped_lock lock(mutex_);
    return count_;
  }

  [[nodiscard]] auto waitFor(int count, std::chrono::milliseconds limit) const -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, limit, [this, count]() -> bool { return count_ >= count; });
  }

private:
  mutable std::mutex mutex_;
  mutable std::condition_variable cv_;
  int count_ = 0;
};

/// Runs its function when the scope ends, also while a failed REQUIRE unwinds. A case declares it
/// after the futures of the calls it releases, so the release runs before they are joined.
class ReleaseOnExit
{
public:
  explicit ReleaseOnExit(std::function<void()> release)
    : release_(std::move(release))
  {
  }

  ~ReleaseOnExit() { release_(); }

  ReleaseOnExit(const ReleaseOnExit &) = delete;
  ReleaseOnExit(ReleaseOnExit &&) = delete;
  auto operator=(const ReleaseOnExit &) -> ReleaseOnExit & = delete;
  auto operator=(ReleaseOnExit &&) -> ReleaseOnExit & = delete;

private:
  std::function<void()> release_;
};

/// Installs the CachingAccessTokenProvider sync hook for the scope of a case.
class SyncHookScope
{
public:
  explicit SyncHookScope(std::function<void(auth::detail::CachingTokenProviderSyncPoint)> hook) { auth::detail::setCachingTokenProviderSyncHook(std::move(hook)); }

  ~SyncHookScope() { auth::detail::setCachingTokenProviderSyncHook({}); }

  SyncHookScope(const SyncHookScope &) = delete;
  SyncHookScope(SyncHookScope &&) = delete;
  auto operator=(const SyncHookScope &) -> SyncHookScope & = delete;
  auto operator=(SyncHookScope &&) -> SyncHookScope & = delete;
};

/// How one accessToken() call ended.
struct TokenCallOutcome
{
  std::optional<std::string> token;
  std::optional<auth::OAuthClientErrorCode> errorCode;
  std::string error;

  [[nodiscard]] auto describe() const -> std::string
  {
    if (errorCode.has_value())
    {
      return "OAuthClientError " + std::to_string(static_cast<int>(*errorCode)) + ": " + error;
    }

    return "token " + token.value_or("<none>");
  }

  [[nodiscard]] auto endedByStop() const -> bool
  {
    return errorCode == std::optional<auth::OAuthClientErrorCode>(auth::OAuthClientErrorCode::kNetworkFailure) && error.find("stopped") != std::string::npos;
  }
};

auto callAccessToken(auth::CachingAccessTokenProvider &provider) -> TokenCallOutcome
{
  TokenCallOutcome outcome;
  try
  {
    outcome.token = provider.accessToken();
  }
  catch (const auth::OAuthClientError &error)
  {
    outcome.errorCode = error.code();
    outcome.error = error.what();
  }

  return outcome;
}

auto bearerFrom(std::string_view issuer, std::string token) -> auth::OAuthTokenResult
{
  auth::OAuthTokenSuccess success;
  success.accessToken = std::move(token);
  success.tokenType = "Bearer";
  success.expiresIn = std::chrono::seconds(3600);
  success.issuer = std::string(issuer);
  return success;
}

auto fixedClock() -> auth::OAuthClock
{
  return []() -> std::chrono::system_clock::time_point { return std::chrono::system_clock::time_point(std::chrono::seconds(1800000000)); };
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
  tokenRequest.securityPolicy.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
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

TEST_CASE("Client::connectHttp sends the provider token through the HTTP client runtime", "[auth][oauth][token_provider][AU0-P-068]")
{
  const LoopbackMcpServer server;
  const FakeClock clock;
  const FakeAuthorizationServer authorizationServer(kIssuerA);
  const auto client = connectThroughRuntime(server, makeProvider(authorizationServer, clock));

  static_cast<void>(client->listTools());
  client->stop();

  REQUIRE(server.authorizations("tools/list") == std::vector<std::optional<std::string>> {bearer("as-a-tok-1")});
  const std::vector<std::optional<std::string>> all = server.allAuthorizations();
  REQUIRE_FALSE(all.empty());
  for (const std::optional<std::string> &authorization : all)
  {
    REQUIRE(authorization == bearer("as-a-tok-1"));
  }
  REQUIRE(*authorizationServer.acquisitions == 1);
}

TEST_CASE("A static bearer token never travels next to a provider that has no token", "[auth][oauth][token_provider][AU0-N-071]")
{
  const LoopbackMcpServer server;
  const auto client = connectThroughRuntime(server, std::make_shared<TokenlessProvider>(), std::string("static-secret-token"));

  static_cast<void>(client->listTools());
  client->stop();

  const std::vector<std::optional<std::string>> all = server.allAuthorizations();
  REQUIRE_FALSE(all.empty());
  for (const std::optional<std::string> &authorization : all)
  {
    REQUIRE_FALSE(authorization.has_value());
  }
}

TEST_CASE("Private results are served from the cache while the access token stays the same", "[auth][oauth][token_provider][AU0-P-069]")
{
  const LoopbackMcpServer server;
  const FakeClock clock;
  const FakeAuthorizationServer authorizationServer(kIssuerA);
  const auto client = connectThroughRuntime(server, makeProvider(authorizationServer, clock));

  static_cast<void>(client->listTools());
  static_cast<void>(client->listTools());
  clock.advance(std::chrono::seconds(60));
  static_cast<void>(client->listTools());
  client->stop();

  REQUIRE(server.authorizations("tools/list") == std::vector<std::optional<std::string>> {bearer("as-a-tok-1")});
}

TEST_CASE("Private results cached under one access token are never served under another", "[auth][oauth][token_provider][AU0-N-072]")
{
  const LoopbackMcpServer server;
  const FakeClock clock;
  const FakeAuthorizationServer serverA(kIssuerA);
  const FakeAuthorizationServer serverB(kIssuerB);
  const auto provider = makeProvider(serverA, clock);
  const auto client = connectThroughRuntime(server, provider);

  static_cast<void>(client->listTools());

  // Another authorization server: the result fetched with AS A's token is not reused.
  provider->rebind(serverB.issuer, serverB.acquirer());
  static_cast<void>(client->listTools());
  static_cast<void>(client->listTools());

  // The token is due for renewal: its successor is another authorization context.
  clock.advance(std::chrono::seconds(3590));
  static_cast<void>(client->listTools());
  client->stop();

  const std::vector<std::optional<std::string>> expected = {bearer("as-a-tok-1"), bearer("as-b-tok-1"), bearer("as-b-tok-2")};
  REQUIRE(server.authorizations("tools/list") == expected);
}

TEST_CASE("Concurrent CachingAccessTokenProvider::accessToken callers coalesce into one request while authorizationContext and rebind do not block",
          "[auth][oauth][token_provider][AU0-P-340]")
{
  struct Gate
  {
    std::mutex mutex;
    std::condition_variable cv;
    int acquisitions = 0;
    int clockCalls = 0;
    bool release = false;

    auto waitForAcquisitions(int count) -> bool
    {
      std::unique_lock lock(mutex);
      return cv.wait_for(lock, std::chrono::seconds(5), [this, count]() -> bool { return acquisitions >= count; });
    }

    auto waitForClockCalls(int count) -> bool
    {
      std::unique_lock lock(mutex);
      return cv.wait_for(lock, std::chrono::seconds(5), [this, count]() -> bool { return clockCalls >= count; });
    }

    auto open() -> void
    {
      {
        const std::scoped_lock lock(mutex);
        release = true;
      }
      cv.notify_all();
    }
  };

  SECTION("concurrent callers share one acquisition and authorizationContext does not block")
  {
    auto gate = std::make_shared<Gate>();
    auth::CachingAccessTokenProviderOptions options;
    options.issuer = std::string(kIssuerA);
    options.clock = [gate]() -> std::chrono::system_clock::time_point
    {
      {
        const std::scoped_lock lock(gate->mutex);
        ++gate->clockCalls;
      }
      gate->cv.notify_all();
      return std::chrono::system_clock::time_point(std::chrono::seconds(1800000000));
    };
    options.acquireToken = [gate]() -> auth::OAuthTokenResult
    {
      std::unique_lock lock(gate->mutex);
      ++gate->acquisitions;
      const int id = gate->acquisitions;
      gate->cv.notify_all();
      gate->cv.wait(lock, [gate]() -> bool { return gate->release; });
      auth::OAuthTokenSuccess success;
      success.accessToken = "coalesced-tok-" + std::to_string(id);
      success.tokenType = "Bearer";
      success.expiresIn = std::chrono::seconds(3600);
      success.issuer = std::string(kIssuerA);
      return success;
    };

    const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));
    std::future<std::optional<std::string>> leader = std::async(std::launch::async, [provider]() -> std::optional<std::string> { return provider->accessToken(); });
    REQUIRE(gate->waitForAcquisitions(1));

    // authorizationContext() and issuer() must not block behind the in-flight acquisition.
    std::future<std::optional<std::string>> contextProbe = std::async(std::launch::async, [provider]() -> std::optional<std::string> { return provider->authorizationContext(); });
    const bool contextCompleted = contextProbe.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!contextCompleted)
    {
      gate->open();
      static_cast<void>(leader.get());
      static_cast<void>(contextProbe.get());
      FAIL("authorizationContext() blocked behind an in-flight token acquisition");
    }
    REQUIRE(contextProbe.get().has_value());

    const int clockBeforeWaiters = [&gate]() -> int
    {
      const std::scoped_lock lock(gate->mutex);
      return gate->clockCalls;
    }();
    std::future<std::optional<std::string>> waiter1 = std::async(std::launch::async, [provider]() -> std::optional<std::string> { return provider->accessToken(); });
    std::future<std::optional<std::string>> waiter2 = std::async(std::launch::async, [provider]() -> std::optional<std::string> { return provider->accessToken(); });
    REQUIRE(gate->waitForClockCalls(clockBeforeWaiters + 2));

    gate->open();
    REQUIRE(leader.get() == std::optional<std::string>("coalesced-tok-1"));
    REQUIRE(waiter1.get() == std::optional<std::string>("coalesced-tok-1"));
    REQUIRE(waiter2.get() == std::optional<std::string>("coalesced-tok-1"));
    const std::scoped_lock lock(gate->mutex);
    REQUIRE(gate->acquisitions == 1);
  }

  SECTION("rebind does not block behind an in-flight acquisition and supersedes its stale token")
  {
    auto gate = std::make_shared<Gate>();
    auto acquisitionsB = std::make_shared<std::atomic<int>>(0);
    auth::CachingAccessTokenProviderOptions options;
    options.issuer = std::string(kIssuerA);
    options.clock = []() -> std::chrono::system_clock::time_point { return std::chrono::system_clock::time_point(std::chrono::seconds(1800000000)); };
    options.acquireToken = [gate]() -> auth::OAuthTokenResult
    {
      std::unique_lock lock(gate->mutex);
      ++gate->acquisitions;
      gate->cv.notify_all();
      gate->cv.wait(lock, [gate]() -> bool { return gate->release; });
      auth::OAuthTokenSuccess success;
      success.accessToken = "stale-as-a-tok";
      success.tokenType = "Bearer";
      success.expiresIn = std::chrono::seconds(3600);
      success.issuer = std::string(kIssuerA);
      return success;
    };

    const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));
    std::future<std::optional<std::string>> inFlightA = std::async(std::launch::async, [provider]() -> std::optional<std::string> { return provider->accessToken(); });
    REQUIRE(gate->waitForAcquisitions(1));

    std::future<void> rebindFuture = std::async(std::launch::async,
                                                [provider, acquisitionsB]() -> void
                                                {
                                                  provider->rebind(std::string(kIssuerB),
                                                                   [acquisitionsB]() -> auth::OAuthTokenResult
                                                                   {
                                                                     const int count = acquisitionsB->fetch_add(1) + 1;
                                                                     auth::OAuthTokenSuccess success;
                                                                     success.accessToken = "fresh-as-b-tok-" + std::to_string(count);
                                                                     success.tokenType = "Bearer";
                                                                     success.expiresIn = std::chrono::seconds(3600);
                                                                     success.issuer = std::string(kIssuerB);
                                                                     return success;
                                                                   });
                                                });
    const bool rebindCompleted = rebindFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!rebindCompleted)
    {
      gate->open();
      static_cast<void>(inFlightA.get());
      rebindFuture.get();
      FAIL("rebind() blocked behind an in-flight token acquisition");
    }
    rebindFuture.get();

    REQUIRE(provider->issuer() == kIssuerB);
    REQUIRE(provider->accessToken() == std::optional<std::string>("fresh-as-b-tok-1"));

    gate->open();
    REQUIRE(inFlightA.get() == std::optional<std::string>("fresh-as-b-tok-1"));
    REQUIRE(provider->accessToken() == std::optional<std::string>("fresh-as-b-tok-1"));
    REQUIRE(acquisitionsB->load() == 1);
  }
}

TEST_CASE("Concurrent CachingAccessTokenProvider::accessToken callers coalesce a single failed request and deliver the error to every waiter",
          "[auth][oauth][token_provider][AU0-N-341]")
{
  struct Gate
  {
    std::mutex mutex;
    std::condition_variable cv;
    int acquisitions = 0;
    int clockCalls = 0;
    bool release = false;

    auto waitForAcquisitions(int count) -> bool
    {
      std::unique_lock lock(mutex);
      return cv.wait_for(lock, std::chrono::seconds(5), [this, count]() -> bool { return acquisitions >= count; });
    }

    auto waitForClockCalls(int count) -> bool
    {
      std::unique_lock lock(mutex);
      return cv.wait_for(lock, std::chrono::seconds(5), [this, count]() -> bool { return clockCalls >= count; });
    }

    auto open() -> void
    {
      {
        const std::scoped_lock lock(mutex);
        release = true;
      }
      cv.notify_all();
    }
  };

  auto gate = std::make_shared<Gate>();
  auth::CachingAccessTokenProviderOptions options;
  options.issuer = std::string(kIssuerA);
  options.clock = [gate]() -> std::chrono::system_clock::time_point
  {
    {
      const std::scoped_lock lock(gate->mutex);
      ++gate->clockCalls;
    }
    gate->cv.notify_all();
    return std::chrono::system_clock::time_point(std::chrono::seconds(1800000000));
  };
  options.acquireToken = [gate]() -> auth::OAuthTokenResult
  {
    std::unique_lock lock(gate->mutex);
    ++gate->acquisitions;
    gate->cv.notify_all();
    gate->cv.wait(lock, [gate]() -> bool { return gate->release; });
    auth::OAuthTokenErrorResponse error;
    error.statusCode = 401;
    error.error = "invalid_client";
    return error;
  };

  const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));
  auto callOnce = [provider]() -> std::string
  {
    try
    {
      static_cast<void>(provider->accessToken());
      return "unexpected_success";
    }
    catch (const auth::OAuthTokenEndpointError &error)
    {
      return error.response().error;
    }
  };

  std::future<std::string> leader = std::async(std::launch::async, callOnce);
  REQUIRE(gate->waitForAcquisitions(1));

  std::future<std::string> waiter1 = std::async(std::launch::async, callOnce);
  std::future<std::string> waiter2 = std::async(std::launch::async, callOnce);
  const bool waitersEntered = gate->waitForClockCalls(3);
  if (waitersEntered)
  {
    REQUIRE(waiter1.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
    REQUIRE(waiter2.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
  }

  gate->open();
  REQUIRE(leader.get() == "invalid_client");
  REQUIRE(waiter1.get() == "invalid_client");
  REQUIRE(waiter2.get() == "invalid_client");

  const std::scoped_lock lock(gate->mutex);
  REQUIRE(gate->acquisitions == 1);
}

TEST_CASE("CachingAccessTokenProvider clamps huge and negative expiresIn values without signed overflow", "[auth][oauth][token_provider][AU0-P-342]")
{
  SECTION("seconds::max expiresIn clamps to time_point::max and stays cached")
  {
    const FakeClock clock;
    FakeAuthorizationServer authorizationServer(kIssuerA);
    authorizationServer.expiresIn = std::chrono::seconds::max();
    const auto provider = makeProvider(authorizationServer, clock);

    REQUIRE(provider->accessToken() == std::optional<std::string>("as-a-tok-1"));
    clock.advance(std::chrono::seconds(3600));
    REQUIRE(provider->accessToken() == std::optional<std::string>("as-a-tok-1"));
    REQUIRE(*authorizationServer.acquisitions == 1);
  }

  SECTION("large RFC expiresIn near time_point::max clamps without wrapping negative")
  {
    const FakeClock clock;
    *clock.now = std::chrono::system_clock::time_point::max() - std::chrono::seconds(100);
    FakeAuthorizationServer authorizationServer(kIssuerA);
    authorizationServer.expiresIn = std::chrono::seconds(4294967295LL);
    const auto provider = makeProvider(authorizationServer, clock);

    REQUIRE(provider->accessToken() == std::optional<std::string>("as-a-tok-1"));
    clock.advance(std::chrono::seconds(50));
    REQUIRE(provider->accessToken() == std::optional<std::string>("as-a-tok-1"));
    REQUIRE(*authorizationServer.acquisitions == 1);
  }

  SECTION("negative expiresIn clamps to immediate renewal without underflow")
  {
    for (const std::chrono::seconds negative :
         {std::chrono::seconds(-60), std::chrono::seconds::min(), std::chrono::seconds::min() + std::chrono::seconds(1), std::chrono::seconds::min() + std::chrono::seconds(2)})
    {
      const FakeClock clock;
      FakeAuthorizationServer authorizationServer(kIssuerA);
      authorizationServer.expiresIn = negative;
      const auto provider = makeProvider(authorizationServer, clock);

      const std::optional<std::string> contextBefore = provider->authorizationContext();
      REQUIRE(provider->accessToken() == std::optional<std::string>("as-a-tok-1"));
      REQUIRE(provider->authorizationContext() != contextBefore);
      REQUIRE(provider->accessToken() == std::optional<std::string>("as-a-tok-2"));
      REQUIRE(*authorizationServer.acquisitions == 2);
    }
  }
}

TEST_CASE("CachingAccessTokenProvider::accessToken stays un-wedged if copying acquireToken throws during pending setup", "[auth][oauth][token_provider][AU0-P-676]")
{
  struct ThrowOnSecondCopy
  {
    std::shared_ptr<std::atomic<int>> copies = std::make_shared<std::atomic<int>>(0);
    std::shared_ptr<std::atomic<int>> failAtCopy = std::make_shared<std::atomic<int>>(0);

    ThrowOnSecondCopy() = default;
    ThrowOnSecondCopy(const ThrowOnSecondCopy &other)
      : copies(other.copies)
      , failAtCopy(other.failAtCopy)
    {
      const int current = copies->fetch_add(1) + 1;
      if (failAtCopy->load() > 0 && current == failAtCopy->load())
      {
        throw std::bad_alloc();
      }
    }
    ThrowOnSecondCopy(ThrowOnSecondCopy &&) noexcept = default;
    auto operator=(const ThrowOnSecondCopy &) -> ThrowOnSecondCopy & = default;
    auto operator=(ThrowOnSecondCopy &&) noexcept -> ThrowOnSecondCopy & = default;
    ~ThrowOnSecondCopy() = default;

    auto operator()() const -> auth::OAuthTokenResult
    {
      auth::OAuthTokenSuccess success;
      success.accessToken = "recovered-tok";
      success.tokenType = "Bearer";
      success.expiresIn = std::chrono::seconds(3600);
      success.issuer = std::string(kIssuerA);
      return success;
    }
  };

  ThrowOnSecondCopy callable;
  const auto copies = callable.copies;
  const auto failAtCopy = callable.failAtCopy;

  auth::CachingAccessTokenProviderOptions options;
  options.issuer = std::string(kIssuerA);
  options.clock = []() -> std::chrono::system_clock::time_point { return std::chrono::system_clock::time_point(std::chrono::seconds(1800000000)); };
  options.acquireToken = std::move(callable);

  const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));
  // Arm failure for the exact next copy of options_.acquireToken inside accessToken().
  failAtCopy->store(copies->load() + 1);

  REQUIRE_THROWS_AS(static_cast<void>(provider->accessToken()), std::bad_alloc);

  // Subsequent caller must NOT hang on a wedged inFlight_ pointer.
  failAtCopy->store(0);
  std::future<std::optional<std::string>> recovery = std::async(std::launch::async, [provider]() -> std::optional<std::string> { return provider->accessToken(); });
  REQUIRE(recovery.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  REQUIRE(recovery.get() == std::optional<std::string>("recovered-tok"));
}

TEST_CASE("CachingAccessTokenProvider::rebind immediately wakes parked waiters without blocking on the superseded leader", "[auth][oauth][token_provider][AU0-P-677]")
{
  struct Gate
  {
    std::mutex mutex;
    std::condition_variable cv;
    int acquisitions = 0;
    int clockCalls = 0;
    bool releaseOldLeader = false;

    auto open() -> void
    {
      {
        const std::scoped_lock lock(mutex);
        releaseOldLeader = true;
      }
      cv.notify_all();
    }
  };

  const auto gate = std::make_shared<Gate>();
  auth::CachingAccessTokenProviderOptions options;
  options.issuer = std::string(kIssuerA);
  options.clock = [gate]() -> std::chrono::system_clock::time_point
  {
    {
      const std::scoped_lock lock(gate->mutex);
      ++gate->clockCalls;
    }
    gate->cv.notify_all();
    return std::chrono::system_clock::time_point(std::chrono::seconds(1800000000));
  };
  options.acquireToken = [gate]() -> auth::OAuthTokenResult
  {
    std::unique_lock lock(gate->mutex);
    ++gate->acquisitions;
    gate->cv.notify_all();
    gate->cv.wait_for(lock, std::chrono::seconds(10), [gate]() -> bool { return gate->releaseOldLeader; });
    auth::OAuthTokenSuccess success;
    success.accessToken = "stale-old-leader-tok";
    success.tokenType = "Bearer";
    success.expiresIn = std::chrono::seconds(3600);
    success.issuer = std::string(kIssuerA);
    return success;
  };

  const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));
  std::future<std::optional<std::string>> oldLeader = std::async(std::launch::async, [provider]() -> std::optional<std::string> { return provider->accessToken(); });
  {
    std::unique_lock lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(5), [gate]() -> bool { return gate->acquisitions >= 1; }));
  }

  // Park a waiter behind the old leader.
  std::future<std::optional<std::string>> waiter = std::async(std::launch::async, [provider]() -> std::optional<std::string> { return provider->accessToken(); });
  {
    std::unique_lock lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(5), [gate]() -> bool { return gate->clockCalls >= 2; }));
  }
  // Ensure waiter is actually parked while oldLeader is still blocked.
  REQUIRE(waiter.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);

  // Rebind while oldLeader is STILL blocked!
  provider->rebind(std::string(kIssuerB),
                   []() -> auth::OAuthTokenResult
                   {
                     auth::OAuthTokenSuccess success;
                     success.accessToken = "new-issuer-b-tok";
                     success.tokenType = "Bearer";
                     success.expiresIn = std::chrono::seconds(3600);
                     success.issuer = std::string(kIssuerB);
                     return success;
                   });

  // Waiter MUST wake immediately and return issuer B's token BEFORE oldLeader is released.
  const bool waiterDoneBeforeRelease = waiter.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  gate->open();

  REQUIRE(waiterDoneBeforeRelease);
  REQUIRE(waiter.get() == std::optional<std::string>("new-issuer-b-tok"));
  REQUIRE(oldLeader.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  REQUIRE(oldLeader.get() == std::optional<std::string>("new-issuer-b-tok"));
}

TEST_CASE("Concurrent failed CachingAccessTokenProvider::accessToken callers each receive an independent exception instance", "[auth][oauth][token_provider][AU0-N-682]")
{
  struct SyncState
  {
    std::mutex mutex;
    std::condition_variable cv;
    int acquisitions = 0;
    int clockCalls = 0;
    int insideCatch = 0;
    bool releaseAcquire = false;
    bool releaseCatch = false;
  };

  const auto state = std::make_shared<SyncState>();
  auth::CachingAccessTokenProviderOptions options;
  options.issuer = std::string(kIssuerA);
  options.clock = [state]() -> std::chrono::system_clock::time_point
  {
    {
      const std::scoped_lock lock(state->mutex);
      ++state->clockCalls;
    }
    state->cv.notify_all();
    return std::chrono::system_clock::time_point(std::chrono::seconds(1800000000));
  };
  options.acquireToken = [state]() -> auth::OAuthTokenResult
  {
    std::unique_lock lock(state->mutex);
    ++state->acquisitions;
    state->cv.notify_all();
    state->cv.wait_for(lock, std::chrono::seconds(5), [state]() -> bool { return state->releaseAcquire; });
    auth::OAuthTokenErrorResponse error;
    error.statusCode = 401;
    error.error = "invalid_client";
    return error;
  };

  const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));

  struct CatchObservation
  {
    std::string errorCode;
    std::uintptr_t address = 0;
  };

  auto callOnce = [provider, state]() -> CatchObservation
  {
    try
    {
      static_cast<void>(provider->accessToken());
    }
    catch (const auth::OAuthTokenEndpointError &error)
    {
      CatchObservation observed;
      observed.errorCode = error.response().error;
      observed.address = reinterpret_cast<std::uintptr_t>(&error);
      std::unique_lock lock(state->mutex);
      ++state->insideCatch;
      if (state->insideCatch >= 3)
      {
        state->releaseCatch = true;
        state->cv.notify_all();
      }
      else
      {
        state->cv.wait_for(lock, std::chrono::seconds(5), [state]() -> bool { return state->releaseCatch; });
      }
      return observed;
    }
    return {};
  };

  std::future<CatchObservation> leader = std::async(std::launch::async, callOnce);
  {
    std::unique_lock lock(state->mutex);
    REQUIRE(state->cv.wait_for(lock, std::chrono::seconds(5), [state]() -> bool { return state->acquisitions >= 1; }));
  }
  std::future<CatchObservation> waiter1 = std::async(std::launch::async, callOnce);
  std::future<CatchObservation> waiter2 = std::async(std::launch::async, callOnce);
  {
    std::unique_lock lock(state->mutex);
    REQUIRE(state->cv.wait_for(lock, std::chrono::seconds(5), [state]() -> bool { return state->clockCalls >= 3; }));
  }

  {
    const std::scoped_lock lock(state->mutex);
    state->releaseAcquire = true;
  }
  state->cv.notify_all();

  const CatchObservation o0 = leader.get();
  const CatchObservation o1 = waiter1.get();
  const CatchObservation o2 = waiter2.get();

  REQUIRE(o0.errorCode == "invalid_client");
  REQUIRE(o1.errorCode == "invalid_client");
  REQUIRE(o2.errorCode == "invalid_client");
  REQUIRE(o0.address != 0U);
  REQUIRE(o0.address != o1.address);
  REQUIRE(o0.address != o2.address);
  REQUIRE(o1.address != o2.address);
}

TEST_CASE("CapturedException falls back to the original exception_ptr without terminating when cloning throws", "[auth][oauth][token_provider][AU0-P-940]")
{
  static_assert(noexcept(auth::detail::CapturedException::captureCurrent()));
  static_assert(std::is_nothrow_move_constructible_v<auth::detail::CapturedException>);

  const auto throwingCloner = [](const auto &value) -> std::conditional_t<std::is_same_v<std::decay_t<decltype(value)>, const char *>, std::string, std::decay_t<decltype(value)>>
  {
    static_cast<void>(value);
    throw std::bad_alloc();
  };
  // SDK exception path (captureSdkException): OAuthClientError
  {
    auth::detail::CapturedException captured;
    try
    {
      throw auth::OAuthClientError(auth::OAuthClientErrorCode::kNetworkFailure, "sdk clone allocation failure");
    }
    catch (const auth::OAuthClientError &)
    {
      captured = auth::detail::CapturedException::captureCurrentWith(throwingCloner);
    }

    REQUIRE(captured.hasError());
    REQUIRE(captured.usesExceptionPtrFallback());
    try
    {
      captured.rethrow();
      FAIL("Expected CapturedException::rethrow() to throw OAuthClientError");
    }
    catch (const auth::OAuthClientError &rethrown)
    {
      REQUIRE(rethrown.code() == auth::OAuthClientErrorCode::kNetworkFailure);
      REQUIRE(std::string(rethrown.what()) == "sdk clone allocation failure");
    }
  }

  // SDK exception path (captureSdkException): OAuthTokenEndpointError (copies OAuthTokenErrorResponse)
  {
    auth::detail::CapturedException captured;
    try
    {
      auth::OAuthTokenErrorResponse response;
      response.statusCode = 400;
      response.error = "invalid_grant";
      response.errorDescription = "expired grant payload";
      throw auth::OAuthTokenEndpointError(response);
    }
    catch (const auth::OAuthTokenEndpointError &)
    {
      captured = auth::detail::CapturedException::captureCurrentWith(throwingCloner);
    }

    REQUIRE(captured.hasError());
    REQUIRE(captured.usesExceptionPtrFallback());
    try
    {
      captured.rethrow();
      FAIL("Expected CapturedException::rethrow() to throw OAuthTokenEndpointError");
    }
    catch (const auth::OAuthTokenEndpointError &rethrown)
    {
      REQUIRE(rethrown.response().statusCode == 400);
      REQUIRE(rethrown.response().error == "invalid_grant");
      REQUIRE(rethrown.response().errorDescription == std::optional<std::string>("expired grant payload"));
    }
  }

  // Standard exception path (captureStandardException): std::runtime_error
  {
    auth::detail::CapturedException captured;
    try
    {
      throw std::runtime_error("standard clone allocation failure");
    }
    catch (const std::runtime_error &)
    {
      captured = auth::detail::CapturedException::captureCurrentWith(throwingCloner);
    }

    REQUIRE(captured.hasError());
    REQUIRE(captured.usesExceptionPtrFallback());
    try
    {
      captured.rethrow();
      FAIL("Expected CapturedException::rethrow() to throw std::runtime_error");
    }
    catch (const std::runtime_error &rethrown)
    {
      REQUIRE(std::string(rethrown.what()) == "standard clone allocation failure");
    }
  }

  // Baseline: normal captureCurrent() clones into an independent simultaneously-live exception object.
  {
    try
    {
      throw std::runtime_error("cloned normally");
    }
    catch (const std::runtime_error &original)
    {
      const auth::detail::CapturedException captured = auth::detail::CapturedException::captureCurrent();
      REQUIRE(captured.hasError());
      REQUIRE_FALSE(captured.usesExceptionPtrFallback());
      try
      {
        captured.rethrow();
        FAIL("Expected CapturedException::rethrow() to throw cloned std::runtime_error");
      }
      catch (const std::runtime_error &rethrown)
      {
        REQUIRE(std::string(rethrown.what()) == "cloned normally");
        REQUIRE(reinterpret_cast<std::uintptr_t>(&rethrown) != reinterpret_cast<std::uintptr_t>(&original));
      }
    }
  }
}

TEST_CASE("CachingAccessTokenProvider::rebind racing leader commit never leaves a waiter parked or returns an old-binding token", "[auth][oauth][token_provider][AU0-N-941]")
{
  struct ScopedSyncHook
  {
    explicit ScopedSyncHook(std::function<void(auth::detail::CachingTokenProviderSyncPoint)> hook) { auth::detail::setCachingTokenProviderSyncHook(std::move(hook)); }
    ~ScopedSyncHook() noexcept
    {
      try
      {
        auth::detail::setCachingTokenProviderSyncHook({});
      }
      catch (...)
      {
      }
    }
    ScopedSyncHook(const ScopedSyncHook &) = delete;
    ScopedSyncHook(ScopedSyncHook &&) = delete;
    auto operator=(const ScopedSyncHook &) -> ScopedSyncHook & = delete;
    auto operator=(ScopedSyncHook &&) -> ScopedSyncHook & = delete;
  };

  struct Gate
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool leaderInAcquire = false;
    bool releaseLeaderAcquire = false;
    bool waiterAttached = false;
    bool leaderAtPostCommit = false;
    bool releaseLeaderPostCommit = false;
    bool rebindCompleted = false;
    bool pausePostCommitOnce = true;

    auto releaseAll() noexcept -> void
    {
      {
        const std::scoped_lock lock(mutex);
        releaseLeaderAcquire = true;
        releaseLeaderPostCommit = true;
        rebindCompleted = true;
      }
      cv.notify_all();
    }
  };

  const auto gate = std::make_shared<Gate>();
  const auto acquisitionsB = std::make_shared<std::atomic<int>>(0);

  const ScopedSyncHook syncHook(
    [gate](auth::detail::CachingTokenProviderSyncPoint point) -> void
    {
      if (point == auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterAttach)
      {
        {
          const std::scoped_lock lock(gate->mutex);
          gate->waiterAttached = true;
        }
        gate->cv.notify_all();
        return;
      }

      if (point == auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterWake)
      {
        // Ensure the waiter cannot race ahead of rebind(B) if it observes pending->done
        // (e.g. via spurious wake or late arrival) before rebind(B) runs.
        std::unique_lock lock(gate->mutex);
        gate->cv.wait_for(lock, std::chrono::seconds(10), [gate]() -> bool { return gate->rebindCompleted; });
        return;
      }

      if (point == auth::detail::CachingTokenProviderSyncPoint::kLeaderAfterCommitBeforeNotify)
      {
        std::unique_lock lock(gate->mutex);
        if (!gate->pausePostCommitOnce)
        {
          return;
        }
        gate->pausePostCommitOnce = false;
        gate->leaderAtPostCommit = true;
        gate->cv.notify_all();
        gate->cv.wait_for(lock, std::chrono::seconds(10), [gate]() -> bool { return gate->releaseLeaderPostCommit; });
      }
    });

  auth::CachingAccessTokenProviderOptions options;
  options.issuer = std::string(kIssuerA);
  options.clock = []() -> std::chrono::system_clock::time_point { return std::chrono::system_clock::time_point(std::chrono::seconds(1800000000)); };
  options.acquireToken = [gate]() -> auth::OAuthTokenResult
  {
    std::unique_lock lock(gate->mutex);
    gate->leaderInAcquire = true;
    gate->cv.notify_all();
    gate->cv.wait_for(lock, std::chrono::seconds(10), [gate]() -> bool { return gate->releaseLeaderAcquire; });
    auth::OAuthTokenSuccess success;
    success.accessToken = "stale-as-a-tok";
    success.tokenType = "Bearer";
    success.expiresIn = std::chrono::seconds(3600);
    success.issuer = std::string(kIssuerA);
    return success;
  };

  const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));

  std::optional<std::string> leaderToken;
  std::optional<std::string> waiterToken;
  std::exception_ptr leaderError;
  std::exception_ptr waiterError;
  std::atomic<bool> waiterFinished {false};
  std::thread leaderThread;
  std::thread waiterThread;

  struct ThreadGuard
  {
    std::shared_ptr<Gate> gate;
    std::thread *leader;
    std::thread *waiter;
    ~ThreadGuard() noexcept
    {
      gate->releaseAll();
      if (waiter->joinable())
      {
        waiter->join();
      }
      if (leader->joinable())
      {
        leader->join();
      }
    }
  };
  const ThreadGuard guard {gate, &leaderThread, &waiterThread};

  leaderThread = std::thread(
    [provider, &leaderToken, &leaderError]() -> void
    {
      try
      {
        leaderToken = provider->accessToken();
      }
      catch (...)
      {
        leaderError = std::current_exception();
      }
    });

  {
    std::unique_lock lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(10), [gate]() -> bool { return gate->leaderInAcquire; }));
  }

  waiterThread = std::thread(
    [provider, &waiterToken, &waiterError, &waiterFinished]() -> void
    {
      try
      {
        waiterToken = provider->accessToken();
      }
      catch (...)
      {
        waiterError = std::current_exception();
      }
      waiterFinished.store(true, std::memory_order_release);
    });

  {
    std::unique_lock lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(10), [gate]() -> bool { return gate->waiterAttached; }));
    gate->releaseLeaderAcquire = true;
  }
  gate->cv.notify_all();

  // Pause leader right after releasing mutex_ in commit, before waking waiters.
  {
    std::unique_lock lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(10), [gate]() -> bool { return gate->leaderAtPostCommit; }));
  }

  // Complete rebind(B) while leader is paused before waking waiters.
  provider->rebind(std::string(kIssuerB),
                   [acquisitionsB]() -> auth::OAuthTokenResult
                   {
                     acquisitionsB->fetch_add(1);
                     auth::OAuthTokenSuccess success;
                     success.accessToken = "fresh-as-b-tok";
                     success.tokenType = "Bearer";
                     success.expiresIn = std::chrono::seconds(3600);
                     success.issuer = std::string(kIssuerB);
                     return success;
                   });

  // Release leader to wake waiters and allow waiter to proceed past post-rebind gate.
  {
    const std::scoped_lock lock(gate->mutex);
    gate->rebindCompleted = true;
    gate->releaseLeaderPostCommit = true;
  }
  gate->cv.notify_all();
  leaderThread.join();
  waiterThread.join();

  REQUIRE(leaderError == nullptr);
  REQUIRE(waiterError == nullptr);
  REQUIRE(waiterFinished.load(std::memory_order_acquire));
  // Waiter woke after rebind(B) completed: it must never return issuer A's token.
  REQUIRE(waiterToken != std::optional<std::string>("stale-as-a-tok"));
  REQUIRE(waiterToken == std::optional<std::string>("fresh-as-b-tok"));
  REQUIRE(acquisitionsB->load() >= 1);
}

TEST_CASE("CachingAccessTokenProvider waiter resuming after leader completion and rebind starts over against the new binding", "[auth][oauth][token_provider][AU0-N-942]")
{
  struct ScopedSyncHook
  {
    explicit ScopedSyncHook(std::function<void(auth::detail::CachingTokenProviderSyncPoint)> hook) { auth::detail::setCachingTokenProviderSyncHook(std::move(hook)); }
    ~ScopedSyncHook() noexcept
    {
      try
      {
        auth::detail::setCachingTokenProviderSyncHook({});
      }
      catch (...)
      {
      }
    }
    ScopedSyncHook(const ScopedSyncHook &) = delete;
    ScopedSyncHook(ScopedSyncHook &&) = delete;
    auto operator=(const ScopedSyncHook &) -> ScopedSyncHook & = delete;
    auto operator=(ScopedSyncHook &&) -> ScopedSyncHook & = delete;
  };

  struct Gate
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool leaderInAcquire = false;
    bool releaseLeaderAcquire = false;
    bool waiterAttached = false;
    bool waiterPaused = false;
    bool releaseWaiter = false;
    bool pauseWaiterOnce = true;

    auto releaseAll() noexcept -> void
    {
      {
        const std::scoped_lock lock(mutex);
        releaseLeaderAcquire = true;
        releaseWaiter = true;
      }
      cv.notify_all();
    }
  };

  auto runWaiterInterleaving = [](auth::detail::CachingTokenProviderSyncPoint pausePoint, bool leaderFails) -> void
  {
    const auto gate = std::make_shared<Gate>();
    const auto acquisitionsB = std::make_shared<std::atomic<int>>(0);

    const ScopedSyncHook syncHook(
      [gate, pausePoint](auth::detail::CachingTokenProviderSyncPoint point) -> void
      {
        if (point == auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterAttach)
        {
          {
            const std::scoped_lock lock(gate->mutex);
            gate->waiterAttached = true;
          }
          gate->cv.notify_all();
        }
        if (point != pausePoint)
        {
          return;
        }
        std::unique_lock lock(gate->mutex);
        if (!gate->pauseWaiterOnce)
        {
          return;
        }
        gate->pauseWaiterOnce = false;
        gate->waiterPaused = true;
        gate->cv.notify_all();
        gate->cv.wait_for(lock, std::chrono::seconds(10), [gate]() -> bool { return gate->releaseWaiter; });
      });
    auth::CachingAccessTokenProviderOptions options;
    options.issuer = std::string(kIssuerA);
    options.clock = []() -> std::chrono::system_clock::time_point { return std::chrono::system_clock::time_point(std::chrono::seconds(1800000000)); };
    options.acquireToken = [gate, leaderFails]() -> auth::OAuthTokenResult
    {
      std::unique_lock lock(gate->mutex);
      gate->leaderInAcquire = true;
      gate->cv.notify_all();
      gate->cv.wait_for(lock, std::chrono::seconds(10), [gate]() -> bool { return gate->releaseLeaderAcquire; });
      if (leaderFails)
      {
        throw auth::OAuthClientError(auth::OAuthClientErrorCode::kNetworkFailure, "stale issuer A failure");
      }
      auth::OAuthTokenSuccess success;
      success.accessToken = "stale-as-a-tok";
      success.tokenType = "Bearer";
      success.expiresIn = std::chrono::seconds(3600);
      success.issuer = std::string(kIssuerA);
      return success;
    };

    const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));

    std::optional<std::string> leaderToken;
    std::optional<std::string> waiterToken;
    std::exception_ptr leaderError;
    std::exception_ptr waiterError;
    std::thread leaderThread;
    std::thread waiterThread;

    struct ThreadGuard
    {
      std::shared_ptr<Gate> gate;
      std::thread *leader;
      std::thread *waiter;
      ~ThreadGuard() noexcept
      {
        gate->releaseAll();
        if (waiter->joinable())
        {
          waiter->join();
        }
        if (leader->joinable())
        {
          leader->join();
        }
      }
    };
    const ThreadGuard guard {gate, &leaderThread, &waiterThread};

    leaderThread = std::thread(
      [provider, &leaderToken, &leaderError]() -> void
      {
        try
        {
          leaderToken = provider->accessToken();
        }
        catch (...)
        {
          leaderError = std::current_exception();
        }
      });

    {
      std::unique_lock lock(gate->mutex);
      REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(10), [gate]() -> bool { return gate->leaderInAcquire; }));
    }

    waiterThread = std::thread(
      [provider, &waiterToken, &waiterError]() -> void
      {
        try
        {
          waiterToken = provider->accessToken();
        }
        catch (...)
        {
          waiterError = std::current_exception();
        }
      });

    if (pausePoint == auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterAttach)
    {
      // Wait for waiter to copy pending = inFlight_ and pause before waiting.
      {
        std::unique_lock lock(gate->mutex);
        REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(10), [gate]() -> bool { return gate->waiterPaused; }));
        gate->releaseLeaderAcquire = true;
      }
      gate->cv.notify_all();
      leaderThread.join();
    }
    else
    {
      // Wait for waiter to attach to inFlight_, then release leader so waiter wakes and pauses
      // at kWaiterAfterWake before returning.
      {
        std::unique_lock lock(gate->mutex);
        REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(10), [gate]() -> bool { return gate->waiterAttached; }));
        gate->releaseLeaderAcquire = true;
      }
      gate->cv.notify_all();
      leaderThread.join();
      std::unique_lock lock(gate->mutex);
      REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(10), [gate]() -> bool { return gate->waiterPaused; }));
    }
    if (leaderFails)
    {
      REQUIRE(leaderError != nullptr);
    }
    else
    {
      REQUIRE(leaderError == nullptr);
      REQUIRE(leaderToken == std::optional<std::string>("stale-as-a-tok"));
    }

    // Rebind to issuer B and complete rebind() BEFORE waiter resumes.
    provider->rebind(std::string(kIssuerB),
                     [acquisitionsB]() -> auth::OAuthTokenResult
                     {
                       acquisitionsB->fetch_add(1);
                       auth::OAuthTokenSuccess success;
                       success.accessToken = "fresh-as-b-tok";
                       success.tokenType = "Bearer";
                       success.expiresIn = std::chrono::seconds(3600);
                       success.issuer = std::string(kIssuerB);
                       return success;
                     });

    // Resume waiter: it must NOT return issuer A's token or rethrow issuer A's failure.
    {
      const std::scoped_lock lock(gate->mutex);
      gate->releaseWaiter = true;
    }
    gate->cv.notify_all();
    waiterThread.join();

    REQUIRE(waiterError == nullptr);
    REQUIRE(waiterToken != std::optional<std::string>("stale-as-a-tok"));
    REQUIRE(waiterToken == std::optional<std::string>("fresh-as-b-tok"));
    REQUIRE(acquisitionsB->load() == 1);
  };

  SECTION("waiter pauses after attaching to inFlight_ while leader commits A and rebind(B) completes")
  {
    runWaiterInterleaving(auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterAttach, /*leaderFails=*/false);
  }

  SECTION("waiter pauses after waking from cv.wait while rebind(B) completes")
  {
    runWaiterInterleaving(auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterWake, /*leaderFails=*/false);
  }

  SECTION("waiter pauses after attaching while leader fails on A and rebind(B) completes")
  {
    runWaiterInterleaving(auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterAttach, /*leaderFails=*/true);
  }
}

// stop() answers every caller waiting for an acquisition with the stop error without waiting for
// the acquireToken that runs, fails every later call and ignores a later rebind(). The token that
// acquisition returns late reaches neither its own caller nor the cache, and acquireToken is
// released once that call has returned.
TEST_CASE("CachingAccessTokenProvider::stop() ends waiting callers with the stop error and every later call fails", "[auth][oauth][token_provider]")
{
  struct Gate
  {
    Signal leaderInAcquire;
    Signal releaseAcquire;
    Signal followerAttached;
    EventCounter acquisitions;
  };
  const auto gate = std::make_shared<Gate>();
  const SyncHookScope syncHook(
    [gate](auth::detail::CachingTokenProviderSyncPoint point) -> void
    {
      if (point == auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterAttach)
      {
        gate->followerAttached.open();
      }
    });

  std::weak_ptr<int> acquireTokenAlive;
  const auto provider = [&gate, &acquireTokenAlive]() -> std::shared_ptr<auth::CachingAccessTokenProvider>
  {
    const auto sentinel = std::make_shared<int>(0);
    acquireTokenAlive = sentinel;
    auth::CachingAccessTokenProviderOptions options;
    options.issuer = std::string(kIssuerA);
    options.clock = fixedClock();
    options.acquireToken = [gate, sentinel]() -> auth::OAuthTokenResult
    {
      gate->acquisitions.add();
      gate->leaderInAcquire.open();
      static_cast<void>(gate->releaseAcquire.waitFor(kGateSafety));
      return bearerFrom(kIssuerA, "late-tok");
    };
    return std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));
  }();

  std::future<TokenCallOutcome> leader;
  std::future<TokenCallOutcome> follower;
  std::future<void> stopper;
  const ReleaseOnExit release([gate]() -> void { gate->releaseAcquire.open(); });
  leader = std::async(std::launch::async, [provider]() -> TokenCallOutcome { return callAccessToken(*provider); });
  REQUIRE(gate->leaderInAcquire.waitFor(kMustHappen));
  follower = std::async(std::launch::async, [provider]() -> TokenCallOutcome { return callAccessToken(*provider); });
  REQUIRE(gate->followerAttached.waitFor(kMustHappen));

  stopper = std::async(std::launch::async, [provider]() -> void { provider->stop(); });
  // stop() returns while acquireToken still runs, and the waiting caller ends with it.
  REQUIRE(stopper.wait_for(kMustHappen) == std::future_status::ready);
  REQUIRE(follower.wait_for(kMustHappen) == std::future_status::ready);
  const TokenCallOutcome followerOutcome = follower.get();
  const TokenCallOutcome callAfterStop = callAccessToken(*provider);
  provider->rebind(std::string(kIssuerB), []() -> auth::OAuthTokenResult { return bearerFrom(kIssuerB, "rebound-tok"); });

  gate->releaseAcquire.open();
  REQUIRE(leader.wait_for(kMustHappen) == std::future_status::ready);
  const TokenCallOutcome leaderOutcome = leader.get();
  const TokenCallOutcome callAfterLateToken = callAccessToken(*provider);

  INFO("follower: " << followerOutcome.describe() << "; call after stop: " << callAfterStop.describe() << "; leader: " << leaderOutcome.describe()
                    << "; call after the late token: " << callAfterLateToken.describe());
  CHECK(followerOutcome.endedByStop());
  CHECK(callAfterStop.endedByStop());
  CHECK(provider->issuer() == kIssuerA);
  CHECK(leaderOutcome.endedByStop());
  CHECK(callAfterLateToken.endedByStop());
  CHECK(gate->acquisitions.count() == 1);
  CHECK(acquireTokenAlive.expired());
}

// Destroying the provider stops it: a caller waiting for the acquisition another caller started
// ends with the stop error, and the destructor does not wait for the acquireToken that runs. The
// running call keeps the provider's state alive until it returns; the token its acquireToken
// returns late does not reach that caller, and the state that could cache it is gone then.
TEST_CASE("CachingAccessTokenProvider: destroying the provider during an acquisition answers waiting callers and keeps the late token from its caller and the cache",
          "[auth][oauth][token_provider]")
{
  struct Gate
  {
    Signal leaderInAcquire;
    Signal releaseAcquire;
    Signal followerAttached;
    EventCounter acquisitions;
  };
  const auto gate = std::make_shared<Gate>();
  const SyncHookScope syncHook(
    [gate](auth::detail::CachingTokenProviderSyncPoint point) -> void
    {
      if (point == auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterAttach)
      {
        gate->followerAttached.open();
      }
    });

  // The clock is part of the provider's state: it lives exactly as long as that state.
  std::weak_ptr<int> stateAlive;
  auto provider = [&gate, &stateAlive]() -> std::unique_ptr<auth::CachingAccessTokenProvider>
  {
    const auto state = std::make_shared<int>(0);
    stateAlive = state;
    auth::CachingAccessTokenProviderOptions options;
    options.issuer = std::string(kIssuerA);
    options.clock = [state]() -> std::chrono::system_clock::time_point { return std::chrono::system_clock::time_point(std::chrono::seconds(1800000000)); };
    options.acquireToken = [gate]() -> auth::OAuthTokenResult
    {
      gate->acquisitions.add();
      gate->leaderInAcquire.open();
      static_cast<void>(gate->releaseAcquire.waitFor(kGateSafety));
      return bearerFrom(kIssuerA, "late-tok");
    };
    return std::make_unique<auth::CachingAccessTokenProvider>(std::move(options));
  }();
  auth::CachingAccessTokenProvider *const calls = provider.get();

  std::future<TokenCallOutcome> leader;
  std::future<TokenCallOutcome> follower;
  std::future<void> destroyer;
  const ReleaseOnExit release([gate]() -> void { gate->releaseAcquire.open(); });
  leader = std::async(std::launch::async, [calls]() -> TokenCallOutcome { return callAccessToken(*calls); });
  REQUIRE(gate->leaderInAcquire.waitFor(kMustHappen));
  follower = std::async(std::launch::async, [calls]() -> TokenCallOutcome { return callAccessToken(*calls); });
  REQUIRE(gate->followerAttached.waitFor(kMustHappen));

  destroyer = std::async(std::launch::async, [&provider]() -> void { provider.reset(); });
  REQUIRE(destroyer.wait_for(kMustHappen) == std::future_status::ready);
  REQUIRE(follower.wait_for(kMustHappen) == std::future_status::ready);
  const TokenCallOutcome followerOutcome = follower.get();
  const bool stateKeptByRunningCall = !stateAlive.expired();

  gate->releaseAcquire.open();
  REQUIRE(leader.wait_for(kMustHappen) == std::future_status::ready);
  const TokenCallOutcome leaderOutcome = leader.get();

  INFO("follower: " << followerOutcome.describe() << "; leader: " << leaderOutcome.describe());
  CHECK(followerOutcome.endedByStop());
  CHECK(stateKeptByRunningCall);
  CHECK(leaderOutcome.endedByStop());
  CHECK(stateAlive.expired());
  CHECK(gate->acquisitions.count() == 1);
}

// The opt-in bound: a caller that waits for another caller's acquisition longer than its
// acquisitionWaitTimeout withdraws and fails with a network failure. The acquisition goes on, and
// its token answers its own caller and later calls without another acquisition.
TEST_CASE("CachingAccessTokenProvider: a caller whose acquisitionWaitTimeout passes while the acquisition runs withdraws with a network failure", "[auth][oauth][token_provider]")
{
  constexpr std::chrono::milliseconds kWaitTimeout {20};
  struct Gate
  {
    Signal leaderInAcquire;
    Signal releaseAcquire;
    Signal followerTimedOut;
    EventCounter acquisitions;
  };
  const auto gate = std::make_shared<Gate>();
  const SyncHookScope syncHook(
    [gate](auth::detail::CachingTokenProviderSyncPoint point) -> void
    {
      if (point == auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterWaitTimeout)
      {
        gate->followerTimedOut.open();
      }
    });

  auth::CachingAccessTokenProviderOptions options;
  options.issuer = std::string(kIssuerA);
  options.clock = fixedClock();
  options.acquireToken = [gate]() -> auth::OAuthTokenResult
  {
    gate->acquisitions.add();
    gate->leaderInAcquire.open();
    static_cast<void>(gate->releaseAcquire.waitFor(kGateSafety));
    return bearerFrom(kIssuerA, "leader-tok");
  };
  const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options), kWaitTimeout);

  std::future<TokenCallOutcome> leader;
  std::future<TokenCallOutcome> follower;
  const ReleaseOnExit release([gate]() -> void { gate->releaseAcquire.open(); });
  leader = std::async(std::launch::async, [provider]() -> TokenCallOutcome { return callAccessToken(*provider); });
  REQUIRE(gate->leaderInAcquire.waitFor(kMustHappen));
  follower = std::async(std::launch::async, [provider]() -> TokenCallOutcome { return callAccessToken(*provider); });
  // The follower ends by its own bound while the acquisition still runs.
  REQUIRE(follower.wait_for(kMustHappen) == std::future_status::ready);
  const TokenCallOutcome followerOutcome = follower.get();
  const bool leaderStillRunning = leader.wait_for(std::chrono::milliseconds::zero()) == std::future_status::timeout;

  gate->releaseAcquire.open();
  REQUIRE(leader.wait_for(kMustHappen) == std::future_status::ready);
  const TokenCallOutcome leaderOutcome = leader.get();
  const TokenCallOutcome laterCall = callAccessToken(*provider);

  INFO("follower: " << followerOutcome.describe() << "; leader: " << leaderOutcome.describe() << "; later call: " << laterCall.describe());
  CHECK(gate->followerTimedOut.isOpen());
  CHECK(leaderStillRunning);
  CHECK(followerOutcome.errorCode == std::optional<auth::OAuthClientErrorCode>(auth::OAuthClientErrorCode::kNetworkFailure));
  CHECK(followerOutcome.error.find("Timed out") != std::string::npos);
  CHECK(leaderOutcome.token == std::optional<std::string>("leader-tok"));
  CHECK(laterCall.token == std::optional<std::string>("leader-tok"));
  CHECK(gate->acquisitions.count() == 1);
}

// A caller whose acquisitionWaitTimeout passes after the leader already took it out of the
// waiting callers has the leader's answer on the way: it returns that answer instead of failing
// with the timeout. The hooks order it: the follower's wait starts after the leader's commit, and
// the leader answers only once that wait has timed out.
TEST_CASE("CachingAccessTokenProvider: a caller whose acquisitionWaitTimeout passes after the leader took it as answered returns the leader's token",
          "[auth][oauth][token_provider]")
{
  constexpr std::chrono::milliseconds kWaitTimeout {1};
  struct Gate
  {
    Signal leaderInAcquire;
    Signal releaseAcquire;
    Signal followerAttached;
    Signal leaderCommitted;
    Signal followerTimedOut;
    EventCounter acquisitions;
  };
  const auto gate = std::make_shared<Gate>();
  const SyncHookScope syncHook(
    [gate](auth::detail::CachingTokenProviderSyncPoint point) -> void
    {
      if (point == auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterAttach)
      {
        gate->followerAttached.open();
        static_cast<void>(gate->leaderCommitted.waitFor(kGateSafety));
      }
      else if (point == auth::detail::CachingTokenProviderSyncPoint::kLeaderAfterCommitBeforeNotify)
      {
        gate->leaderCommitted.open();
        static_cast<void>(gate->followerTimedOut.waitFor(kGateSafety));
      }
      else if (point == auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterWaitTimeout)
      {
        gate->followerTimedOut.open();
      }
    });

  auth::CachingAccessTokenProviderOptions options;
  options.issuer = std::string(kIssuerA);
  options.clock = fixedClock();
  options.acquireToken = [gate]() -> auth::OAuthTokenResult
  {
    gate->acquisitions.add();
    gate->leaderInAcquire.open();
    static_cast<void>(gate->releaseAcquire.waitFor(kGateSafety));
    return bearerFrom(kIssuerA, "leader-tok");
  };
  const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options), kWaitTimeout);

  std::future<TokenCallOutcome> leader;
  std::future<TokenCallOutcome> follower;
  const ReleaseOnExit release(
    [gate]() -> void
    {
      gate->releaseAcquire.open();
      gate->leaderCommitted.open();
      gate->followerTimedOut.open();
    });
  leader = std::async(std::launch::async, [provider]() -> TokenCallOutcome { return callAccessToken(*provider); });
  REQUIRE(gate->leaderInAcquire.waitFor(kMustHappen));
  follower = std::async(std::launch::async, [provider]() -> TokenCallOutcome { return callAccessToken(*provider); });
  REQUIRE(gate->followerAttached.waitFor(kMustHappen));
  gate->releaseAcquire.open();

  REQUIRE(leader.wait_for(kMustHappen) == std::future_status::ready);
  REQUIRE(follower.wait_for(kMustHappen) == std::future_status::ready);
  const TokenCallOutcome leaderOutcome = leader.get();
  const TokenCallOutcome followerOutcome = follower.get();

  INFO("leader: " << leaderOutcome.describe() << "; follower: " << followerOutcome.describe());
  REQUIRE(gate->followerTimedOut.isOpen());
  CHECK(leaderOutcome.token == std::optional<std::string>("leader-tok"));
  CHECK(followerOutcome.token == std::optional<std::string>("leader-tok"));
  CHECK(gate->acquisitions.count() == 1);
}

// rebind() lands while the acquisition it supersedes still runs, and another caller has started
// the acquisition of the new binding with a third caller waiting for it. The superseded leader's
// commit leaves that acquisition in flight and caches nothing: the superseded leader starts over
// as one more waiting caller, and the new binding's single acquisition answers all three.
TEST_CASE("CachingAccessTokenProvider: a superseded leader's commit leaves the acquisition of the new binding and its waiting callers in place", "[auth][oauth][token_provider]")
{
  struct Gate
  {
    Signal oldInAcquire;
    Signal releaseOld;
    Signal newInAcquire;
    Signal releaseNew;
    EventCounter attached;
    EventCounter oldAcquisitions;
    EventCounter newAcquisitions;
  };
  const auto gate = std::make_shared<Gate>();
  const SyncHookScope syncHook(
    [gate](auth::detail::CachingTokenProviderSyncPoint point) -> void
    {
      if (point == auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterAttach)
      {
        gate->attached.add();
      }
    });

  auth::CachingAccessTokenProviderOptions options;
  options.issuer = std::string(kIssuerA);
  options.clock = fixedClock();
  options.acquireToken = [gate]() -> auth::OAuthTokenResult
  {
    gate->oldAcquisitions.add();
    gate->oldInAcquire.open();
    static_cast<void>(gate->releaseOld.waitFor(kGateSafety));
    return bearerFrom(kIssuerA, "stale-a-tok");
  };
  const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));

  std::future<TokenCallOutcome> oldLeader;
  std::future<TokenCallOutcome> newLeader;
  std::future<TokenCallOutcome> follower;
  const ReleaseOnExit release(
    [gate]() -> void
    {
      gate->releaseOld.open();
      gate->releaseNew.open();
    });
  oldLeader = std::async(std::launch::async, [provider]() -> TokenCallOutcome { return callAccessToken(*provider); });
  REQUIRE(gate->oldInAcquire.waitFor(kMustHappen));

  provider->rebind(std::string(kIssuerB),
                   [gate]() -> auth::OAuthTokenResult
                   {
                     gate->newAcquisitions.add();
                     gate->newInAcquire.open();
                     static_cast<void>(gate->releaseNew.waitFor(kGateSafety));
                     return bearerFrom(kIssuerB, "fresh-b-tok");
                   });
  newLeader = std::async(std::launch::async, [provider]() -> TokenCallOutcome { return callAccessToken(*provider); });
  REQUIRE(gate->newInAcquire.waitFor(kMustHappen));
  follower = std::async(std::launch::async, [provider]() -> TokenCallOutcome { return callAccessToken(*provider); });
  REQUIRE(gate->attached.waitFor(1, kMustHappen));

  gate->releaseOld.open();
  // The superseded leader commits, starts over and waits for the new binding's acquisition.
  REQUIRE(gate->attached.waitFor(2, kMustHappen));
  gate->releaseNew.open();

  REQUIRE(oldLeader.wait_for(kMustHappen) == std::future_status::ready);
  REQUIRE(newLeader.wait_for(kMustHappen) == std::future_status::ready);
  REQUIRE(follower.wait_for(kMustHappen) == std::future_status::ready);
  const TokenCallOutcome oldLeaderOutcome = oldLeader.get();
  const TokenCallOutcome newLeaderOutcome = newLeader.get();
  const TokenCallOutcome followerOutcome = follower.get();
  const TokenCallOutcome laterCall = callAccessToken(*provider);

  INFO("superseded leader: " << oldLeaderOutcome.describe() << "; new leader: " << newLeaderOutcome.describe() << "; follower: " << followerOutcome.describe()
                             << "; later call: " << laterCall.describe());
  CHECK(oldLeaderOutcome.token == std::optional<std::string>("fresh-b-tok"));
  CHECK(newLeaderOutcome.token == std::optional<std::string>("fresh-b-tok"));
  CHECK(followerOutcome.token == std::optional<std::string>("fresh-b-tok"));
  CHECK(laterCall.token == std::optional<std::string>("fresh-b-tok"));
  CHECK(gate->oldAcquisitions.count() == 1);
  CHECK(gate->newAcquisitions.count() == 1);
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
