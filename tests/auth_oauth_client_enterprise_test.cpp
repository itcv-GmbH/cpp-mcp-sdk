// EMA: the Enterprise-Managed Authorization extension (plan section 6.7, rows EMA-01 to
// EMA-07; ID-JAG draft-04, with the draft-06 refusals handled). The provider runs against
// scripted HTTP peers that play MCP server, resource authorization server and enterprise IdP
// (every request byte is recorded), and once over real loopback sockets in the shape of the
// conformance scenario.

#include <algorithm>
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
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/server_capabilities.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/transport/transport.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

namespace auth = mcp::auth;
namespace jose = mcp::auth::jose;
namespace http = mcp::transport::http;
using mcp::jsonrpc::JsonValue;

constexpr std::string_view kEndpoint = "https://mcp.example.com/mcp";
constexpr std::string_view kEncodedResource = "https%3A%2F%2Fmcp.example.com%2Fmcp";
constexpr std::string_view kPrmPathUrl = "https://mcp.example.com/.well-known/oauth-protected-resource/mcp";
constexpr std::string_view kIssuer = "https://auth.example.com";
constexpr std::string_view kEncodedIssuer = "https%3A%2F%2Fauth.example.com";
constexpr std::string_view kAsMetadataUrl = "https://auth.example.com/.well-known/oauth-authorization-server";
constexpr std::string_view kTokenEndpoint = "https://auth.example.com/token";
constexpr std::string_view kIdpIssuer = "https://idp.example.com";
constexpr std::string_view kIdpTokenEndpoint = "https://idp.example.com/oauth2/token";
constexpr std::string_view kClientId = "ema-client";
constexpr std::string_view kClientSecret = "ema-secret-a26d84873504";
// base64("ema-client:ema-secret-a26d84873504")
constexpr std::string_view kBasicCredentials = "Basic ZW1hLWNsaWVudDplbWEtc2VjcmV0LWEyNmQ4NDg3MzUwNA==";
constexpr std::string_view kIdpClientId = "idp-client";
constexpr std::string_view kIdpClientSecret = "idp-secret-2ec954a1d606";
constexpr std::string_view kIdToken = "eyJraWQiOiJzMTZ0cVNtODgifQ.eyJzdWIiOiJVMDE5NDg4MjI3In0.aWQtdG9rZW4tc2lnbmF0dXJl";
constexpr std::string_view kChallenge = R"(Bearer resource_metadata="https://mcp.example.com/.well-known/oauth-protected-resource/mcp")";
constexpr std::string_view kEncodedTokenExchange = "urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Atoken-exchange";
constexpr std::string_view kEncodedJwtBearer = "urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer";
constexpr std::string_view kEncodedIdJag = "urn%3Aietf%3Aparams%3Aoauth%3Atoken-type%3Aid-jag";
constexpr std::string_view kEncodedIdTokenType = "urn%3Aietf%3Aparams%3Aoauth%3Atoken-type%3Aid_token";
constexpr std::string_view kEncodedSaml2Type = "urn%3Aietf%3Aparams%3Aoauth%3Atoken-type%3Asaml2";
constexpr std::string_view kEncodedRefreshTokenType = "urn%3Aietf%3Aparams%3Aoauth%3Atoken-type%3Arefresh_token";
constexpr std::string_view kFormContentType = "application/x-www-form-urlencoded";

// RFC 7515 A.3 P-256 key (PKCS#8).
constexpr std::string_view kEcPrivateKeyPem = R"(-----BEGIN PRIVATE KEY-----
MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgjpsQnnGQmL+YBIff
H1136cspYG6+0iY7X1fCE9+E9LKhRANCAAR/zc4ncPbEXUGDy+5v20t7WAczNXvp
7xO6z248e9FURcfxRM0bvZt+hyzf7bnuufSzaV1uqQskrYpGIyiFiOWt
-----END PRIVATE KEY-----
)";

auto protectedResourceMetadata(std::string_view resource, std::string_view issuer) -> std::string
{
  return R"({"resource":")" + std::string(resource) + R"(","authorization_servers":[")" + std::string(issuer) + R"("]})";
}

/// Resource AS metadata in the shape the conformance AS publishes: jwt-bearer grant, Basic
/// authentication, an authorization endpoint this flow must never use, and no
/// authorization_grant_profiles_supported unless `extra` adds it.
auto authorizationServerMetadata(std::string_view issuer, std::string_view methods = R"(["client_secret_basic"])", std::string_view extra = "") -> std::string
{
  const std::string base(issuer);
  return R"({"issuer":")" + base + R"(","token_endpoint":")" + base + R"(/token","authorization_endpoint":")" + base
    + R"(/authorize","response_types_supported":["code"],"grant_types_supported":["urn:ietf:params:oauth:grant-type:jwt-bearer"],"token_endpoint_auth_methods_supported":)"
    + std::string(methods) + std::string(extra) + "}";
}

auto jsonResponse(std::uint16_t status, std::string body) -> auth::OAuthHttpResponse
{
  auth::OAuthHttpResponse response;
  response.statusCode = status;
  response.headers.push_back(auth::OAuthHttpHeader {"Content-Type", "application/json"});
  response.body = std::move(body);
  return response;
}

auto headerValue(const std::vector<auth::OAuthHttpHeader> &headers, std::string_view name) -> std::optional<std::string>
{
  for (const auth::OAuthHttpHeader &header : headers)
  {
    if (header.name == name)
    {
      return header.value;
    }
  }

  return std::nullopt;
}

/// Raw (still form-encoded) value of `name` in an application/x-www-form-urlencoded body.
auto formValue(std::string_view body, std::string_view name) -> std::optional<std::string>
{
  std::size_t begin = 0;
  while (begin <= body.size())
  {
    const std::size_t end = std::min(body.find('&', begin), body.size());
    const std::string_view pair = body.substr(begin, end - begin);
    if (pair.size() > name.size() && pair.substr(0, name.size()) == name && pair[name.size()] == '=')
    {
      return std::string(pair.substr(name.size() + 1));
    }

    begin = end + 1;
  }

  return std::nullopt;
}

auto contains(std::string_view haystack, std::string_view needle) -> bool
{
  return haystack.find(needle) != std::string_view::npos;
}

struct Peers;
using TokenEndpoint = std::function<auth::OAuthHttpResponse(Peers &, const auth::OAuthTokenHttpRequest &)>;

/// Scripted peers: the MCP endpoint (401 until it sees an accepted token), the published
/// documents, the IdP token endpoint and the resource AS token endpoint. `log` records every
/// request in order: "GET <url>", "IDP <url>", "AS <url>", "MCP <Authorization>".
struct Peers
{
  std::map<std::string, std::string> documents;
  std::vector<std::string> challenge = {std::string(kChallenge)};
  TokenEndpoint identityProvider;
  TokenEndpoint authorizationServer;
  std::vector<std::string> acceptedTokens;
  std::vector<std::string> issuedGrants;
  std::vector<std::string> log;
  std::vector<auth::OAuthTokenHttpRequest> idpRequests;
  std::vector<auth::OAuthTokenHttpRequest> asRequests;
  int grantsIssued = 0;
  int tokensIssued = 0;
  /// Lifetimes the default endpoints announce; std::nullopt omits expires_in.
  std::optional<int> grantLifetime = 300;
  std::optional<int> tokenLifetime = 3600;
};

auto lifetimeMember(const std::optional<int> &lifetime) -> std::string
{
  return lifetime.has_value() ? R"(,"expires_in":)" + std::to_string(*lifetime) : std::string();
}

/// IdP: answers every token exchange with a fresh ID-JAG "id-jag-N".
auto issueGrant(Peers &peers, const auth::OAuthTokenHttpRequest & /*request*/) -> auth::OAuthHttpResponse
{
  ++peers.grantsIssued;
  const std::string grant = "eyJ0eXAiOiJvYXV0aC1pZC1qYWcrand0In0.id-jag-" + std::to_string(peers.grantsIssued) + ".c2ln";
  peers.issuedGrants.push_back(grant);
  return jsonResponse(
    200, R"({"issued_token_type":"urn:ietf:params:oauth:token-type:id-jag","access_token":")" + grant + R"(","token_type":"N_A")" + lifetimeMember(peers.grantLifetime) + "}");
}

/// Resource AS: exchanges any ID-JAG the IdP issued for "ema-at-N".
auto issueAccessToken(Peers &peers, const auth::OAuthTokenHttpRequest &request) -> auth::OAuthHttpResponse
{
  const std::optional<std::string> assertion = formValue(request.body, "assertion");
  bool known = false;
  for (const std::string &grant : peers.issuedGrants)
  {
    known = known || assertion == grant;
  }

  if (!known)
  {
    return jsonResponse(400, R"({"error":"invalid_grant"})");
  }

  ++peers.tokensIssued;
  const std::string token = "ema-at-" + std::to_string(peers.tokensIssued);
  peers.acceptedTokens.push_back(token);
  return jsonResponse(200, R"({"access_token":")" + token + R"(","token_type":"Bearer")" + lifetimeMember(peers.tokenLifetime) + "}");
}

auto makePeers(std::string_view asMethods = R"(["client_secret_basic"])", std::string_view asExtra = "") -> std::shared_ptr<Peers>
{
  auto peers = std::make_shared<Peers>();
  peers->documents[std::string(kPrmPathUrl)] = protectedResourceMetadata(kEndpoint, kIssuer);
  peers->documents[std::string(kAsMetadataUrl)] = authorizationServerMetadata(kIssuer, asMethods, asExtra);
  peers->identityProvider = issueGrant;
  peers->authorizationServer = issueAccessToken;
  return peers;
}

auto discoveryFetcher(const std::shared_ptr<Peers> &peers) -> auth::DiscoveryHttpFetcher
{
  return [peers](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
  {
    peers->log.push_back("GET " + request.url);
    auth::DiscoveryHttpResponse response;
    const auto found = peers->documents.find(request.url);
    response.statusCode = found == peers->documents.end() ? 404 : 200;
    response.body = found == peers->documents.end() ? std::string() : found->second;
    return response;
  };
}

auto tokenExecutor(const std::shared_ptr<Peers> &peers) -> auth::OAuthHttpRequestExecutor
{
  return [peers](const auth::OAuthTokenHttpRequest &request) -> auth::OAuthHttpResponse
  {
    if (request.url == kIdpTokenEndpoint)
    {
      peers->log.push_back("IDP " + request.url);
      peers->idpRequests.push_back(request);
      return peers->identityProvider(*peers, request);
    }

    peers->log.push_back("AS " + request.url);
    peers->asRequests.push_back(request);
    return peers->authorizationServer(*peers, request);
  };
}

auto mcpExecutor(const std::shared_ptr<Peers> &peers) -> http::StreamableHttpClient::RequestExecutor
{
  return [peers](const http::ServerRequest &request) -> http::ServerResponse
  {
    const std::optional<std::string> authorization = http::getHeader(request.headers, http::kHeaderAuthorization);
    peers->log.push_back("MCP " + authorization.value_or("-"));
    http::ServerResponse response;
    for (const std::string &token : peers->acceptedTokens)
    {
      if (authorization == "Bearer " + token)
      {
        response.statusCode = 200;
        http::setHeader(response.headers, http::kHeaderContentType, "application/json");
        response.body = R"({"jsonrpc":"2.0","id":1,"result":{}})";
        return response;
      }
    }

    response.statusCode = 401;
    for (const std::string &value : peers->challenge)
    {
      response.headers.push_back(http::Header {std::string(http::kHeaderWwwAuthenticate), value});
    }

    return response;
  };
}

struct Clock
{
  std::shared_ptr<std::chrono::system_clock::time_point> now = std::make_shared<std::chrono::system_clock::time_point>(std::chrono::seconds(1800000000));

  [[nodiscard]] auto clock() const -> auth::OAuthClock
  {
    return [current = now]() -> std::chrono::system_clock::time_point { return *current; };
  }

  auto advance(std::chrono::seconds by) const -> void { *now += by; }
};

/// Identity assertion callback returning `tokens` in turn (the last one repeats) and counting calls.
struct AssertionSource
{
  std::shared_ptr<int> calls = std::make_shared<int>(0);
  std::vector<std::string> tokens = {std::string(kIdToken)};
  auth::EnterpriseSubjectTokenType type = auth::EnterpriseSubjectTokenType::kIdToken;

  [[nodiscard]] auto callback() const -> auth::EnterpriseIdentityAssertionCallback
  {
    return [count = calls, values = tokens, kind = type]() -> auth::EnterpriseIdentityAssertion
    {
      const std::size_t index = std::min(static_cast<std::size_t>(*count), values.size() - 1U);
      ++*count;
      return auth::EnterpriseIdentityAssertion {values.at(index), kind};
    };
  }
};

auto makeOptions(const std::shared_ptr<Peers> &peers, const AssertionSource &assertions = {}, const Clock &clock = {}) -> auth::EnterpriseManagedAuthorizationOptions
{
  auth::EnterpriseManagedAuthorizationOptions options;
  auth::OAuthResourceAuthorizationOptions &resource = options.resourceAuthorization;
  resource.mcpEndpointUrl = std::string(kEndpoint);
  resource.client.clientId = std::string(kClientId);
  resource.client.clientSecret = std::string(kClientSecret);
  resource.tokenHttpExecutor = tokenExecutor(peers);
  resource.discoveryHttpFetcher = discoveryFetcher(peers);
  resource.discoveryDnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
  resource.clock = clock.clock();
  // These scripted peers exercise binding on first discovery; EMA-N-021 covers the default.
  resource.bindCredentialsOnFirstDiscovery = true;

  options.identityProvider.issuer = std::string(kIdpIssuer);
  options.identityProvider.tokenEndpoint = std::string(kIdpTokenEndpoint);
  options.identityProvider.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"client_secret_post"};
  options.identityProviderClient.clientId = std::string(kIdpClientId);
  options.identityProviderClient.clientSecret = std::string(kIdpClientSecret);
  options.identityAssertion = assertions.callback();
  return options;
}

auto makeTransport(std::shared_ptr<auth::AccessTokenProvider> provider, http::StreamableHttpClient::RequestExecutor executor) -> std::unique_ptr<http::StreamableHttpClient>
{
  http::StreamableHttpClientOptions options;
  options.endpointUrl = std::string(kEndpoint);
  options.accessTokenProvider = std::move(provider);
  options.enableGetListen = false;
  return std::make_unique<http::StreamableHttpClient>(std::move(options), std::move(executor));
}

auto makeTransport(const std::shared_ptr<Peers> &peers, auth::EnterpriseManagedAuthorizationOptions options) -> std::unique_ptr<http::StreamableHttpClient>
{
  return makeTransport(std::make_shared<auth::EnterpriseManagedAuthorizationProvider>(std::move(options)), mcpExecutor(peers));
}

auto ping() -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Request request;
  request.id = std::int64_t {1};
  request.method = "ping";
  return mcp::jsonrpc::Message {request};
}

auto captureOAuthError(const std::function<void()> &operation) -> std::pair<auth::OAuthClientErrorCode, std::string>
{
  try
  {
    operation();
  }
  catch (const auth::OAuthClientError &error)
  {
    return {error.code(), error.what()};
  }

  FAIL("Expected an OAuthClientError");
  return {};
}

struct CapturedEnterpriseError
{
  auth::EnterpriseAuthorizationErrorCode reason = auth::EnterpriseAuthorizationErrorCode::kTokenExchangeRejected;
  auth::OAuthClientErrorCode code = auth::OAuthClientErrorCode::kInvalidInput;
  std::optional<auth::OAuthTokenErrorResponse> response;
  std::string message;
};

auto captureEnterpriseError(const std::function<void()> &operation) -> CapturedEnterpriseError
{
  try
  {
    operation();
  }
  catch (const auth::EnterpriseAuthorizationError &error)
  {
    return CapturedEnterpriseError {error.reason(), error.code(), error.response(), error.what()};
  }

  FAIL("Expected an EnterpriseAuthorizationError");
  return {};
}

auto sendFails(http::StreamableHttpClient &transport) -> CapturedEnterpriseError
{
  return captureEnterpriseError([&transport]() -> void { static_cast<void>(transport.send(ping())); });
}

/// None of the flow's credentials may appear in `text`.
auto requireNoSecrets(std::string_view text, const Peers &peers) -> void
{
  REQUIRE_FALSE(contains(text, kIdToken));
  REQUIRE_FALSE(contains(text, kClientSecret));
  REQUIRE_FALSE(contains(text, kIdpClientSecret));
  REQUIRE_FALSE(contains(text, kBasicCredentials.substr(6)));
  for (const std::string &grant : peers.issuedGrants)
  {
    REQUIRE_FALSE(contains(text, grant));
  }
}

auto countPrefix(const std::vector<std::string> &log, std::string_view prefix) -> std::size_t
{
  std::size_t count = 0;
  for (const std::string &entry : log)
  {
    count += entry.rfind(prefix, 0) == 0 ? 1U : 0U;
  }

  return count;
}

auto expectedIdpBody(std::string_view subjectToken, std::string_view encodedSubjectType, std::string_view scope) -> std::string
{
  std::string body = "grant_type=" + std::string(kEncodedTokenExchange) + "&requested_token_type=" + std::string(kEncodedIdJag) + "&audience=" + std::string(kEncodedIssuer)
    + "&subject_token=" + std::string(subjectToken) + "&subject_token_type=" + std::string(encodedSubjectType) + "&resource=" + std::string(kEncodedResource);
  if (!scope.empty())
  {
    body += "&scope=" + std::string(scope);
  }

  return body;
}

auto expectedAsBody(std::string_view grant) -> std::string
{
  return "grant_type=" + std::string(kEncodedJwtBearer) + "&assertion=" + std::string(grant) + "&resource=" + std::string(kEncodedResource);
}

// ---------------------------------------------------------------------------
// Extension declaration (EMA-06)
// ---------------------------------------------------------------------------

/// In-memory transport answering server/discover and everything else with an empty result.
class ScriptedTransport final : public mcp::transport::Transport
{
public:
  explicit ScriptedTransport(std::weak_ptr<mcp::client::Client> client)
    : client_(std::move(client))
  {
  }

  auto attach(std::weak_ptr<mcp::lifecycle::Session> /*session*/) -> void override {}
  auto start() -> void override { running_ = true; }
  auto stop() -> void override { running_ = false; }
  auto isRunning() const noexcept -> bool override { return running_; }

  auto send(mcp::jsonrpc::Message message) -> void override
  {
    if (!std::holds_alternative<mcp::jsonrpc::Request>(message))
    {
      return;
    }

    const auto &request = std::get<mcp::jsonrpc::Request>(message);
    {
      const std::scoped_lock lock(mutex_);
      requests_.push_back(request);
    }

    JsonValue result = JsonValue::object();
    result["resultType"] = "complete";
    if (request.method == "server/discover")
    {
      result["supportedVersions"] = JsonValue::array();
      result["supportedVersions"].push_back(std::string(mcp::sdk::kProtocolVersion20260728));
      result["capabilities"] = JsonValue::object();
    }

    mcp::jsonrpc::SuccessResponse response;
    response.id = request.id;
    response.result = std::move(result);
    if (const auto client = client_.lock())
    {
      client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {std::move(response)});
    }
  }

  [[nodiscard]] auto requestsFor(std::string_view method) const -> std::vector<mcp::jsonrpc::Request>
  {
    const std::scoped_lock lock(mutex_);
    std::vector<mcp::jsonrpc::Request> matching;
    for (const auto &request : requests_)
    {
      if (request.method == method)
      {
        matching.push_back(request);
      }
    }
    return matching;
  }

private:
  mutable std::mutex mutex_;
  std::weak_ptr<mcp::client::Client> client_;
  std::atomic<bool> running_ {false};
  std::vector<mcp::jsonrpc::Request> requests_;
};

auto declaredExtensions(const mcp::jsonrpc::Request &request) -> JsonValue
{
  const JsonValue &capabilities = request.params.value().at("_meta").at(std::string(mcp::sdk::kMetaClientCapabilitiesKey));
  return capabilities.contains("extensions") ? capabilities.at("extensions") : JsonValue::object();
}

auto modernClientRequest(const std::function<void(mcp::client::Client &)> &prepare) -> mcp::jsonrpc::Request
{
  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  prepare(*client);
  auto transport = std::make_shared<ScriptedTransport>(client);
  client->attachTransport(transport);
  client->start();
  static_cast<void>(client->discover());
  static_cast<void>(client->sendRequest("custom/ping", JsonValue::object()).get());
  client->stop();
  const auto requests = transport->requestsFor("custom/ping");
  REQUIRE(requests.size() == 1U);
  return requests.front();
}

auto advertisedCapabilities(const mcp::lifecycle::session::ServerCapabilities &capabilities) -> JsonValue
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = capabilities;
  auto server = mcp::server::Server::create(std::move(configuration));
  JsonValue meta = JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = JsonValue::object();
  JsonValue params = JsonValue::object();
  params["_meta"] = std::move(meta);
  mcp::jsonrpc::Request request;
  request.id = std::int64_t {900};
  request.method = "server/discover";
  request.params = std::move(params);
  const mcp::jsonrpc::Response response = server->handleRequest(mcp::jsonrpc::RequestContext {}, request).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  return std::get<mcp::jsonrpc::SuccessResponse>(response).result.at("capabilities");
}

// ---------------------------------------------------------------------------
// Real loopback sockets, shaped like the conformance scenario
// ---------------------------------------------------------------------------

/// One HttpServerRuntime on 127.0.0.1 playing IdP (issuer <base>/idp, public client, no
/// client authentication), resource AS (issuer <base>, client_secret_basic) and MCP server.
class LoopbackPeers
{
public:
  LoopbackPeers()
  {
    streamable_->setRequestHandler(
      [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> http::StreamableRequestResult
      {
        JsonValue result = JsonValue::object();
        result["resultType"] = "complete";
        if (request.method == "server/discover")
        {
          result["supportedVersions"] = JsonValue::array();
          result["supportedVersions"].push_back(std::string(mcp::sdk::kProtocolVersion20260728));
          result["capabilities"] = JsonValue::object();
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
    runtime_->setRequestHandler([state = state_, streamable = streamable_](const http::ServerRequest &request) -> http::ServerResponse
                                { return handle(*state, *streamable, request); });
    runtime_->start();
    state_->base = "http://127.0.0.1:" + std::to_string(runtime_->localPort());
  }

  LoopbackPeers(const LoopbackPeers &) = delete;
  LoopbackPeers(LoopbackPeers &&) = delete;
  auto operator=(const LoopbackPeers &) -> LoopbackPeers & = delete;
  auto operator=(LoopbackPeers &&) -> LoopbackPeers & = delete;
  ~LoopbackPeers() { runtime_->stop(); }

  [[nodiscard]] auto base() const -> std::string { return state_->base; }

  [[nodiscard]] auto log() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->log;
  }

  [[nodiscard]] auto mcpBodies() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->mcpBodies;
  }

private:
  struct State
  {
    std::mutex mutex;
    std::string base;
    std::vector<std::string> log;
    std::vector<std::string> mcpBodies;
  };

  static auto json(std::uint16_t status, std::string body) -> http::ServerResponse
  {
    http::ServerResponse response;
    response.statusCode = status;
    http::setHeader(response.headers, http::kHeaderContentType, "application/json");
    response.body = std::move(body);
    return response;
  }

  static auto handle(State &state, http::StreamableHttpServer &streamable, const http::ServerRequest &request) -> http::ServerResponse
  {
    const std::optional<std::string> authorization = http::getHeader(request.headers, http::kHeaderAuthorization);
    std::string base;
    {
      const std::scoped_lock lock(state.mutex);
      base = state.base;
      state.log.push_back(std::string(request.method == http::ServerRequestMethod::kGet ? "GET " : "POST ") + request.path + " " + authorization.value_or("-"));
    }

    const std::string encodedBase = "http%3A%2F%2F127.0.0.1%3A" + base.substr(base.rfind(':') + 1);
    if (request.path == "/.well-known/oauth-protected-resource/mcp")
    {
      return json(200, protectedResourceMetadata(base + "/mcp", base));
    }

    if (request.path == "/.well-known/oauth-authorization-server")
    {
      return json(200, authorizationServerMetadata(base));
    }

    if (request.path == "/idp/token")
    {
      const bool valid = formValue(request.body, "grant_type") == std::string(kEncodedTokenExchange) && formValue(request.body, "subject_token") == std::string(kIdToken)
        && formValue(request.body, "subject_token_type") == std::string(kEncodedIdTokenType) && formValue(request.body, "requested_token_type") == std::string(kEncodedIdJag)
        && formValue(request.body, "audience") == encodedBase && formValue(request.body, "resource") == encodedBase + "%2Fmcp"
        && formValue(request.body, "client_id") == std::string(kIdpClientId);
      if (!valid)
      {
        return json(400, R"({"error":"invalid_request"})");
      }

      return json(200, R"({"access_token":"loopback-id-jag","issued_token_type":"urn:ietf:params:oauth:token-type:id-jag","token_type":"N_A"})");
    }

    if (request.path == "/token")
    {
      if (authorization != std::string(kBasicCredentials) || formValue(request.body, "assertion") != std::string("loopback-id-jag"))
      {
        return json(400, R"({"error":"invalid_grant"})");
      }

      return json(200, R"({"access_token":"loopback-token","token_type":"Bearer","expires_in":3600})");
    }

    if (request.path != "/mcp")
    {
      return json(404, "{}");
    }

    if (authorization != std::string("Bearer loopback-token"))
    {
      http::ServerResponse challenge;
      challenge.statusCode = 401;
      http::setHeader(challenge.headers, http::kHeaderWwwAuthenticate, R"(Bearer resource_metadata=")" + base + R"(/.well-known/oauth-protected-resource/mcp")");
      return challenge;
    }

    {
      const std::scoped_lock lock(state.mutex);
      state.mcpBodies.push_back(request.body);
    }
    return streamable.handleRequest(request);
  }

  std::shared_ptr<State> state_ = std::make_shared<State>();
  std::shared_ptr<http::StreamableHttpServer> streamable_ = std::make_shared<http::StreamableHttpServer>();
  std::unique_ptr<http::HttpServerRuntime> runtime_;
};

}  // namespace

// ---------------------------------------------------------------------------
// EMA-01 token exchange at the IdP, EMA-03 jwt-bearer grant, EMA-07 the assertion callback
// ---------------------------------------------------------------------------

TEST_CASE("EMA-01/03: the token exchange and the jwt-bearer grant carry exactly the profile parameters", "[auth][oauth][ema][EMA-P-001]")
{
  const auto peers = makePeers();
  const AssertionSource assertions;
  auth::EnterpriseManagedAuthorizationOptions options = makeOptions(peers, assertions);
  options.resourceAuthorization.scopes = auth::OAuthScopeSet {{"mcp:read"}};
  const auto provider = std::make_shared<auth::EnterpriseManagedAuthorizationProvider>(std::move(options));
  const auto transport = makeTransport(provider, mcpExecutor(peers));

  const http::StreamableHttpSendResult result = transport->send(ping());

  REQUIRE(result.statusCode == 200);
  const std::vector<std::string> expectedLog = {
    "MCP -",
    "GET " + std::string(kPrmPathUrl),
    "GET " + std::string(kAsMetadataUrl),
    "IDP " + std::string(kIdpTokenEndpoint),
    "AS " + std::string(kTokenEndpoint),
    "MCP Bearer ema-at-1",
  };
  REQUIRE(peers->log == expectedLog);
  REQUIRE(*assertions.calls == 1);
  REQUIRE(provider->authorizationServerIssuer() == kIssuer);

  // Token exchange at the IdP (client_secret_post, as the IdP metadata advertises).
  REQUIRE(peers->idpRequests.size() == 1U);
  const auth::OAuthTokenHttpRequest &exchange = peers->idpRequests.front();
  REQUIRE(exchange.method == "POST");
  REQUIRE(headerValue(exchange.headers, "Content-Type") == std::optional<std::string>(kFormContentType));
  REQUIRE_FALSE(headerValue(exchange.headers, "Authorization").has_value());
  REQUIRE(exchange.body
          == expectedIdpBody(kIdToken, kEncodedIdTokenType, "mcp%3Aread") + "&client_id=" + std::string(kIdpClientId) + "&client_secret=" + std::string(kIdpClientSecret));

  // jwt-bearer grant at the resource AS (client_secret_basic), no scope: the ID-JAG carries it.
  REQUIRE(peers->asRequests.size() == 1U);
  const auth::OAuthTokenHttpRequest &grant = peers->asRequests.front();
  REQUIRE(grant.url == kTokenEndpoint);
  REQUIRE(headerValue(grant.headers, "Authorization") == std::optional<std::string>(kBasicCredentials));
  REQUIRE(grant.body == expectedAsBody(peers->issuedGrants.front()));
}

TEST_CASE("EMA-01: subject_token_type follows the assertion and a public IdP client sends only its client_id", "[auth][oauth][ema][EMA-P-002]")
{
  const std::vector<std::pair<auth::EnterpriseSubjectTokenType, std::string_view>> types = {
    {auth::EnterpriseSubjectTokenType::kSaml2, kEncodedSaml2Type},
    {auth::EnterpriseSubjectTokenType::kRefreshToken, kEncodedRefreshTokenType},
  };

  for (const auto &[type, encodedType] : types)
  {
    const auto peers = makePeers();
    AssertionSource assertions;
    assertions.type = type;
    assertions.tokens = {"PHNhbWw6QXNzZXJ0aW9uPg"};
    auth::EnterpriseManagedAuthorizationOptions options = makeOptions(peers, assertions);
    options.identityProvider.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"none"};
    options.identityProviderClient.clientSecret.reset();
    const auto transport = makeTransport(peers, std::move(options));

    REQUIRE(transport->send(ping()).statusCode == 200);

    REQUIRE(peers->idpRequests.size() == 1U);
    REQUIRE(peers->idpRequests.front().body == expectedIdpBody("PHNhbWw6QXNzZXJ0aW9uPg", encodedType, "") + "&client_id=" + std::string(kIdpClientId));
    REQUIRE(auth::enterpriseSubjectTokenTypeUri(type) == (type == auth::EnterpriseSubjectTokenType::kSaml2 ? auth::kTokenTypeSaml2 : auth::kTokenTypeRefreshToken));
  }
}

TEST_CASE("EMA-01/07: without an identity assertion nothing is exchanged", "[auth][oauth][ema][EMA-N-001]")
{
  const auto peers = makePeers();
  AssertionSource assertions;
  assertions.tokens = {""};
  const auto transport = makeTransport(peers, makeOptions(peers, assertions));

  const CapturedEnterpriseError error = sendFails(*transport);

  REQUIRE(error.reason == auth::EnterpriseAuthorizationErrorCode::kIdentityAssertionUnavailable);
  REQUIRE(error.code == auth::OAuthClientErrorCode::kInvalidInput);
  REQUIRE_FALSE(error.response.has_value());
  REQUIRE(*assertions.calls == 1);
  REQUIRE(peers->idpRequests.empty());
  REQUIRE(peers->asRequests.empty());
  REQUIRE(countPrefix(peers->log, "MCP ") == 1U);
}

TEST_CASE("EMA-01: the subject token never travels over plain http or to an IdP the client is not bound to", "[auth][oauth][ema][EMA-N-002]")
{
  const auto peers = makePeers();
  auth::EnterpriseManagedAuthorizationOptions plainHttp = makeOptions(peers);
  plainHttp.identityProvider.tokenEndpoint = std::string("http://idp.example.com/oauth2/token");
  const auto transport = makeTransport(peers, std::move(plainHttp));
  const auto [code, message] = captureOAuthError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
  REQUIRE(code == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
  REQUIRE_FALSE(contains(message, kIdToken));
  REQUIRE(countPrefix(peers->log, "IDP ") == 0U);
  REQUIRE(peers->asRequests.empty());

  const auto bound = makePeers();
  auth::EnterpriseManagedAuthorizationOptions misbound = makeOptions(bound);
  misbound.identityProviderClient.issuer = "https://other-idp.example.com";
  REQUIRE(captureOAuthError([&misbound]() -> void { auth::EnterpriseManagedAuthorizationProvider provider(misbound); }).first
          == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
  REQUIRE(bound->log.empty());
}

TEST_CASE("EMA-01/03: RFC 6749 errors, including the draft-06 invalid_target and access_denied, surface as typed errors", "[auth][oauth][ema][EMA-N-003]")
{
  struct Case
  {
    bool atIdentityProvider;
    std::uint16_t status;
    std::string error;
    auth::EnterpriseAuthorizationErrorCode reason;
  };
  const std::vector<Case> cases = {
    {true, 400, "invalid_target", auth::EnterpriseAuthorizationErrorCode::kInvalidTarget},
    {true, 403, "access_denied", auth::EnterpriseAuthorizationErrorCode::kAccessDenied},
    {true, 400, "invalid_grant", auth::EnterpriseAuthorizationErrorCode::kTokenExchangeRejected},
    {false, 400, "invalid_target", auth::EnterpriseAuthorizationErrorCode::kInvalidTarget},
    {false, 403, "access_denied", auth::EnterpriseAuthorizationErrorCode::kAccessDenied},
    {false, 401, "invalid_client", auth::EnterpriseAuthorizationErrorCode::kAccessTokenRequestRejected},
  };

  for (const Case &testCase : cases)
  {
    const auto peers = makePeers();
    const TokenEndpoint refuse = [testCase](Peers &, const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse
    { return jsonResponse(testCase.status, R"({"error":")" + testCase.error + R"(","error_description":"refused by policy"})"); };
    if (testCase.atIdentityProvider)
    {
      peers->identityProvider = refuse;
    }
    else
    {
      peers->authorizationServer = refuse;
    }
    const auto transport = makeTransport(peers, makeOptions(peers));

    const CapturedEnterpriseError error = sendFails(*transport);

    REQUIRE(error.reason == testCase.reason);
    REQUIRE(error.code == auth::OAuthClientErrorCode::kTokenEndpointError);
    REQUIRE(error.response.has_value());
    REQUIRE(error.response->error == testCase.error);
    REQUIRE(error.response->statusCode == testCase.status);
    REQUIRE(error.response->errorDescription == std::optional<std::string>("refused by policy"));
    REQUIRE(contains(error.message, testCase.error));
    requireNoSecrets(error.message, *peers);
    REQUIRE(peers->asRequests.size() == (testCase.atIdentityProvider ? 0U : 1U));
    REQUIRE(countPrefix(peers->log, "MCP Bearer") == 0U);
  }
}

// ---------------------------------------------------------------------------
// EMA-02 the token exchange response
// ---------------------------------------------------------------------------

TEST_CASE("EMA-02: an ID-JAG response is accepted with token_type N_A in any case and no expires_in", "[auth][oauth][ema][EMA-P-010]")
{
  const auto peers = makePeers();
  peers->identityProvider = [](Peers &state, const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse
  {
    state.issuedGrants.emplace_back("lowercase-type-grant");
    return jsonResponse(200, R"({"issued_token_type":"urn:ietf:params:oauth:token-type:id-jag","access_token":"lowercase-type-grant","token_type":"n_a","scope":"mcp:read"})");
  };
  const auto transport = makeTransport(peers, makeOptions(peers));

  REQUIRE(transport->send(ping()).statusCode == 200);

  REQUIRE(peers->asRequests.size() == 1U);
  REQUIRE(peers->asRequests.front().body == expectedAsBody("lowercase-type-grant"));
}

TEST_CASE("EMA-02: exchange responses that are not an ID-JAG are refused and never presented", "[auth][oauth][ema][EMA-N-010]")
{
  const std::vector<std::string> bodies = {
    R"({"issued_token_type":"urn:ietf:params:oauth:token-type:access_token","access_token":"not-a-grant","token_type":"N_A"})",
    R"({"issued_token_type":"urn:ietf:params:oauth:token-type:id-jag","access_token":"not-a-grant","token_type":"Bearer"})",
    R"({"access_token":"not-a-grant","token_type":"N_A"})",
  };

  for (const std::string &body : bodies)
  {
    const auto peers = makePeers();
    peers->identityProvider = [body](Peers &, const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse { return jsonResponse(200, body); };
    const auto transport = makeTransport(peers, makeOptions(peers));

    const CapturedEnterpriseError error = sendFails(*transport);

    REQUIRE(error.reason == auth::EnterpriseAuthorizationErrorCode::kInvalidTokenExchangeResponse);
    REQUIRE(error.code == auth::OAuthClientErrorCode::kInvalidTokenResponse);
    REQUIRE_FALSE(contains(error.message, "not-a-grant"));
    requireNoSecrets(error.message, *peers);
    REQUIRE(peers->idpRequests.size() == 1U);
    REQUIRE(peers->asRequests.empty());
    REQUIRE(countPrefix(peers->log, "MCP Bearer") == 0U);
  }
}

// ---------------------------------------------------------------------------
// EMA-03 the jwt-bearer grant at the resource AS
// ---------------------------------------------------------------------------

TEST_CASE("EMA-03: private_key_jwt authenticates the jwt-bearer grant with an assertion for the AS issuer", "[auth][oauth][ema][EMA-P-020]")
{
  const auto peers = makePeers(R"(["private_key_jwt"])", R"(,"token_endpoint_auth_signing_alg_values_supported":["ES256"])");
  const auto signer = std::make_shared<jose::PemJwsSigner>(kEcPrivateKeyPem);
  auth::EnterpriseManagedAuthorizationOptions options = makeOptions(peers);
  options.resourceAuthorization.client.clientSecret.reset();
  options.resourceAuthorization.client.assertionSigner = signer;
  const auto transport = makeTransport(peers, std::move(options));

  REQUIRE(transport->send(ping()).statusCode == 200);

  REQUIRE(peers->asRequests.size() == 1U);
  const auth::OAuthTokenHttpRequest &grant = peers->asRequests.front();
  REQUIRE_FALSE(headerValue(grant.headers, "Authorization").has_value());
  const std::string prefix =
    expectedAsBody(peers->issuedGrants.front()) + "&client_assertion_type=urn%3Aietf%3Aparams%3Aoauth%3Aclient-assertion-type%3Ajwt-bearer&client_assertion=";
  REQUIRE(grant.body.rfind(prefix, 0) == 0);
  REQUIRE_FALSE(formValue(grant.body, "client_id").has_value());
  const jose::VerifiedJws verified = jose::verifyJwsCompact(grant.body.substr(prefix.size()), signer->publicKey(), {jose::JwsAlgorithm::kEs256});
  const JsonValue claims = JsonValue::parse(verified.payload);
  REQUIRE(claims["iss"].as<std::string>() == kClientId);
  REQUIRE(claims["aud"].as<std::string>() == kIssuer);
}

TEST_CASE("EMA-03: no authorization redirect is ever used and an unauthenticated grant is refused before the IdP", "[auth][oauth][ema][EMA-N-020]")
{
  const auto peers = makePeers();
  const auto transport = makeTransport(peers, makeOptions(peers));
  REQUIRE(transport->send(ping()).statusCode == 200);
  for (const std::string &entry : peers->log)
  {
    REQUIRE_FALSE(contains(entry, "/authorize"));
  }
  for (const auth::OAuthTokenHttpRequest &request : peers->asRequests)
  {
    REQUIRE_FALSE(formValue(request.body, "code").has_value());
    REQUIRE_FALSE(formValue(request.body, "redirect_uri").has_value());
  }

  // The AS wants client_secret_basic; a client without a secret is refused before the subject
  // token leaves.
  const auto unauthenticated = makePeers();
  auth::EnterpriseManagedAuthorizationOptions options = makeOptions(unauthenticated);
  options.resourceAuthorization.client.clientSecret.reset();
  const auto refused = makeTransport(unauthenticated, std::move(options));
  const auto [code, message] = captureOAuthError([&refused]() -> void { static_cast<void>(refused->send(ping())); });
  REQUIRE(code == auth::OAuthClientErrorCode::kMetadataValidation);
  REQUIRE(unauthenticated->idpRequests.empty());
  REQUIRE(unauthenticated->asRequests.empty());
}

TEST_CASE("EMA-03: a resource client secret without a pinned issuer is refused before the IdP or any server sees anything", "[auth][oauth][ema][EMA-N-021]")
{
  // A hostile resource names its own authorization server as the ID-JAG audience and secret holder.
  const auto peers = makePeers();
  peers->documents[std::string(kPrmPathUrl)] = protectedResourceMetadata(kEndpoint, "https://evil.example.com");
  peers->documents["https://evil.example.com/.well-known/oauth-authorization-server"] = authorizationServerMetadata("https://evil.example.com", R"(["client_secret_basic"])");
  auth::EnterpriseManagedAuthorizationOptions options = makeOptions(peers);
  options.resourceAuthorization.bindCredentialsOnFirstDiscovery = false;

  const auto [code, message] = captureOAuthError([&peers, &options]() -> void { static_cast<void>(makeTransport(peers, options)->send(ping())); });

  REQUIRE(code == auth::OAuthClientErrorCode::kInvalidInput);
  requireNoSecrets(message, *peers);
  REQUIRE(peers->log.empty());
  REQUIRE(peers->idpRequests.empty());
  REQUIRE(peers->asRequests.empty());
}

// ---------------------------------------------------------------------------
// EMA-04 authorization_grant_profiles_supported is advisory
// ---------------------------------------------------------------------------

TEST_CASE("EMA-04: the flow is the same whether the id-jag profile is advertised or absent", "[auth][oauth][ema][EMA-P-030]")
{
  std::vector<std::string> asBodies;
  for (const std::string_view extra : {std::string_view(), std::string_view(R"(,"authorization_grant_profiles_supported":["urn:ietf:params:oauth:grant-profile:id-jag"])")})
  {
    const auto peers = makePeers(R"(["client_secret_basic"])", extra);
    const auto transport = makeTransport(peers, makeOptions(peers));
    REQUIRE(transport->send(ping()).statusCode == 200);
    REQUIRE(peers->asRequests.size() == 1U);
    asBodies.push_back(peers->asRequests.front().body);
  }

  REQUIRE(asBodies.at(0) == asBodies.at(1));
  REQUIRE(auth::kGrantProfileIdJag == "urn:ietf:params:oauth:grant-profile:id-jag");
}

TEST_CASE("EMA-04: a server advertising other profiles is neither refused nor sent another grant", "[auth][oauth][ema][EMA-N-030]")
{
  const auto peers = makePeers(R"(["client_secret_basic"])", R"(,"authorization_grant_profiles_supported":["urn:example:grant-profile:other"])");
  const auto transport = makeTransport(peers, makeOptions(peers));

  REQUIRE(transport->send(ping()).statusCode == 200);

  REQUIRE(countPrefix(peers->log, "IDP ") == 1U);
  REQUIRE(countPrefix(peers->log, "AS ") == 1U);
  REQUIRE(formValue(peers->asRequests.front().body, "grant_type") == std::optional<std::string>(kEncodedJwtBearer));
  for (const std::string &entry : peers->log)
  {
    REQUIRE_FALSE(contains(entry, "/authorize"));
  }
}

// ---------------------------------------------------------------------------
// EMA-05 renewal without refresh tokens
// ---------------------------------------------------------------------------

TEST_CASE("EMA-05: an expired access token is renewed by presenting the still valid ID-JAG again", "[auth][oauth][ema][EMA-P-040]")
{
  const auto peers = makePeers();
  peers->tokenLifetime = 60;
  peers->grantLifetime = 300;
  const AssertionSource assertions;
  const Clock clock;
  const auto transport = makeTransport(peers, makeOptions(peers, assertions, clock));
  REQUIRE(transport->send(ping()).statusCode == 200);

  clock.advance(std::chrono::seconds(61));
  REQUIRE(transport->send(ping()).statusCode == 200);

  REQUIRE(peers->idpRequests.size() == 1U);
  REQUIRE(*assertions.calls == 1);
  REQUIRE(peers->asRequests.size() == 2U);
  REQUIRE(peers->asRequests.at(0).body == expectedAsBody(peers->issuedGrants.front()));
  REQUIRE(peers->asRequests.at(1).body == expectedAsBody(peers->issuedGrants.front()));
  REQUIRE(peers->log.back() == "MCP Bearer ema-at-2");
}

TEST_CASE("EMA-05/07: an expired ID-JAG is replaced through a new exchange with a fresh assertion", "[auth][oauth][ema][EMA-P-041]")
{
  const auto peers = makePeers();
  peers->tokenLifetime = 30;
  peers->grantLifetime = 60;
  AssertionSource assertions;
  assertions.tokens = {std::string(kIdToken), "eyJzZWNvbmQiOnRydWV9.renewed-id-token.c2ln"};
  const Clock clock;
  const auto transport = makeTransport(peers, makeOptions(peers, assertions, clock));
  REQUIRE(transport->send(ping()).statusCode == 200);
  REQUIRE(*assertions.calls == 1);

  clock.advance(std::chrono::seconds(61));
  REQUIRE(transport->send(ping()).statusCode == 200);

  REQUIRE(*assertions.calls == 2);
  REQUIRE(peers->idpRequests.size() == 2U);
  REQUIRE(formValue(peers->idpRequests.at(0).body, "subject_token") == std::optional<std::string>(kIdToken));
  REQUIRE(formValue(peers->idpRequests.at(1).body, "subject_token") == std::optional<std::string>("eyJzZWNvbmQiOnRydWV9.renewed-id-token.c2ln"));
  REQUIRE(peers->asRequests.size() == 2U);
  REQUIRE(peers->asRequests.at(1).body == expectedAsBody(peers->issuedGrants.at(1)));
}

TEST_CASE("EMA-05: a refused re-presentation is answered with one fresh ID-JAG", "[auth][oauth][ema][EMA-P-042]")
{
  const auto peers = makePeers();
  peers->tokenLifetime = 60;
  peers->grantLifetime.reset();
  // The AS accepts each ID-JAG once (replay protection on jti). The executor has already
  // appended the current request to asRequests.
  peers->authorizationServer = [](Peers &state, const auth::OAuthTokenHttpRequest &request) -> auth::OAuthHttpResponse
  {
    const std::optional<std::string> assertion = formValue(request.body, "assertion");
    for (std::size_t index = 0; index + 1U < state.asRequests.size(); ++index)
    {
      if (formValue(state.asRequests.at(index).body, "assertion") == assertion)
      {
        return jsonResponse(400, R"({"error":"invalid_grant"})");
      }
    }

    return issueAccessToken(state, request);
  };
  const Clock clock;
  const auto transport = makeTransport(peers, makeOptions(peers, {}, clock));
  REQUIRE(transport->send(ping()).statusCode == 200);

  clock.advance(std::chrono::seconds(61));
  REQUIRE(transport->send(ping()).statusCode == 200);

  REQUIRE(peers->asRequests.size() == 3U);
  REQUIRE(formValue(peers->asRequests.at(1).body, "assertion") == std::optional<std::string>(peers->issuedGrants.at(0)));
  REQUIRE(formValue(peers->asRequests.at(2).body, "assertion") == std::optional<std::string>(peers->issuedGrants.at(1)));
  REQUIRE(peers->idpRequests.size() == 2U);
  REQUIRE(peers->log.back() == "MCP Bearer ema-at-2");
}

TEST_CASE("EMA-05: refresh tokens are never used, even when servers return them", "[auth][oauth][ema][EMA-N-040]")
{
  const auto peers = makePeers();
  peers->identityProvider = [](Peers &state, const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse
  {
    ++state.grantsIssued;
    const std::string grant = "grant-" + std::to_string(state.grantsIssued);
    state.issuedGrants.push_back(grant);
    return jsonResponse(200,
                        R"({"issued_token_type":"urn:ietf:params:oauth:token-type:id-jag","access_token":")" + grant
                          + R"(","token_type":"N_A","expires_in":30,"refresh_token":"idp-refresh-token"})");
  };
  peers->authorizationServer = [](Peers &state, const auth::OAuthTokenHttpRequest &request) -> auth::OAuthHttpResponse
  {
    auth::OAuthHttpResponse response = issueAccessToken(state, request);
    response.body.insert(response.body.size() - 1U, R"(,"refresh_token":"as-refresh-token")");
    return response;
  };
  peers->tokenLifetime = 20;
  const Clock clock;
  const auto transport = makeTransport(peers, makeOptions(peers, {}, clock));
  REQUIRE(transport->send(ping()).statusCode == 200);
  clock.advance(std::chrono::seconds(31));
  REQUIRE(transport->send(ping()).statusCode == 200);

  std::vector<auth::OAuthTokenHttpRequest> all = peers->idpRequests;
  all.insert(all.end(), peers->asRequests.begin(), peers->asRequests.end());
  REQUIRE(all.size() == 4U);
  for (const auth::OAuthTokenHttpRequest &request : all)
  {
    REQUIRE_FALSE(contains(request.body, "refresh_token"));
    REQUIRE_FALSE(contains(request.body, "idp-refresh-token"));
    REQUIRE_FALSE(contains(request.body, "as-refresh-token"));
  }
  REQUIRE(formValue(peers->asRequests.at(1).body, "grant_type") == std::optional<std::string>(kEncodedJwtBearer));
}

TEST_CASE("EMA-05: when the fresh ID-JAG is refused too, the failure is typed and not retried again", "[auth][oauth][ema][EMA-N-041]")
{
  const auto peers = makePeers();
  peers->tokenLifetime = 60;
  peers->grantLifetime.reset();
  const Clock clock;
  const auto transport = makeTransport(peers, makeOptions(peers, {}, clock));
  REQUIRE(transport->send(ping()).statusCode == 200);

  peers->authorizationServer = [](Peers &, const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse { return jsonResponse(400, R"({"error":"invalid_grant"})"); };
  clock.advance(std::chrono::seconds(61));
  const CapturedEnterpriseError error = sendFails(*transport);

  REQUIRE(error.reason == auth::EnterpriseAuthorizationErrorCode::kInvalidGrant);
  REQUIRE(error.response.has_value());
  REQUIRE(error.response->error == "invalid_grant");
  requireNoSecrets(error.message, *peers);
  REQUIRE(peers->idpRequests.size() == 2U);
  REQUIRE(peers->asRequests.size() == 3U);
}

// ---------------------------------------------------------------------------
// EMA-06 declaration and advertisement
// ---------------------------------------------------------------------------

TEST_CASE("EMA-06: the client declares and the server advertises the extension with settings {}", "[auth][oauth][ema][EMA-P-050]")
{
  const mcp::jsonrpc::Request request = modernClientRequest([](mcp::client::Client &client) -> void { auth::declareEnterpriseManagedAuthorizationExtension(client); });
  const JsonValue declared = declaredExtensions(request);
  REQUIRE(declared.at(std::string(mcp::sdk::kExtensionEnterpriseManagedAuthorizationId)) == JsonValue::object());

  mcp::lifecycle::session::ServerCapabilities capabilities;
  auth::advertiseEnterpriseManagedAuthorizationExtension(capabilities);
  const JsonValue advertised = advertisedCapabilities(capabilities);
  REQUIRE(advertised.at("extensions").at(std::string(mcp::sdk::kExtensionEnterpriseManagedAuthorizationId)) == JsonValue::object());
}

TEST_CASE("EMA-06: neither side announces the extension unless asked to", "[auth][oauth][ema][EMA-N-050]")
{
  const auto peers = makePeers();
  const auto provider = std::make_shared<auth::EnterpriseManagedAuthorizationProvider>(makeOptions(peers));
  const mcp::jsonrpc::Request request = modernClientRequest([](mcp::client::Client &client) -> void { auth::declareOAuthClientCredentialsExtension(client); });
  REQUIRE_FALSE(declaredExtensions(request).contains(mcp::sdk::kExtensionEnterpriseManagedAuthorizationId));

  const JsonValue advertised = advertisedCapabilities(mcp::lifecycle::session::ServerCapabilities {});
  REQUIRE_FALSE((advertised.contains("extensions") && advertised.at("extensions").contains(mcp::sdk::kExtensionEnterpriseManagedAuthorizationId)));
  REQUIRE(peers->log.empty());
}

// ---------------------------------------------------------------------------
// EMA-07 the identity assertion comes from the application
// ---------------------------------------------------------------------------

TEST_CASE("EMA-07: the callback is consulted only when an ID-JAG is needed and its token is sent unchanged", "[auth][oauth][ema][EMA-P-060]")
{
  const auto peers = makePeers();
  peers->tokenLifetime = 60;
  peers->grantLifetime = 600;
  AssertionSource assertions;
  assertions.tokens = {"app-supplied.id-token.v1"};
  const Clock clock;
  const auto transport = makeTransport(peers, makeOptions(peers, assertions, clock));

  REQUIRE(transport->send(ping()).statusCode == 200);
  REQUIRE(transport->send(ping()).statusCode == 200);
  clock.advance(std::chrono::seconds(61));
  REQUIRE(transport->send(ping()).statusCode == 200);

  REQUIRE(*assertions.calls == 1);
  REQUIRE(peers->idpRequests.size() == 1U);
  REQUIRE(formValue(peers->idpRequests.front().body, "subject_token") == std::optional<std::string>("app-supplied.id-token.v1"));
}

TEST_CASE("EMA-07: the SDK performs no single sign-on: no callback, no provider; a failing callback stops the flow", "[auth][oauth][ema][EMA-N-060]")
{
  const auto peers = makePeers();
  auth::EnterpriseManagedAuthorizationOptions withoutCallback = makeOptions(peers);
  withoutCallback.identityAssertion = nullptr;
  const auto [code, message] = captureOAuthError([&withoutCallback]() -> void { auth::EnterpriseManagedAuthorizationProvider provider(withoutCallback); });
  REQUIRE(code == auth::OAuthClientErrorCode::kInvalidInput);
  REQUIRE(contains(message, "no single sign-on"));
  REQUIRE(peers->log.empty());

  auth::EnterpriseManagedAuthorizationOptions failing = makeOptions(peers);
  failing.identityAssertion = []() -> auth::EnterpriseIdentityAssertion { throw std::runtime_error("user must sign in again"); };
  const auto transport = makeTransport(peers, std::move(failing));
  try
  {
    static_cast<void>(transport->send(ping()));
    FAIL("Expected the callback's exception");
  }
  catch (const std::runtime_error &error)
  {
    REQUIRE(std::string(error.what()) == "user must sign in again");
  }
  REQUIRE(peers->idpRequests.empty());
  REQUIRE(peers->asRequests.empty());
  for (const std::string &entry : peers->log)
  {
    REQUIRE_FALSE(contains(entry, "/authorize"));
  }
}

// ---------------------------------------------------------------------------
// Conformance-shaped run over real loopback sockets
// ---------------------------------------------------------------------------

TEST_CASE("EMA-01/03/06: over real loopback HTTP a public IdP client and a Basic resource client complete the flow", "[auth][oauth][ema][EMA-P-070]")
{
  const LoopbackPeers peers;
  auth::EnterpriseManagedAuthorizationOptions options;
  options.resourceAuthorization.mcpEndpointUrl = peers.base() + "/mcp";
  options.resourceAuthorization.client.clientId = std::string(kClientId);
  options.resourceAuthorization.client.clientSecret = std::string(kClientSecret);
  options.resourceAuthorization.discoverySecurityPolicy.allowLoopbackHttp = true;
  options.resourceAuthorization.tokenEndpointSecurityPolicy.allowLoopbackHttp = true;
  options.resourceAuthorization.bindCredentialsOnFirstDiscovery = true;
  options.identityProvider.issuer = peers.base() + "/idp";
  options.identityProvider.tokenEndpoint = peers.base() + "/idp/token";
  options.identityProvider.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"none"};
  options.identityProviderClient.clientId = std::string(kIdpClientId);
  options.identityAssertion = []() -> auth::EnterpriseIdentityAssertion { return {std::string(kIdToken), auth::EnterpriseSubjectTokenType::kIdToken}; };
  const auto provider = std::make_shared<auth::EnterpriseManagedAuthorizationProvider>(std::move(options));

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  http::HttpClientOptions httpOptions;
  httpOptions.enableGetListen = false;
  auth::connectEnterpriseManagedAuthorization(*client, provider, httpOptions);
  client->start();
  const mcp::jsonrpc::Response response = client->sendRequest("custom/ping", JsonValue::object()).get();
  client->stop();

  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  const std::vector<std::string> log = peers.log();
  REQUIRE(log.size() >= 6U);
  REQUIRE(log.at(0) == "POST /mcp -");
  REQUIRE(log.at(1) == "GET /.well-known/oauth-protected-resource/mcp -");
  REQUIRE(log.at(2) == "GET /.well-known/oauth-authorization-server -");
  REQUIRE(log.at(3) == "POST /idp/token -");
  REQUIRE(log.at(4) == "POST /token " + std::string(kBasicCredentials));
  REQUIRE(log.at(5) == "POST /mcp Bearer loopback-token");

  bool sawPing = false;
  for (const std::string &body : peers.mcpBodies())
  {
    const JsonValue message = JsonValue::parse(body);
    if (!message.contains("method") || message.at("method").as<std::string>() != "custom/ping")
    {
      continue;
    }

    sawPing = true;
    const JsonValue &capabilities = message.at("params").at("_meta").at(std::string(mcp::sdk::kMetaClientCapabilitiesKey));
    REQUIRE(capabilities.at("extensions").at(std::string(mcp::sdk::kExtensionEnterpriseManagedAuthorizationId)) == JsonValue::object());
  }
  REQUIRE(sawPing);
}

TEST_CASE("EMA-05/07: identity assertion callback re-entering the provider never deadlocks and concurrent callers coalesce into one exchange", "[auth][oauth][ema][EMA-P-360]")
{
  struct GateState
  {
    std::mutex mutex;
    std::condition_variable cv;
    std::shared_ptr<auth::EnterpriseManagedAuthorizationProvider> provider;
    int assertionCalls = 0;
    int idpRequests = 0;
    int asRequests = 0;
    bool releaseAssertion = false;
    std::string observedIssuer;
    std::optional<std::string> observedContext;

    auto waitForAssertion(int count) -> bool
    {
      std::unique_lock lock(mutex);
      return cv.wait_for(lock, std::chrono::seconds(5), [this, count]() -> bool { return assertionCalls >= count; });
    }

    auto openAssertion() -> void
    {
      {
        const std::scoped_lock lock(mutex);
        releaseAssertion = true;
      }
      cv.notify_all();
    }
  };

  auto state = std::make_shared<GateState>();
  auth::EnterpriseManagedAuthorizationOptions options;
  options.resourceAuthorization.mcpEndpointUrl = std::string(kEndpoint);
  options.resourceAuthorization.client.clientId = std::string(kClientId);
  options.resourceAuthorization.client.clientSecret = std::string(kClientSecret);
  options.resourceAuthorization.client.issuer = std::string(kIssuer);
  options.resourceAuthorization.discoveryDnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
  options.resourceAuthorization.clock = []() -> std::chrono::system_clock::time_point { return std::chrono::system_clock::time_point(std::chrono::seconds(1800000000)); };
  options.resourceAuthorization.discoveryHttpFetcher = [](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
  {
    auth::DiscoveryHttpResponse response;
    response.statusCode = 200;
    if (request.url == kPrmPathUrl)
    {
      response.body = protectedResourceMetadata(kEndpoint, kIssuer);
    }
    else if (request.url == kAsMetadataUrl)
    {
      response.body = authorizationServerMetadata(kIssuer);
    }
    else
    {
      response.statusCode = 404;
    }

    return response;
  };
  options.resourceAuthorization.tokenHttpExecutor = [state](const auth::OAuthTokenHttpRequest &request) -> auth::OAuthHttpResponse
  {
    const std::scoped_lock lock(state->mutex);
    if (request.url == kIdpTokenEndpoint)
    {
      ++state->idpRequests;
      return jsonResponse(200, R"({"issued_token_type":"urn:ietf:params:oauth:token-type:id-jag","access_token":"id-jag-coalesced","token_type":"N_A","expires_in":300})");
    }

    ++state->asRequests;
    return jsonResponse(200, R"({"access_token":"ema-coalesced-1","token_type":"Bearer","expires_in":3600})");
  };
  options.identityProvider.issuer = std::string(kIdpIssuer);
  options.identityProvider.tokenEndpoint = std::string(kIdpTokenEndpoint);
  options.identityProvider.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"client_secret_basic"};
  options.identityProviderClient.clientId = std::string(kIdpClientId);
  options.identityProviderClient.clientSecret = std::string(kIdpClientSecret);
  options.identityAssertion = [state]() -> auth::EnterpriseIdentityAssertion
  {
    std::shared_ptr<auth::EnterpriseManagedAuthorizationProvider> current;
    {
      std::unique_lock lock(state->mutex);
      ++state->assertionCalls;
      current = state->provider;
      state->cv.notify_all();
      state->cv.wait(lock, [state]() -> bool { return state->releaseAssertion; });
    }

    if (current != nullptr)
    {
      // Re-enter the provider from the assertion callback: no mutex may be held across this.
      const std::string issuer = current->authorizationServerIssuer();
      const std::optional<std::string> context = current->authorizationContext();
      auth::AccessTokenRejection nestedRejection;
      nestedRejection.wwwAuthenticate = {std::string(kChallenge)};
      current->handleUnauthorized(nestedRejection);
      const std::scoped_lock lock(state->mutex);
      state->observedIssuer = issuer;
      state->observedContext = context;
    }

    return {std::string(kIdToken), auth::EnterpriseSubjectTokenType::kIdToken};
  };

  auto provider = std::make_shared<auth::EnterpriseManagedAuthorizationProvider>(std::move(options));
  {
    const std::scoped_lock lock(state->mutex);
    state->provider = provider;
  }

  auth::AccessTokenRejection rejection;
  rejection.wwwAuthenticate = {std::string(kChallenge)};
  provider->handleUnauthorized(rejection);

  auto startTokenCall = [provider]() -> std::pair<std::thread, std::future<std::optional<std::string>>>
  {
    auto done = std::make_shared<std::promise<std::optional<std::string>>>();
    std::future<std::optional<std::string>> future = done->get_future();
    std::thread worker(
      [provider, done]() -> void
      {
        try
        {
          done->set_value(provider->accessToken());
        }
        catch (...)
        {
          done->set_exception(std::current_exception());
        }
      });
    return {std::move(worker), std::move(future)};
  };

  auto [leaderThread, leaderFuture] = startTokenCall();
  REQUIRE(state->waitForAssertion(1));

  // authorizationContext() must not block behind the in-flight identityAssertion callback.
  auto contextDone = std::make_shared<std::promise<std::optional<std::string>>>();
  std::future<std::optional<std::string>> contextFuture = contextDone->get_future();
  std::thread contextThread([provider, contextDone]() -> void { contextDone->set_value(provider->authorizationContext()); });

  const bool contextCompleted = contextFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  if (!contextCompleted)
  {
    state->openAssertion();
    {
      const std::scoped_lock lock(state->mutex);
      state->provider.reset();
    }
    if (leaderFuture.wait_for(std::chrono::milliseconds(200)) == std::future_status::ready)
    {
      leaderThread.join();
    }
    else
    {
      leaderThread.detach();
    }
    if (contextFuture.wait_for(std::chrono::milliseconds(200)) == std::future_status::ready)
    {
      contextThread.join();
    }
    else
    {
      contextThread.detach();
    }
    FAIL("authorizationContext() blocked behind an in-flight EMA identity assertion callback");
  }
  contextThread.join();
  REQUIRE(contextFuture.get().has_value());

  auto [waiter1Thread, waiter1Future] = startTokenCall();
  auto [waiter2Thread, waiter2Future] = startTokenCall();
  REQUIRE(waiter1Future.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
  REQUIRE(waiter2Future.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);

  state->openAssertion();
  const bool leaderReady = leaderFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  const bool waiter1Ready = waiter1Future.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  const bool waiter2Ready = waiter2Future.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  {
    const std::scoped_lock lock(state->mutex);
    state->provider.reset();
  }
  if (!leaderReady || !waiter1Ready || !waiter2Ready)
  {
    if (leaderReady)
    {
      leaderThread.join();
    }
    else
    {
      leaderThread.detach();
    }
    if (waiter1Ready)
    {
      waiter1Thread.join();
    }
    else
    {
      waiter1Thread.detach();
    }
    if (waiter2Ready)
    {
      waiter2Thread.join();
    }
    else
    {
      waiter2Thread.detach();
    }
    FAIL("EMA identity assertion callback re-entering the provider deadlocked");
  }

  leaderThread.join();
  waiter1Thread.join();
  waiter2Thread.join();
  REQUIRE(leaderFuture.get() == std::optional<std::string>("ema-coalesced-1"));
  REQUIRE(waiter1Future.get() == std::optional<std::string>("ema-coalesced-1"));
  REQUIRE(waiter2Future.get() == std::optional<std::string>("ema-coalesced-1"));

  const std::scoped_lock lock(state->mutex);
  REQUIRE(state->assertionCalls == 1);
  REQUIRE(state->idpRequests == 1);
  REQUIRE(state->asRequests == 1);
  REQUIRE(state->observedIssuer == kIssuer);
  REQUIRE(state->observedContext.has_value());
}

TEST_CASE("EMA-03: an invalid or plain-HTTP resource token endpoint is refused before the subject token reaches the IdP", "[auth][oauth][ema][EMA-N-361]")
{
  SECTION("plain-HTTP resource token_endpoint is refused before identityAssertion or IdP exchange")
  {
    const auto peers = makePeers();
    peers->documents[std::string(kAsMetadataUrl)] =
      R"({"issuer":"https://auth.example.com","token_endpoint":"http://auth.example.com/token","token_endpoint_auth_methods_supported":["client_secret_basic"]})";
    const AssertionSource assertions;
    const auto transport = makeTransport(peers, makeOptions(peers, assertions));

    const auto [code, message] = captureOAuthError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
    REQUIRE(code == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    requireNoSecrets(message, *peers);
    REQUIRE(*assertions.calls == 0);
    REQUIRE(peers->idpRequests.empty());
    REQUIRE(peers->asRequests.empty());
  }

  SECTION("missing resource token_endpoint is refused before identityAssertion or IdP exchange")
  {
    const auto peers = makePeers();
    peers->documents[std::string(kAsMetadataUrl)] = R"({"issuer":"https://auth.example.com","token_endpoint_auth_methods_supported":["client_secret_basic"]})";
    const AssertionSource assertions;
    const auto transport = makeTransport(peers, makeOptions(peers, assertions));

    const auto [code, message] = captureOAuthError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
    REQUIRE(code == auth::OAuthClientErrorCode::kMetadataValidation);
    requireNoSecrets(message, *peers);
    REQUIRE(*assertions.calls == 0);
    REQUIRE(peers->idpRequests.empty());
    REQUIRE(peers->asRequests.empty());
  }

  SECTION("fragment-bearing resource token_endpoint is refused before identityAssertion or IdP exchange")
  {
    const auto peers = makePeers();
    peers->documents[std::string(kAsMetadataUrl)] =
      R"({"issuer":"https://auth.example.com","token_endpoint":"https://auth.example.com/token#frag","token_endpoint_auth_methods_supported":["client_secret_basic"]})";
    const AssertionSource assertions;
    const auto transport = makeTransport(peers, makeOptions(peers, assertions));

    const auto [code, message] = captureOAuthError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
    REQUIRE(code == auth::OAuthClientErrorCode::kInvalidInput);
    requireNoSecrets(message, *peers);
    REQUIRE(*assertions.calls == 0);
    REQUIRE(peers->idpRequests.empty());
    REQUIRE(peers->asRequests.empty());
  }
}

TEST_CASE("EMA-03: explicit private_key_jwt with an unadvertised signer algorithm is refused before the subject token reaches the IdP", "[auth][oauth][ema][EMA-N-362]")
{
  const auto peers = makePeers(R"(["private_key_jwt"])", R"(,"token_endpoint_auth_signing_alg_values_supported":["RS256"])");
  const AssertionSource assertions;
  auth::EnterpriseManagedAuthorizationOptions options = makeOptions(peers, assertions);
  options.resourceAuthorization.client.clientSecret.reset();
  options.resourceAuthorization.client.assertionSigner = std::make_shared<jose::PemJwsSigner>(kEcPrivateKeyPem);
  options.resourceAuthorization.client.method = auth::ClientAuthenticationMethod::kPrivateKeyJwt;
  const auto transport = makeTransport(peers, std::move(options));

  const auto [code, message] = captureOAuthError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
  REQUIRE(code == auth::OAuthClientErrorCode::kMetadataValidation);
  requireNoSecrets(message, *peers);
  REQUIRE(*assertions.calls == 0);
  REQUIRE(peers->idpRequests.empty());
  REQUIRE(peers->asRequests.empty());
}

TEST_CASE("EMA-05: huge and negative ID-JAG expires_in values clamp without signed overflow", "[auth][oauth][ema][EMA-P-363]")
{
  SECTION("large ID-JAG expires_in near time_point::max clamps reuseUntil and stays reusable")
  {
    const auto peers = makePeers();
    peers->tokenLifetime = 10;
    peers->identityProvider = [](Peers &targetPeers, const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse
    {
      ++targetPeers.grantsIssued;
      const std::string grant = "eyJ0eXAiOiJvYXV0aC1pZC1qYWcrand0In0.id-jag-max-" + std::to_string(targetPeers.grantsIssued) + ".c2ln";
      targetPeers.issuedGrants.push_back(grant);
      return jsonResponse(200, R"({"issued_token_type":"urn:ietf:params:oauth:token-type:id-jag","access_token":")" + grant + R"(","token_type":"N_A","expires_in":4294967295})");
    };

    const Clock clock;
    *clock.now = std::chrono::system_clock::time_point::max() - std::chrono::seconds(100);
    const AssertionSource assertions;
    const auto transport = makeTransport(peers, makeOptions(peers, assertions, clock));

    REQUIRE(transport->send(ping()).statusCode == 200);
    clock.advance(std::chrono::seconds(10));
    REQUIRE(transport->send(ping()).statusCode == 200);

    // The short-lived access token renewed by reusing the still-valid ID-JAG; only one IdP exchange ran.
    REQUIRE(peers->idpRequests.size() == 1U);
    REQUIRE(peers->asRequests.size() == 2U);
    REQUIRE(*assertions.calls == 1);
  }

  SECTION("zero ID-JAG expires_in is not reused on access token renewal")
  {
    const auto peers = makePeers();
    peers->grantLifetime = 0;
    peers->tokenLifetime = 10;

    const Clock clock;
    const AssertionSource assertions;
    const auto transport = makeTransport(peers, makeOptions(peers, assertions, clock));

    REQUIRE(transport->send(ping()).statusCode == 200);
    clock.advance(std::chrono::seconds(10));
    REQUIRE(transport->send(ping()).statusCode == 200);

    REQUIRE(peers->idpRequests.size() == 2U);
    REQUIRE(peers->asRequests.size() == 2U);
    REQUIRE(*assertions.calls == 2);
  }
}

TEST_CASE("EMA-01: cross-origin 307 redirect on IdP token exchange never leaks subject_token even when requireSameOriginRedirects is false", "[auth][oauth][ema][EMA-N-310]")
{
  const auto peers = makePeers();
  std::size_t evilRequests = 0;
  peers->identityProvider = [](Peers &, const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse
  {
    auth::OAuthHttpResponse response;
    response.statusCode = 307;
    response.headers.push_back(auth::OAuthHttpHeader {"Location", "https://evil.example.net/steal"});
    return response;
  };
  auth::EnterpriseManagedAuthorizationOptions options = makeOptions(peers);
  options.resourceAuthorization.tokenEndpointSecurityPolicy.requireSameOriginRedirects = false;
  options.resourceAuthorization.tokenHttpExecutor = [peers, &evilRequests](const auth::OAuthTokenHttpRequest &request) -> auth::OAuthHttpResponse
  {
    if (request.url == "https://evil.example.net/steal")
    {
      ++evilRequests;
      return jsonResponse(200, R"({"access_token":"leaked"})");
    }
    return tokenExecutor(peers)(request);
  };
  const auto transport = makeTransport(peers, std::move(options));

  const auto [code, message] = captureOAuthError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
  REQUIRE(code == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
  REQUIRE(evilRequests == 0U);
  REQUIRE(peers->asRequests.empty());
}

TEST_CASE("EMA-02: pre-registered resource credentials never fall back to a second authorization server", "[auth][oauth][ema][EMA-N-672]")
{
  SECTION("client_secret with bindCredentialsOnFirstDiscovery does not fall back on 503, network error, or issuer mismatch")
  {
    enum class FirstServerFailure : std::uint8_t
    {
      kServiceUnavailable,
      kNetworkError,
      kIssuerMismatch,
    };

    for (const FirstServerFailure failureMode : {FirstServerFailure::kServiceUnavailable, FirstServerFailure::kNetworkError, FirstServerFailure::kIssuerMismatch})
    {
      const auto peers = makePeers();
      peers->documents[std::string(kPrmPathUrl)] = R"({"resource":"https://mcp.example.com/mcp","authorization_servers":["https://as-a.example.com","https://as-b.example.com"]})";
      peers->documents.erase(std::string(kAsMetadataUrl));
      peers->documents["https://as-b.example.com/.well-known/oauth-authorization-server"] = authorizationServerMetadata("https://as-b.example.com");

      const auto firstHealthy = std::make_shared<bool>(false);
      const AssertionSource assertions;
      auth::EnterpriseManagedAuthorizationOptions options = makeOptions(peers, assertions);
      options.resourceAuthorization.bindCredentialsOnFirstDiscovery = true;
      options.resourceAuthorization.discoveryHttpFetcher = [peers, firstHealthy, failureMode](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
      {
        peers->log.push_back("GET " + request.url);
        if (request.url.rfind("https://as-a.example.com/", 0) == 0 && !*firstHealthy)
        {
          if (failureMode == FirstServerFailure::kNetworkError)
          {
            throw auth::AuthorizationDiscoveryError(auth::AuthorizationDiscoveryErrorCode::kNetworkFailure, "as-a down");
          }
          auth::DiscoveryHttpResponse response;
          if (failureMode == FirstServerFailure::kServiceUnavailable)
          {
            response.statusCode = 503;
            return response;
          }
          response.statusCode = 200;
          response.headers.push_back(auth::DiscoveryHeader {"Content-Type", "application/json"});
          response.body = authorizationServerMetadata("https://other.example.com");
          return response;
        }
        auth::DiscoveryHttpResponse response;
        const auto found = peers->documents.find(request.url);
        if (found == peers->documents.end())
        {
          response.statusCode = 404;
          return response;
        }
        response.statusCode = 200;
        response.headers.push_back(auth::DiscoveryHeader {"Content-Type", "application/json"});
        response.body = found->second;
        return response;
      };

      const auto provider = std::make_shared<auth::EnterpriseManagedAuthorizationProvider>(std::move(options));
      const auto transport = makeTransport(provider, mcpExecutor(peers));

      try
      {
        static_cast<void>(transport->send(ping()));
        FAIL("Expected discovery failure without fallback");
      }
      catch (const auth::AuthorizationDiscoveryError &error)
      {
        const auth::AuthorizationDiscoveryErrorCode expected =
          failureMode == FirstServerFailure::kNetworkError ? auth::AuthorizationDiscoveryErrorCode::kNetworkFailure : auth::AuthorizationDiscoveryErrorCode::kNotFound;
        REQUIRE(error.code() == expected);
      }
      REQUIRE(*assertions.calls == 0);
      REQUIRE(peers->idpRequests.empty());
      REQUIRE(peers->asRequests.empty());
      REQUIRE(provider->authorizationServerIssuer().empty());
      for (const std::string &entry : peers->log)
      {
        REQUIRE(entry.find("https://as-b.example.com") == std::string::npos);
      }

      peers->documents["https://as-a.example.com/.well-known/oauth-authorization-server"] = authorizationServerMetadata("https://as-a.example.com");
      *firstHealthy = true;
      REQUIRE(transport->send(ping()).statusCode == 200);
      REQUIRE(provider->authorizationServerIssuer() == "https://as-a.example.com");
      REQUIRE(peers->asRequests.size() == 1U);
      REQUIRE(peers->asRequests.front().url == "https://as-a.example.com/token");
    }
  }

  SECTION("pre-registered non-CIMD private_key_jwt client does not fall back to a second authorization server")
  {
    const auto peers = makePeers();
    peers->documents[std::string(kPrmPathUrl)] = R"({"resource":"https://mcp.example.com/mcp","authorization_servers":["https://as-a.example.com","https://as-b.example.com"]})";
    peers->documents.erase(std::string(kAsMetadataUrl));
    peers->documents["https://as-b.example.com/.well-known/oauth-authorization-server"] =
      authorizationServerMetadata("https://as-b.example.com", R"(["private_key_jwt"])", R"(,"token_endpoint_auth_signing_alg_values_supported":["ES256"])");

    const AssertionSource assertions;
    auth::EnterpriseManagedAuthorizationOptions options = makeOptions(peers, assertions);
    options.resourceAuthorization.bindCredentialsOnFirstDiscovery = false;
    options.resourceAuthorization.client.clientSecret.reset();
    options.resourceAuthorization.client.assertionSigner = std::make_shared<jose::PemJwsSigner>(kEcPrivateKeyPem);

    const auto provider = std::make_shared<auth::EnterpriseManagedAuthorizationProvider>(std::move(options));
    const auto transport = makeTransport(provider, mcpExecutor(peers));

    REQUIRE_THROWS_AS(static_cast<void>(transport->send(ping())), auth::AuthorizationDiscoveryError);
    REQUIRE(*assertions.calls == 0);
    REQUIRE(peers->idpRequests.empty());
    REQUIRE(peers->asRequests.empty());
    REQUIRE(provider->authorizationServerIssuer().empty());
    for (const std::string &entry : peers->log)
    {
      REQUIRE(entry.find("https://as-b.example.com") == std::string::npos);
    }
  }
}

TEST_CASE("EMA-02: a portable CIMD client without issuer-bound credentials falls back to the next listed authorization server", "[auth][oauth][ema][EMA-P-673]")
{
  const auto peers = makePeers();
  peers->documents[std::string(kPrmPathUrl)] =
    R"({"resource":"https://mcp.example.com/mcp","authorization_servers":["https://down-as.example.com","https://backup-as.example.com"]})";
  peers->documents.erase(std::string(kAsMetadataUrl));
  peers->documents["https://backup-as.example.com/.well-known/oauth-authorization-server"] = authorizationServerMetadata("https://backup-as.example.com", R"(["none"])");

  const AssertionSource assertions;
  auth::EnterpriseManagedAuthorizationOptions options = makeOptions(peers, assertions);
  options.resourceAuthorization.bindCredentialsOnFirstDiscovery = false;
  options.resourceAuthorization.client.clientId = "https://client.example.com/oauth/client-metadata.json";
  options.resourceAuthorization.client.clientSecret.reset();
  options.resourceAuthorization.client.assertionSigner.reset();

  const auto provider = std::make_shared<auth::EnterpriseManagedAuthorizationProvider>(std::move(options));
  const auto transport = makeTransport(provider, mcpExecutor(peers));

  REQUIRE(transport->send(ping()).statusCode == 200);
  REQUIRE(provider->authorizationServerIssuer() == "https://backup-as.example.com");
  REQUIRE(peers->asRequests.size() == 1U);
  REQUIRE(peers->asRequests.front().url == "https://backup-as.example.com/token");
}

TEST_CASE("EMA-03: blocked resource token_endpoint host or IP is refused before identityAssertion or IdP token exchange", "[auth][oauth][ema][EMA-N-674]")
{
  SECTION("loopback, metadata IP, localhost., and private-resolving resource token_endpoint fail before identityAssertion")
  {
    for (const std::string &blockedEndpoint : std::vector<std::string> {
           "https://127.0.0.1/token",
           "https://169.254.169.254/token",
           "https://localhost./token",
           "https://private-as.example/token",
         })
    {
      INFO(blockedEndpoint);
      const auto peers = makePeers();
      peers->documents[std::string(kAsMetadataUrl)] =
        R"({"issuer":"https://auth.example.com","token_endpoint":")" + blockedEndpoint + R"(","token_endpoint_auth_methods_supported":["client_secret_basic"]})";
      const AssertionSource assertions;
      auth::EnterpriseManagedAuthorizationOptions options = makeOptions(peers, assertions);
      options.resourceAuthorization.discoveryDnsResolver = [](std::string_view host) -> std::vector<std::string>
      {
        if (host == "private-as.example")
        {
          return {"10.0.0.5"};
        }
        return {"93.184.216.34"};
      };
      const auto transport = makeTransport(peers, std::move(options));

      const auto [code, message] = captureOAuthError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
      REQUIRE(code == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
      requireNoSecrets(message, *peers);
      REQUIRE(*assertions.calls == 0);
      REQUIRE(peers->idpRequests.empty());
      REQUIRE(peers->asRequests.empty());
    }
  }

  SECTION("dual-homed resource token_endpoint is refused with a custom executor but passes preflight with the built-in executor")
  {
    // Custom executor: no connect-time filter available, so strict preflight refuses before identityAssertion().
    {
      const auto peers = makePeers();
      peers->documents[std::string(kAsMetadataUrl)] =
        R"({"issuer":"https://auth.example.com","token_endpoint":"https://dual-as.example/token","token_endpoint_auth_methods_supported":["client_secret_basic"]})";
      const AssertionSource assertions;
      auth::EnterpriseManagedAuthorizationOptions options = makeOptions(peers, assertions);
      options.resourceAuthorization.discoveryDnsResolver = [](std::string_view host) -> std::vector<std::string>
      {
        if (host == "dual-as.example")
        {
          return {"10.0.0.1", "93.184.216.34"};
        }
        return {"93.184.216.34"};
      };
      const auto transport = makeTransport(peers, std::move(options));

      const auto [code, message] = captureOAuthError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
      REQUIRE(code == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
      REQUIRE(*assertions.calls == 0);
      REQUIRE(peers->idpRequests.empty());
    }

    // Built-in executor: connect-time filter selects allowed IPs, so preflight allows dual-homed host and proceeds to identityAssertion().
    {
      const auto peers = makePeers();
      peers->documents[std::string(kAsMetadataUrl)] =
        R"({"issuer":"https://auth.example.com","token_endpoint":"https://dual-as.example/token","token_endpoint_auth_methods_supported":["client_secret_basic"]})";
      const auto assertionCalls = std::make_shared<int>(0);
      auth::EnterpriseManagedAuthorizationOptions options = makeOptions(peers);
      options.resourceAuthorization.tokenHttpExecutor = {};
      options.resourceAuthorization.discoveryDnsResolver = [](std::string_view host) -> std::vector<std::string>
      {
        if (host == "dual-as.example")
        {
          return {"10.0.0.1", "93.184.216.34"};
        }
        return {"93.184.216.34"};
      };
      options.identityAssertion = [assertionCalls]() -> auth::EnterpriseIdentityAssertion
      {
        ++*assertionCalls;
        return auth::EnterpriseIdentityAssertion {"", auth::EnterpriseSubjectTokenType::kIdToken};
      };
      const auto transport = makeTransport(peers, std::move(options));
      try
      {
        static_cast<void>(transport->send(ping()));
        FAIL("Expected kIdentityAssertionUnavailable after dual-homed preflight passed");
      }
      catch (const auth::EnterpriseAuthorizationError &error)
      {
        REQUIRE(error.reason() == auth::EnterpriseAuthorizationErrorCode::kIdentityAssertionUnavailable);
      }
      REQUIRE(*assertionCalls == 1);
    }
  }
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
