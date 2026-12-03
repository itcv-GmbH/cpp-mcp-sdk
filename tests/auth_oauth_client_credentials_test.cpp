// OCC: the OAuth Client Credentials extension (plan section 6.6, rows OCC-01 to OCC-05).
// The client-credentials provider runs against scripted HTTP peers (every request byte is
// recorded), against the SDK's own HTTP resource server with a test verifier, and once over
// real loopback sockets with the default executors and the loopback-HTTP opt-in.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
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

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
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
constexpr std::string_view kPrmRootUrl = "https://mcp.example.com/.well-known/oauth-protected-resource";
constexpr std::string_view kIssuer = "https://auth.example.com";
constexpr std::string_view kAsMetadataUrl = "https://auth.example.com/.well-known/oauth-authorization-server";
constexpr std::string_view kOidcMetadataUrl = "https://auth.example.com/.well-known/openid-configuration";
constexpr std::string_view kTokenEndpoint = "https://auth.example.com/token";
constexpr std::string_view kClientId = "occ-client";
constexpr std::string_view kClientSecret = "occ-secret-7Fjfp0ZBr1KtDRbn";
// base64("occ-client:occ-secret-7Fjfp0ZBr1KtDRbn")
constexpr std::string_view kBasicCredentials = "Basic b2NjLWNsaWVudDpvY2Mtc2VjcmV0LTdGamZwMFpCcjFLdERSYm4=";
constexpr std::string_view kEncodedAssertionType = "urn%3Aietf%3Aparams%3Aoauth%3Aclient-assertion-type%3Ajwt-bearer";
constexpr std::string_view kChallenge = R"(Bearer resource_metadata="https://mcp.example.com/.well-known/oauth-protected-resource/mcp")";
constexpr std::string_view kFormContentType = "application/x-www-form-urlencoded";
const std::chrono::system_clock::time_point kNow {std::chrono::seconds(1800000000)};

// RFC 7515 A.3 P-256 key (PKCS#8).
constexpr std::string_view kEcPrivateKeyPem = R"(-----BEGIN PRIVATE KEY-----
MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgjpsQnnGQmL+YBIff
H1136cspYG6+0iY7X1fCE9+E9LKhRANCAAR/zc4ncPbEXUGDy+5v20t7WAczNXvp
7xO6z248e9FURcfxRM0bvZt+hyzf7bnuufSzaV1uqQskrYpGIyiFiOWt
-----END PRIVATE KEY-----
)";

auto protectedResourceMetadata(std::string_view resource, std::string_view issuer, std::string_view extra = "") -> std::string
{
  return std::string(R"({"resource":")") + std::string(resource) + R"(","authorization_servers":[")" + std::string(issuer) + R"("])" + std::string(extra) + "}";
}

/// AS metadata with authorization and registration endpoints, which this flow must ignore.
auto authorizationServerMetadata(std::string_view issuer, std::string_view methods, std::string_view extra = "") -> std::string
{
  const std::string base(issuer);
  return R"({"issuer":")" + base + R"(","token_endpoint":")" + base + R"(/token","authorization_endpoint":")" + base + R"(/authorize","registration_endpoint":")" + base
    + R"(/register","grant_types_supported":["client_credentials"],"token_endpoint_auth_methods_supported":)" + std::string(methods) + std::string(extra) + "}";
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

/// Scripted peers: the MCP endpoint (401 until it sees a token it accepts), the documents
/// the resource server and the authorization server publish, and the token endpoint. Every
/// request is appended to `log` in order: "GET <url>", "POST <url>", "MCP <Authorization>".
struct Peers
{
  std::map<std::string, std::string> documents;
  std::vector<std::string> challenge = {std::string(kChallenge)};
  std::function<auth::OAuthHttpResponse(Peers &, const auth::OAuthTokenHttpRequest &)> tokenEndpoint;
  std::vector<std::string> acceptedTokens;
  std::vector<std::string> log;
  std::vector<auth::OAuthTokenHttpRequest> tokenRequests;
  int issued = 0;
};

auto issueBearerToken(Peers &peers, const auth::OAuthTokenHttpRequest & /*request*/) -> auth::OAuthHttpResponse
{
  ++peers.issued;
  const std::string token = "cc-token-" + std::to_string(peers.issued);
  peers.acceptedTokens.push_back(token);
  return jsonResponse(200, R"({"access_token":")" + token + R"(","token_type":"Bearer","expires_in":3600})");
}

auto makePeers(std::string_view methods = R"(["client_secret_basic"])", std::string_view extra = "") -> std::shared_ptr<Peers>
{
  auto peers = std::make_shared<Peers>();
  peers->documents[std::string(kPrmPathUrl)] = protectedResourceMetadata(kEndpoint, kIssuer);
  peers->documents[std::string(kAsMetadataUrl)] = authorizationServerMetadata(kIssuer, methods, extra);
  peers->tokenEndpoint = issueBearerToken;
  return peers;
}

auto discoveryFetcher(const std::shared_ptr<Peers> &peers) -> auth::DiscoveryHttpFetcher
{
  return [peers](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
  {
    peers->log.push_back("GET " + request.url);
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
}

auto tokenExecutor(const std::shared_ptr<Peers> &peers) -> auth::OAuthHttpRequestExecutor
{
  return [peers](const auth::OAuthTokenHttpRequest &request) -> auth::OAuthHttpResponse
  {
    peers->log.push_back("POST " + request.url);
    peers->tokenRequests.push_back(request);
    return peers->tokenEndpoint(*peers, request);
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

auto publicResolver() -> auth::DiscoveryDnsResolver
{
  return [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
}

auto secretClient() -> auth::OAuthClientAuthentication
{
  auth::OAuthClientAuthentication client;
  client.clientId = std::string(kClientId);
  client.clientSecret = std::string(kClientSecret);
  return client;
}

auto jwtClient(const std::shared_ptr<jose::PemJwsSigner> &signer) -> auth::OAuthClientAuthentication
{
  auth::OAuthClientAuthentication client;
  client.clientId = std::string(kClientId);
  client.assertionSigner = signer;
  return client;
}

auto makeOptions(const std::shared_ptr<Peers> &peers, auth::OAuthClientAuthentication client) -> auth::OAuthResourceAuthorizationOptions
{
  auth::OAuthResourceAuthorizationOptions options;
  options.mcpEndpointUrl = std::string(kEndpoint);
  options.client = std::move(client);
  options.tokenHttpExecutor = tokenExecutor(peers);
  options.discoveryHttpFetcher = discoveryFetcher(peers);
  options.discoveryDnsResolver = publicResolver();
  options.clock = []() -> std::chrono::system_clock::time_point { return kNow; };
  // These scripted peers exercise binding on first discovery; OCC-N-014 covers the default.
  options.bindCredentialsOnFirstDiscovery = true;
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

auto ping() -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Request request;
  request.id = std::int64_t {1};
  request.method = "ping";
  return mcp::jsonrpc::Message {request};
}

/// Runs `operation` and returns the OAuthClientError it throws (code and message).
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

auto captureDiscoveryError(const std::function<void()> &operation) -> std::pair<auth::AuthorizationDiscoveryErrorCode, std::string>
{
  try
  {
    operation();
  }
  catch (const auth::AuthorizationDiscoveryError &error)
  {
    return {error.code(), error.what()};
  }

  FAIL("Expected an AuthorizationDiscoveryError");
  return {};
}

auto countPrefix(const std::vector<std::string> &log, std::string_view prefix) -> std::size_t
{
  std::size_t count = 0;
  for (const std::string &entry : log)
  {
    if (entry.rfind(prefix, 0) == 0)
    {
      ++count;
    }
  }

  return count;
}

/// A loopback TCP port whose connections complete in the kernel backlog and are never read
/// or answered: a peer that accepts and then stalls forever.
class SilentLoopbackPort
{
public:
  SilentLoopbackPort()
    : acceptor_(io_, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0))
  {
  }

  [[nodiscard]] auto base() const -> std::string { return "http://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port()); }

private:
  boost::asio::io_context io_;
  boost::asio::ip::tcp::acceptor acceptor_;
};

/// Runs `operation` on its own thread and waits at most `limit`. Returns the exception the
/// operation ended with (null when it returned), or std::nullopt while it is still running.
auto runWithin(std::function<void()> operation, std::chrono::milliseconds limit) -> std::optional<std::exception_ptr>
{
  auto outcome = std::make_shared<std::promise<std::exception_ptr>>();
  std::future<std::exception_ptr> finished = outcome->get_future();
  std::thread worker(
    [outcome, operation = std::move(operation)]() -> void
    {
      try
      {
        operation();
        outcome->set_value(nullptr);
      }
      catch (...)
      {
        outcome->set_value(std::current_exception());
      }
    });

  if (finished.wait_for(limit) != std::future_status::ready)
  {
    // Still blocked: leave it behind so the failure is reported instead of hanging the run.
    worker.detach();
    return std::nullopt;
  }

  worker.join();
  return finished.get();
}

/// The OAuthClientError code inside `failure`; fails the test for anything else.
auto oauthErrorCode(const std::exception_ptr &failure) -> auth::OAuthClientErrorCode
{
  REQUIRE(failure != nullptr);
  try
  {
    std::rethrow_exception(failure);
  }
  catch (const auth::OAuthClientError &error)
  {
    return error.code();
  }
  catch (const std::exception &error)
  {
    FAIL("Expected an OAuthClientError, got: " << error.what());
  }

  return {};
}

auto discoveryErrorCode(const std::exception_ptr &failure) -> auth::AuthorizationDiscoveryErrorCode
{
  REQUIRE(failure != nullptr);
  try
  {
    std::rethrow_exception(failure);
  }
  catch (const auth::AuthorizationDiscoveryError &error)
  {
    return error.code();
  }
  catch (const std::exception &error)
  {
    FAIL("Expected an AuthorizationDiscoveryError, got: " << error.what());
  }

  return {};
}

// ---------------------------------------------------------------------------
// The SDK's own resource server (OCC-04)
// ---------------------------------------------------------------------------

/// Verifier for tokens minted by the test authorization server: audience and scopes are
/// recorded at issuance; the audience check compares with the server's expected audience.
class IssuedTokenVerifier final : public auth::OAuthTokenVerifier
{
public:
  struct Grant
  {
    std::string audience;
    std::vector<std::string> scopes;
    bool expired = false;
  };

  auto issue(std::string token, Grant grant) -> void
  {
    const std::scoped_lock lock(mutex_);
    grants_[std::move(token)] = std::move(grant);
  }

  auto expire(const std::string &token) -> void
  {
    const std::scoped_lock lock(mutex_);
    grants_.at(token).expired = true;
  }

  [[nodiscard]] auto expectedAudiences() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex_);
    return expectedAudiences_;
  }

  auto verifyToken(const auth::OAuthTokenVerificationRequest &request) const -> auth::OAuthTokenVerificationResult override
  {
    const std::scoped_lock lock(mutex_);
    expectedAudiences_.push_back(request.expectedAudience);
    auth::OAuthTokenVerificationResult result;
    const auto found = grants_.find(request.bearerToken);
    if (found == grants_.end() || found->second.expired)
    {
      return result;
    }

    result.status = auth::OAuthTokenVerificationStatus::kValid;
    result.audienceBound = found->second.audience == request.expectedAudience;
    result.authorizationContext.grantedScopes.values = found->second.scopes;
    result.authorizationContext.taskIsolationKey = std::string(kClientId);
    return result;
  }

private:
  mutable std::mutex mutex_;
  std::map<std::string, Grant> grants_;
  mutable std::vector<std::string> expectedAudiences_;
};

struct ProtectedServer
{
  std::shared_ptr<IssuedTokenVerifier> verifier = std::make_shared<IssuedTokenVerifier>();
  std::shared_ptr<http::StreamableHttpServer> server;
  std::shared_ptr<std::atomic<int>> handled = std::make_shared<std::atomic<int>>(0);
  std::shared_ptr<std::vector<http::ServerResponse>> responses = std::make_shared<std::vector<http::ServerResponse>>();
};

auto makeProtectedServer(std::vector<std::string> requiredScopes) -> ProtectedServer
{
  ProtectedServer protectedServer;
  http::StreamableHttpServerOptions options;
  options.http.endpoint.path = "/mcp";
  auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = protectedServer.verifier;
  authorization.protectedResourceMetadata.resource = std::string(kEndpoint);
  authorization.protectedResourceMetadata.authorizationServers = {std::string(kIssuer)};
  authorization.defaultRequiredScopes.values = std::move(requiredScopes);
  options.http.authorization = std::move(authorization);
  protectedServer.server = std::make_shared<http::StreamableHttpServer>(std::move(options));
  protectedServer.server->setRequestHandler(
    [handled = protectedServer.handled](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> http::StreamableRequestResult
    {
      ++*handled;
      http::StreamableRequestResult result;
      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = JsonValue::object();
      result.response = mcp::jsonrpc::Response {std::move(response)};
      return result;
    });
  return protectedServer;
}

/// Discovery documents of mcp.example.com come from the SDK server itself; everything else
/// from the scripted peers.
auto serverBackedFetcher(const ProtectedServer &protectedServer, const std::shared_ptr<Peers> &peers) -> auth::DiscoveryHttpFetcher
{
  return [server = protectedServer.server, peers](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
  {
    peers->log.push_back("GET " + request.url);
    constexpr std::string_view kOrigin = "https://mcp.example.com";
    auth::DiscoveryHttpResponse response;
    if (request.url.rfind(kOrigin, 0) == 0)
    {
      http::ServerRequest get;
      get.method = http::ServerRequestMethod::kGet;
      get.path = request.url.substr(kOrigin.size());
      const http::ServerResponse served = server->handleRequest(get);
      response.statusCode = served.statusCode;
      response.body = served.body;
      return response;
    }

    const auto found = peers->documents.find(request.url);
    response.statusCode = found == peers->documents.end() ? 404 : 200;
    response.body = found == peers->documents.end() ? std::string() : found->second;
    return response;
  };
}

auto serverExecutor(const ProtectedServer &protectedServer, const std::shared_ptr<Peers> &peers) -> http::StreamableHttpClient::RequestExecutor
{
  return [server = protectedServer.server, responses = protectedServer.responses, peers](const http::ServerRequest &request) -> http::ServerResponse
  {
    peers->log.push_back("MCP " + http::getHeader(request.headers, http::kHeaderAuthorization).value_or("-"));
    http::ServerResponse response = server->handleRequest(request);
    responses->push_back(response);
    return response;
  };
}

/// Token endpoint of the test AS: mints "occ-at-N" for `audience` with `scopes`.
auto mintingTokenEndpoint(const std::shared_ptr<IssuedTokenVerifier> &verifier, std::string audience, std::vector<std::string> scopes)
  -> std::function<auth::OAuthHttpResponse(Peers &, const auth::OAuthTokenHttpRequest &)>
{
  return [verifier, audience = std::move(audience), scopes = std::move(scopes)](Peers &peers, const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse
  {
    ++peers.issued;
    const std::string token = "occ-at-" + std::to_string(peers.issued);
    verifier->issue(token, IssuedTokenVerifier::Grant {audience, scopes, false});
    return jsonResponse(200, R"({"access_token":")" + token + R"(","token_type":"Bearer","expires_in":3600})");
  };
}

auto wwwAuthenticate(const http::ServerResponse &response) -> std::string
{
  return http::getHeader(response.headers, http::kHeaderWwwAuthenticate).value_or("");
}

// ---------------------------------------------------------------------------
// Extension declaration (OCC-03)
// ---------------------------------------------------------------------------

/// In-memory transport answering server/discover and everything else with an empty result;
/// records every outbound request.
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
  const JsonValue capabilities = request.params.value()["_meta"][std::string(mcp::sdk::kMetaClientCapabilitiesKey)];
  return capabilities.contains("extensions") ? capabilities["extensions"] : JsonValue::object();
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
  JsonValue params = JsonValue::object();
  JsonValue meta = JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = JsonValue::object();
  params["_meta"] = std::move(meta);
  mcp::jsonrpc::Request request;
  request.id = std::int64_t {900};
  request.method = "server/discover";
  request.params = std::move(params);
  const mcp::jsonrpc::Response response = server->handleRequest(mcp::jsonrpc::RequestContext {}, request).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  return std::get<mcp::jsonrpc::SuccessResponse>(response).result["capabilities"];
}

// ---------------------------------------------------------------------------
// Real loopback sockets (OCC-02, OCC-03, OCC-05)
// ---------------------------------------------------------------------------

/// One HttpServerRuntime on 127.0.0.1 playing resource server, authorization server and
/// token endpoint like the conformance harness: plain http, issuer http://127.0.0.1:<port>.
/// Authorized MCP requests are answered by a scripted StreamableHttpServer.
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

    if (request.path == "/.well-known/oauth-protected-resource/mcp")
    {
      return json(200, protectedResourceMetadata(base + "/mcp", base));
    }

    if (request.path == "/.well-known/oauth-authorization-server")
    {
      return json(200, authorizationServerMetadata(base, R"(["client_secret_basic"])"));
    }

    if (request.path == "/token")
    {
      if (authorization != std::string(kBasicCredentials) || formValue(request.body, "grant_type") != std::string("client_credentials"))
      {
        return json(401, R"({"error":"invalid_client"})");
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
// OCC-01: the client_credentials grant
// ---------------------------------------------------------------------------

TEST_CASE("OCC-01/02: a 401 challenge leads through discovery to a client_credentials token sent as Bearer", "[auth][oauth][occ][OCC-P-001]")
{
  const auto peers = makePeers();
  const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(peers, secretClient()));
  REQUIRE(provider->authorizationServerIssuer().empty());
  const auto transport = makeTransport(provider, mcpExecutor(peers));

  const http::StreamableHttpSendResult result = transport->send(ping());

  REQUIRE(result.statusCode == 200);
  REQUIRE(result.response.has_value());
  const std::vector<std::string> expected = {
    "MCP -",
    "GET " + std::string(kPrmPathUrl),
    "GET " + std::string(kAsMetadataUrl),
    "POST " + std::string(kTokenEndpoint),
    "MCP Bearer cc-token-1",
  };
  REQUIRE(peers->log == expected);
  REQUIRE(provider->authorizationServerIssuer() == kIssuer);

  // The cached token serves later requests without another token request.
  REQUIRE(transport->send(ping()).statusCode == 200);
  REQUIRE(peers->tokenRequests.size() == 1U);
  REQUIRE(peers->log.back() == "MCP Bearer cc-token-1");
}

TEST_CASE("OCC-01: client_secret_basic sends the exact token request", "[auth][oauth][occ][OCC-P-002]")
{
  const auto peers = makePeers(R"(["client_secret_basic"])");
  auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
  options.scopes = auth::OAuthScopeSet {{"mcp:read"}};
  const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options)), mcpExecutor(peers));

  REQUIRE(transport->send(ping()).statusCode == 200);

  REQUIRE(peers->tokenRequests.size() == 1U);
  const auth::OAuthTokenHttpRequest &request = peers->tokenRequests.front();
  REQUIRE(request.method == "POST");
  REQUIRE(request.url == kTokenEndpoint);
  REQUIRE(headerValue(request.headers, "Content-Type") == std::optional<std::string>(kFormContentType));
  REQUIRE(headerValue(request.headers, "Accept") == std::optional<std::string>("application/json"));
  REQUIRE(headerValue(request.headers, "Authorization") == std::optional<std::string>(kBasicCredentials));
  REQUIRE(request.body == "grant_type=client_credentials&resource=" + std::string(kEncodedResource) + "&scope=mcp%3Aread");
}

TEST_CASE("OCC-01: client_secret_post sends the secret in the body when only that method is advertised", "[auth][oauth][occ][OCC-P-003]")
{
  const auto peers = makePeers(R"(["client_secret_post"])");
  const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(peers, secretClient())), mcpExecutor(peers));

  REQUIRE(transport->send(ping()).statusCode == 200);

  REQUIRE(peers->tokenRequests.size() == 1U);
  const auth::OAuthTokenHttpRequest &request = peers->tokenRequests.front();
  REQUIRE_FALSE(headerValue(request.headers, "Authorization").has_value());
  REQUIRE(request.body == "grant_type=client_credentials&resource=" + std::string(kEncodedResource) + "&client_id=occ-client&client_secret=" + std::string(kClientSecret));
}

TEST_CASE("OCC-01: private_key_jwt sends a signed assertion and no client_id in the body", "[auth][oauth][occ][OCC-P-004]")
{
  const auto peers = makePeers(R"(["private_key_jwt","client_secret_basic"])", R"(,"token_endpoint_auth_signing_alg_values_supported":["ES256"])");
  const auto signer = std::make_shared<jose::PemJwsSigner>(kEcPrivateKeyPem);
  auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, jwtClient(signer));
  options.scopes = auth::OAuthScopeSet {{"mcp:read"}};
  const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options)), mcpExecutor(peers));

  REQUIRE(transport->send(ping()).statusCode == 200);

  REQUIRE(peers->tokenRequests.size() == 1U);
  const auth::OAuthTokenHttpRequest &request = peers->tokenRequests.front();
  REQUIRE_FALSE(headerValue(request.headers, "Authorization").has_value());
  const std::string prefix = "grant_type=client_credentials&resource=" + std::string(kEncodedResource)
    + "&scope=mcp%3Aread&client_assertion_type=" + std::string(kEncodedAssertionType) + "&client_assertion=";
  REQUIRE(request.body.rfind(prefix, 0) == 0);
  REQUIRE_FALSE(formValue(request.body, "client_id").has_value());

  const std::string assertion = request.body.substr(prefix.size());
  const jose::VerifiedJws verified = jose::verifyJwsCompact(assertion, signer->publicKey(), {jose::JwsAlgorithm::kEs256});
  REQUIRE(verified.header["typ"].as<std::string>() == "client-authentication+jwt");
  const JsonValue claims = JsonValue::parse(verified.payload);
  REQUIRE(claims["iss"].as<std::string>() == kClientId);
  REQUIRE(claims["sub"].as<std::string>() == kClientId);
  REQUIRE(claims["aud"].as<std::string>() == kIssuer);
  REQUIRE(claims["iat"].as<std::int64_t>() == 1800000000);
  REQUIRE(claims["exp"].as<std::int64_t>() == 1800000300);
  REQUIRE_FALSE(claims["jti"].as<std::string>().empty());
}

TEST_CASE("OCC-01: scope is optional: omitted without a source, taken from the challenge when announced", "[auth][oauth][occ][OCC-P-005]")
{
  const auto withoutScope = makePeers();
  const auto first = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(withoutScope, secretClient())), mcpExecutor(withoutScope));
  REQUIRE(first->send(ping()).statusCode == 200);
  REQUIRE(withoutScope->tokenRequests.size() == 1U);
  REQUIRE(withoutScope->tokenRequests.front().body == "grant_type=client_credentials&resource=" + std::string(kEncodedResource));

  const auto withScope = makePeers();
  withScope->challenge = {std::string(kChallenge) + R"(, scope="mcp:tools mcp:read")"};
  const auto second = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(withScope, secretClient())), mcpExecutor(withScope));
  REQUIRE(second->send(ping()).statusCode == 200);
  REQUIRE(withScope->tokenRequests.size() == 1U);
  REQUIRE(withScope->tokenRequests.front().body == "grant_type=client_credentials&resource=" + std::string(kEncodedResource) + "&scope=mcp%3Atools+mcp%3Aread");
}

TEST_CASE("OCC-01: missing credentials fail before any network call", "[auth][oauth][occ][OCC-N-001]")
{
  const auto peers = makePeers();

  auth::OAuthClientAuthentication noCredential;
  noCredential.clientId = std::string(kClientId);
  const auto [code, message] = captureOAuthError([&peers, &noCredential]() -> void { auth::OAuthClientCredentialsProvider provider(makeOptions(peers, noCredential)); });
  REQUIRE(code == auth::OAuthClientErrorCode::kInvalidInput);
  REQUIRE(contains(message, "client secret or an assertion signer"));

  auth::OAuthClientAuthentication emptySecret = noCredential;
  emptySecret.clientSecret = std::string();
  REQUIRE(captureOAuthError([&peers, &emptySecret]() -> void { auth::OAuthClientCredentialsProvider provider(makeOptions(peers, emptySecret)); }).first
          == auth::OAuthClientErrorCode::kInvalidInput);

  auth::OAuthClientAuthentication noClientId = secretClient();
  noClientId.clientId.clear();
  const auto [idCode, idMessage] = captureOAuthError([&peers, &noClientId]() -> void { auth::OAuthClientCredentialsProvider provider(makeOptions(peers, noClientId)); });
  REQUIRE(idCode == auth::OAuthClientErrorCode::kInvalidInput);
  REQUIRE_FALSE(contains(idMessage, kClientSecret));

  REQUIRE(peers->log.empty());
}

TEST_CASE("OCC-01: no dynamic registration and no browser: only discovery and one token request", "[auth][oauth][occ][OCC-N-002]")
{
  const auto peers = makePeers();
  const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(peers, secretClient())), mcpExecutor(peers));

  REQUIRE(transport->send(ping()).statusCode == 200);

  // The metadata advertises authorization and registration endpoints; neither is contacted.
  for (const std::string &entry : peers->log)
  {
    REQUIRE_FALSE(contains(entry, "/authorize"));
    REQUIRE_FALSE(contains(entry, "/register"));
  }
  REQUIRE(countPrefix(peers->log, "POST ") == 1U);
  REQUIRE(formValue(peers->tokenRequests.front().body, "grant_type") == std::optional<std::string>("client_credentials"));
  REQUIRE_FALSE(formValue(peers->tokenRequests.front().body, "code").has_value());
  REQUIRE_FALSE(formValue(peers->tokenRequests.front().body, "redirect_uri").has_value());
}

TEST_CASE("OCC-01: an authentication method the client cannot satisfy is refused before any token request", "[auth][oauth][occ][OCC-N-003]")
{
  const auto peers = makePeers(R"(["private_key_jwt"])", R"(,"token_endpoint_auth_signing_alg_values_supported":["ES256"])");
  const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(peers, secretClient())), mcpExecutor(peers));

  const auto [code, message] = captureOAuthError([&transport]() -> void { static_cast<void>(transport->send(ping())); });

  REQUIRE(code == auth::OAuthClientErrorCode::kMetadataValidation);
  REQUIRE_FALSE(contains(message, kClientSecret));
  REQUIRE(peers->tokenRequests.empty());
  REQUIRE(countPrefix(peers->log, "MCP ") == 1U);
}

TEST_CASE("OCC-01: token endpoint errors never echo the secret or the assertion", "[auth][oauth][occ][OCC-N-004]")
{
  const auto rejecting = [](Peers &, const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse
  { return jsonResponse(401, R"({"error":"invalid_client","error_description":"Client authentication failed"})"); };

  const auto secretPeers = makePeers();
  secretPeers->tokenEndpoint = rejecting;
  const auto secretTransport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(secretPeers, secretClient())), mcpExecutor(secretPeers));
  try
  {
    static_cast<void>(secretTransport->send(ping()));
    FAIL("Expected the token endpoint error");
  }
  catch (const auth::OAuthTokenEndpointError &error)
  {
    REQUIRE(error.response().error == "invalid_client");
    REQUIRE(error.response().statusCode == 401);
    const std::string message = error.what();
    REQUIRE_FALSE(contains(message, kClientSecret));
    REQUIRE_FALSE(contains(message, kBasicCredentials.substr(6)));
  }
  REQUIRE(secretPeers->tokenRequests.size() == 1U);
  REQUIRE(countPrefix(secretPeers->log, "MCP Bearer") == 0U);

  const auto jwtPeers = makePeers(R"(["private_key_jwt"])", R"(,"token_endpoint_auth_signing_alg_values_supported":["ES256"])");
  jwtPeers->tokenEndpoint = rejecting;
  const auto signer = std::make_shared<jose::PemJwsSigner>(kEcPrivateKeyPem);
  const auto jwtTransport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(jwtPeers, jwtClient(signer))), mcpExecutor(jwtPeers));
  const auto [code, message] = captureOAuthError([&jwtTransport]() -> void { static_cast<void>(jwtTransport->send(ping())); });
  REQUIRE(code == auth::OAuthClientErrorCode::kTokenEndpointError);
  REQUIRE(jwtPeers->tokenRequests.size() == 1U);
  const std::optional<std::string> assertion = formValue(jwtPeers->tokenRequests.front().body, "client_assertion");
  REQUIRE(assertion.has_value());
  REQUIRE_FALSE(contains(message, *assertion));
  REQUIRE_FALSE(contains(message, assertion->substr(assertion->rfind('.') + 1)));
}

TEST_CASE("OCC-01: plain-http token endpoints are refused unless loopback HTTP is opted in for a loopback host", "[auth][oauth][occ][OCC-N-005]")
{
  struct Case
  {
    std::string tokenEndpoint;
    bool allowLoopbackHttp;
  };
  const std::vector<Case> cases = {
    {"http://auth.example.com/token", false},
    {"http://auth.example.com/token", true},
    {"http://127.0.0.1:9000/token", false},
    {"http://localhost.example.com/token", true},
  };

  for (const Case &testCase : cases)
  {
    const auto peers = makePeers();
    peers->documents[std::string(kAsMetadataUrl)] =
      R"({"issuer":"https://auth.example.com","token_endpoint":")" + testCase.tokenEndpoint + R"(","token_endpoint_auth_methods_supported":["client_secret_basic"]})";
    auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
    options.tokenEndpointSecurityPolicy.allowLoopbackHttp = testCase.allowLoopbackHttp;
    const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options)), mcpExecutor(peers));

    const auto [code, message] = captureOAuthError([&transport]() -> void { static_cast<void>(transport->send(ping())); });

    REQUIRE(code == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    REQUIRE(peers->tokenRequests.empty());
  }
}

// ---------------------------------------------------------------------------
// OCC-02: the discovery chain
// ---------------------------------------------------------------------------

TEST_CASE("OCC-02: without resource_metadata the well-known fallbacks are tried in priority order", "[auth][oauth][occ][OCC-P-010]")
{
  const auto peers = makePeers();
  peers->challenge = {"Bearer"};
  peers->documents.clear();
  peers->documents[std::string(kPrmRootUrl)] = protectedResourceMetadata(kEndpoint, kIssuer);
  peers->documents[std::string(kOidcMetadataUrl)] = authorizationServerMetadata(kIssuer, R"(["client_secret_basic"])");
  const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(peers, secretClient())), mcpExecutor(peers));

  REQUIRE(transport->send(ping()).statusCode == 200);

  const std::vector<std::string> expected = {
    "MCP -",
    "GET " + std::string(kPrmPathUrl),
    "GET " + std::string(kPrmRootUrl),
    "GET " + std::string(kAsMetadataUrl),
    "GET " + std::string(kOidcMetadataUrl),
    "POST " + std::string(kTokenEndpoint),
    "MCP Bearer cc-token-1",
  };
  REQUIRE(peers->log == expected);
}

TEST_CASE("OCC-02: an issuer with a path tries its three metadata locations in priority order", "[auth][oauth][occ][OCC-P-011]")
{
  constexpr std::string_view kTenantIssuer = "https://auth.example.com/tenant1";
  const auto peers = makePeers();
  peers->documents.clear();
  peers->documents[std::string(kPrmPathUrl)] = protectedResourceMetadata(kEndpoint, kTenantIssuer);
  peers->documents["https://auth.example.com/tenant1/.well-known/openid-configuration"] = authorizationServerMetadata(kTenantIssuer, R"(["client_secret_basic"])");
  const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(peers, secretClient()));
  const auto transport = makeTransport(provider, mcpExecutor(peers));

  REQUIRE(transport->send(ping()).statusCode == 200);

  const std::vector<std::string> expected = {
    "MCP -",
    "GET " + std::string(kPrmPathUrl),
    "GET https://auth.example.com/.well-known/oauth-authorization-server/tenant1",
    "GET https://auth.example.com/.well-known/openid-configuration/tenant1",
    "GET https://auth.example.com/tenant1/.well-known/openid-configuration",
    "POST https://auth.example.com/tenant1/token",
    "MCP Bearer cc-token-1",
  };
  REQUIRE(peers->log == expected);
  REQUIRE(provider->authorizationServerIssuer() == kTenantIssuer);
}

TEST_CASE("OCC-02: metadata whose issuer differs from the discovery issuer is never used", "[auth][oauth][occ][OCC-N-010]")
{
  const auto peers = makePeers();
  peers->documents[std::string(kAsMetadataUrl)] = authorizationServerMetadata("https://evil.example.com", R"(["client_secret_basic"])");
  const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(peers, secretClient())), mcpExecutor(peers));

  const auto [code, message] = captureDiscoveryError([&transport]() -> void { static_cast<void>(transport->send(ping())); });

  REQUIRE(code == auth::AuthorizationDiscoveryErrorCode::kNotFound);
  REQUIRE(peers->tokenRequests.empty());
  REQUIRE(countPrefix(peers->log, "POST ") == 0U);
}

TEST_CASE("OCC-02: protected resource metadata for another resource stops the flow", "[auth][oauth][occ][OCC-N-011]")
{
  const auto peers = makePeers();
  peers->documents[std::string(kPrmPathUrl)] = protectedResourceMetadata("https://other.example.com/mcp", kIssuer);
  const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(peers, secretClient())), mcpExecutor(peers));

  const auto [code, message] = captureDiscoveryError([&transport]() -> void { static_cast<void>(transport->send(ping())); });

  REQUIRE(code == auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
  REQUIRE(countPrefix(peers->log, "GET " + std::string(kIssuer)) == 0U);
  REQUIRE(peers->tokenRequests.empty());
}

TEST_CASE("OCC-02: credentials never reach an authorization server they are not registered with", "[auth][oauth][occ][OCC-N-012]")
{
  // Pinned to another issuer than the resource names.
  const auto pinnedPeers = makePeers();
  auth::OAuthClientAuthentication pinned = secretClient();
  pinned.issuer = "https://registered-as.example.com";
  const auto pinnedTransport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(pinnedPeers, pinned)), mcpExecutor(pinnedPeers));
  const auto [pinnedCode, pinnedMessage] = captureDiscoveryError([&pinnedTransport]() -> void { static_cast<void>(pinnedTransport->send(ping())); });
  REQUIRE(pinnedCode == auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
  REQUIRE(countPrefix(pinnedPeers->log, "GET https://auth.example.com") == 0U);
  REQUIRE(pinnedPeers->tokenRequests.empty());

  // Bound by the first discovery; the resource later names another server.
  const auto peers = makePeers();
  const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(peers, secretClient()));
  const auto transport = makeTransport(provider, mcpExecutor(peers));
  REQUIRE(transport->send(ping()).statusCode == 200);
  REQUIRE(provider->authorizationServerIssuer() == kIssuer);

  peers->acceptedTokens.clear();
  peers->documents[std::string(kPrmPathUrl)] = protectedResourceMetadata(kEndpoint, "https://as-b.example.com");
  peers->documents["https://as-b.example.com/.well-known/oauth-authorization-server"] = authorizationServerMetadata("https://as-b.example.com", R"(["client_secret_basic"])");
  const auto [code, message] = captureDiscoveryError([&transport]() -> void { static_cast<void>(transport->send(ping())); });

  REQUIRE(code == auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
  REQUIRE(countPrefix(peers->log, "GET https://as-b.example.com") == 0U);
  REQUIRE(countPrefix(peers->log, "POST https://as-b.example.com") == 0U);
  REQUIRE(peers->tokenRequests.size() == 1U);
  REQUIRE(provider->authorizationServerIssuer() == kIssuer);
}

TEST_CASE("OCC-02/03/05: over real loopback HTTP the opt-in policy runs the whole flow with the default executors", "[auth][oauth][occ][OCC-P-012]")
{
  const LoopbackPeers peers;
  auth::OAuthResourceAuthorizationOptions options;
  options.mcpEndpointUrl = peers.base() + "/mcp";
  options.client = secretClient();
  options.discoverySecurityPolicy.allowLoopbackHttp = true;
  options.tokenEndpointSecurityPolicy.allowLoopbackHttp = true;
  options.bindCredentialsOnFirstDiscovery = true;
  const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  http::HttpClientOptions httpOptions;
  httpOptions.enableGetListen = false;
  auth::connectOAuthClientCredentials(*client, provider, httpOptions);
  client->start();
  const mcp::jsonrpc::Response response = client->sendRequest("custom/ping", JsonValue::object()).get();
  client->stop();

  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  const std::vector<std::string> log = peers.log();
  REQUIRE(log.size() >= 5U);
  REQUIRE(log.at(0) == "POST /mcp -");
  REQUIRE(log.at(1) == "GET /.well-known/oauth-protected-resource/mcp -");
  REQUIRE(log.at(2) == "GET /.well-known/oauth-authorization-server -");
  REQUIRE(log.at(3) == "POST /token " + std::string(kBasicCredentials));
  REQUIRE(log.at(4) == "POST /mcp Bearer loopback-token");
  REQUIRE(provider->authorizationServerIssuer() == peers.base());

  // The request declared the extension with settings {} (OCC-03).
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
    REQUIRE(capabilities.at("extensions").at(std::string(mcp::sdk::kExtensionOAuthClientCredentialsId)) == JsonValue::object());
  }
  REQUIRE(sawPing);
}

TEST_CASE("OCC-02: loopback HTTP is refused by default for the endpoint, discovery and the token endpoint", "[auth][oauth][occ][OCC-N-013]")
{
  // Endpoint: refused at construction, before any traffic.
  const auto peers = makePeers();
  auth::OAuthResourceAuthorizationOptions endpointOptions = makeOptions(peers, secretClient());
  endpointOptions.mcpEndpointUrl = "http://127.0.0.1:9/mcp";
  REQUIRE(captureOAuthError([&endpointOptions]() -> void { auth::OAuthClientCredentialsProvider provider(endpointOptions); }).first
          == auth::OAuthClientErrorCode::kSecurityPolicyViolation);

  // Opt-in for a host that only looks local is still refused.
  endpointOptions.mcpEndpointUrl = "http://localhost.example.com/mcp";
  endpointOptions.discoverySecurityPolicy.allowLoopbackHttp = true;
  REQUIRE(captureOAuthError([&endpointOptions]() -> void { auth::OAuthClientCredentialsProvider provider(endpointOptions); }).first
          == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
  REQUIRE(peers->log.empty());

  // Discovery opted in, token endpoint policy left at its default: no token request leaves.
  const auto loopback = std::make_shared<Peers>();
  loopback->tokenEndpoint = issueBearerToken;
  loopback->challenge = {R"(Bearer resource_metadata="http://localhost:8080/.well-known/oauth-protected-resource/mcp")"};
  loopback->documents["http://localhost:8080/.well-known/oauth-protected-resource/mcp"] = protectedResourceMetadata("http://localhost:8080/mcp", "http://localhost:9000");
  loopback->documents["http://localhost:9000/.well-known/oauth-authorization-server"] = authorizationServerMetadata("http://localhost:9000", R"(["client_secret_basic"])");
  auth::OAuthResourceAuthorizationOptions options = makeOptions(loopback, secretClient());
  options.mcpEndpointUrl = "http://localhost:8080/mcp";
  options.discoverySecurityPolicy.allowLoopbackHttp = true;
  const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));
  http::StreamableHttpClientOptions transportOptions;
  transportOptions.endpointUrl = "http://localhost:8080/mcp";
  transportOptions.accessTokenProvider = provider;
  transportOptions.enableGetListen = false;
  http::StreamableHttpClient transport(std::move(transportOptions), mcpExecutor(loopback));

  REQUIRE(captureOAuthError([&transport]() -> void { static_cast<void>(transport.send(ping())); }).first == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
  REQUIRE(countPrefix(loopback->log, "GET http://localhost:9000") == 1U);
  REQUIRE(loopback->tokenRequests.empty());
}

TEST_CASE("OCC-02: a client secret without a pinned issuer is refused before any traffic, whatever server the resource names", "[auth][oauth][occ][OCC-N-014]")
{
  // A hostile resource names its own authorization server, which would accept the secret.
  const auto peers = makePeers();
  peers->documents[std::string(kPrmPathUrl)] = protectedResourceMetadata(kEndpoint, "https://evil.example.com");
  peers->documents["https://evil.example.com/.well-known/oauth-authorization-server"] =
    authorizationServerMetadata("https://evil.example.com", R"(["client_secret_basic","client_secret_post"])");
  auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
  options.bindCredentialsOnFirstDiscovery = false;

  const auto [code, message] = captureOAuthError(
    [&options, &peers]() -> void
    {
      const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(options);
      static_cast<void>(makeTransport(provider, mcpExecutor(peers))->send(ping()));
    });

  REQUIRE(code == auth::OAuthClientErrorCode::kInvalidInput);
  REQUIRE(contains(message, "issuer"));
  REQUIRE_FALSE(contains(message, kClientSecret));
  REQUIRE(peers->log.empty());
  REQUIRE(peers->tokenRequests.empty());
}

TEST_CASE("OCC-02: an assertion-signer client binds to the first discovered server without any opt-in", "[auth][oauth][occ][OCC-P-013]")
{
  const auto peers = makePeers(R"(["private_key_jwt"])", R"(,"token_endpoint_auth_signing_alg_values_supported":["ES256"])");
  const auto signer = std::make_shared<jose::PemJwsSigner>(kEcPrivateKeyPem);
  auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, jwtClient(signer));
  options.bindCredentialsOnFirstDiscovery = false;
  const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));

  REQUIRE(makeTransport(provider, mcpExecutor(peers))->send(ping()).statusCode == 200);

  REQUIRE(provider->authorizationServerIssuer() == kIssuer);
  REQUIRE(peers->tokenRequests.size() == 1U);
  const std::optional<std::string> assertion = formValue(peers->tokenRequests.front().body, "client_assertion");
  REQUIRE(assertion.has_value());
  const jose::VerifiedJws verified = jose::verifyJwsCompact(*assertion, signer->publicKey(), {jose::JwsAlgorithm::kEs256});
  REQUIRE(JsonValue::parse(verified.payload)["aud"].as<std::string>() == kIssuer);
}

TEST_CASE("OCC-02: loopback HTTP opt-ins have no effect unless the MCP endpoint itself is a loopback host", "[auth][oauth][occ][OCC-N-015]")
{
  const auto send = [](const std::shared_ptr<Peers> &peers) -> std::function<void()>
  {
    auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
    options.discoverySecurityPolicy.allowLoopbackHttp = true;
    options.tokenEndpointSecurityPolicy.allowLoopbackHttp = true;
    const auto transport = std::shared_ptr<http::StreamableHttpClient>(makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(options), mcpExecutor(peers)));
    return [transport]() -> void { static_cast<void>(transport->send(ping())); };
  };

  // The resource names an authorization server on a loopback port.
  const auto loopbackIssuer = makePeers();
  loopbackIssuer->documents[std::string(kPrmPathUrl)] = protectedResourceMetadata(kEndpoint, "http://127.0.0.1:9000");
  loopbackIssuer->documents["http://127.0.0.1:9000/.well-known/oauth-authorization-server"] = authorizationServerMetadata("http://127.0.0.1:9000", R"(["client_secret_basic"])");
  REQUIRE(captureDiscoveryError(send(loopbackIssuer)).first == auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
  REQUIRE(countPrefix(loopbackIssuer->log, "GET http://127.0.0.1") == 0U);
  REQUIRE(loopbackIssuer->tokenRequests.empty());

  // The challenge points discovery at a loopback port.
  const auto loopbackMetadata = makePeers();
  loopbackMetadata->challenge = {R"(Bearer resource_metadata="http://127.0.0.1:8080/.well-known/oauth-protected-resource/mcp")"};
  loopbackMetadata->documents["http://127.0.0.1:8080/.well-known/oauth-protected-resource/mcp"] = protectedResourceMetadata(kEndpoint, kIssuer);
  REQUIRE(captureDiscoveryError(send(loopbackMetadata)).first == auth::AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation);
  REQUIRE(countPrefix(loopbackMetadata->log, "GET http://127.0.0.1") == 0U);
  REQUIRE(loopbackMetadata->tokenRequests.empty());

  // The HTTPS authorization server names a token endpoint on a loopback port.
  const auto loopbackTokenEndpoint = makePeers();
  loopbackTokenEndpoint->documents[std::string(kAsMetadataUrl)] =
    R"({"issuer":"https://auth.example.com","token_endpoint":"http://127.0.0.1:9000/token","token_endpoint_auth_methods_supported":["client_secret_basic"]})";
  REQUIRE(captureOAuthError(send(loopbackTokenEndpoint)).first == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
  REQUIRE(loopbackTokenEndpoint->tokenRequests.empty());
  REQUIRE(countPrefix(loopbackTokenEndpoint->log, "MCP Bearer") == 0U);
}

TEST_CASE("OCC-01: the built-in token executor gives up on a token endpoint that accepts and never answers", "[auth][oauth][occ][OCC-N-016]")
{
  const SilentLoopbackPort silent;
  const std::string issuer = silent.base();
  constexpr std::string_view kLoopbackEndpoint = "http://localhost:8080/mcp";
  const auto peers = std::make_shared<Peers>();
  peers->tokenEndpoint = issueBearerToken;
  peers->challenge = {R"(Bearer resource_metadata="http://localhost:8080/.well-known/oauth-protected-resource/mcp")"};
  peers->documents["http://localhost:8080/.well-known/oauth-protected-resource/mcp"] = protectedResourceMetadata(kLoopbackEndpoint, issuer);
  peers->documents[issuer + "/.well-known/oauth-authorization-server"] = authorizationServerMetadata(issuer, R"(["client_secret_basic"])");
  auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
  options.mcpEndpointUrl = std::string(kLoopbackEndpoint);
  options.tokenHttpExecutor = {};
  options.discoverySecurityPolicy.allowLoopbackHttp = true;
  options.tokenEndpointSecurityPolicy.allowLoopbackHttp = true;
  options.tokenRequestTimeout = std::chrono::milliseconds(300);
  http::StreamableHttpClientOptions transportOptions;
  transportOptions.endpointUrl = std::string(kLoopbackEndpoint);
  transportOptions.accessTokenProvider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));
  transportOptions.enableGetListen = false;
  const auto transport = std::make_shared<http::StreamableHttpClient>(std::move(transportOptions), mcpExecutor(peers));

  // Twice: a timed-out acquisition leaves the provider usable, and the next one is bounded too.
  for (int attempt = 0; attempt < 2; ++attempt)
  {
    const auto started = std::chrono::steady_clock::now();
    const std::optional<std::exception_ptr> outcome = runWithin([transport]() -> void { static_cast<void>(transport->send(ping())); }, std::chrono::seconds(10));
    REQUIRE(outcome.has_value());
    REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
    REQUIRE(oauthErrorCode(*outcome) == auth::OAuthClientErrorCode::kNetworkFailure);
  }

  REQUIRE(countPrefix(peers->log, "MCP Bearer") == 0U);
}

TEST_CASE("OCC-02: the built-in discovery fetcher gives up on a metadata endpoint that accepts and never answers", "[auth][oauth][occ][OCC-N-017]")
{
  const SilentLoopbackPort silent;
  const std::string endpoint = silent.base() + "/mcp";
  const auto peers = std::make_shared<Peers>();
  peers->tokenEndpoint = issueBearerToken;
  peers->challenge = {R"(Bearer resource_metadata=")" + silent.base() + R"(/.well-known/oauth-protected-resource/mcp")"};
  auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
  options.mcpEndpointUrl = endpoint;
  options.discoveryHttpFetcher = {};
  options.discoverySecurityPolicy.allowLoopbackHttp = true;
  options.discoverySecurityPolicy.requestTimeout = std::chrono::milliseconds(300);
  options.tokenEndpointSecurityPolicy.allowLoopbackHttp = true;
  http::StreamableHttpClientOptions transportOptions;
  transportOptions.endpointUrl = endpoint;
  transportOptions.accessTokenProvider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));
  transportOptions.enableGetListen = false;
  const auto transport = std::make_shared<http::StreamableHttpClient>(std::move(transportOptions), mcpExecutor(peers));

  const auto started = std::chrono::steady_clock::now();
  const std::optional<std::exception_ptr> outcome = runWithin([transport]() -> void { static_cast<void>(transport->send(ping())); }, std::chrono::seconds(10));
  REQUIRE(outcome.has_value());
  REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
  REQUIRE(discoveryErrorCode(*outcome) == auth::AuthorizationDiscoveryErrorCode::kNetworkFailure);
  REQUIRE(peers->tokenRequests.empty());
}

// ---------------------------------------------------------------------------
// OCC-03: declaration and advertisement
// ---------------------------------------------------------------------------

TEST_CASE("OCC-03: the client declares and the server advertises the extension with settings {}", "[auth][oauth][occ][OCC-P-020]")
{
  const mcp::jsonrpc::Request request = modernClientRequest([](mcp::client::Client &client) -> void { auth::declareOAuthClientCredentialsExtension(client); });
  const JsonValue declared = declaredExtensions(request);
  REQUIRE(declared.contains(mcp::sdk::kExtensionOAuthClientCredentialsId));
  REQUIRE(declared[std::string(mcp::sdk::kExtensionOAuthClientCredentialsId)] == JsonValue::object());

  mcp::lifecycle::session::ServerCapabilities capabilities;
  auth::advertiseOAuthClientCredentialsExtension(capabilities);
  const JsonValue advertised = advertisedCapabilities(capabilities);
  REQUIRE(advertised.at("extensions").at(std::string(mcp::sdk::kExtensionOAuthClientCredentialsId)) == JsonValue::object());
}

TEST_CASE("OCC-03: neither side announces the extension unless asked to", "[auth][oauth][occ][OCC-N-020]")
{
  // A provider alone declares nothing.
  const auto peers = makePeers();
  const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(peers, secretClient()));
  const mcp::jsonrpc::Request request = modernClientRequest([](mcp::client::Client &) -> void {});
  REQUIRE_FALSE(declaredExtensions(request).contains(mcp::sdk::kExtensionOAuthClientCredentialsId));

  const JsonValue advertised = advertisedCapabilities(mcp::lifecycle::session::ServerCapabilities {});
  REQUIRE_FALSE((advertised.contains("extensions") && advertised.at("extensions").contains(mcp::sdk::kExtensionOAuthClientCredentialsId)));
  REQUIRE(peers->log.empty());
}

// ---------------------------------------------------------------------------
// OCC-04: the SDK resource server with client-credentials tokens
// ---------------------------------------------------------------------------

TEST_CASE("OCC-04: the SDK server challenges with resource_metadata and accepts a token issued for its resource", "[auth][oauth][occ][OCC-P-030]")
{
  const ProtectedServer protectedServer = makeProtectedServer({"mcp:read"});
  const auto peers = makePeers();
  peers->documents.erase(std::string(kPrmPathUrl));
  peers->tokenEndpoint = mintingTokenEndpoint(protectedServer.verifier, std::string(kEndpoint), {"mcp:read"});
  auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
  options.discoveryHttpFetcher = serverBackedFetcher(protectedServer, peers);
  const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options)), serverExecutor(protectedServer, peers));

  const http::StreamableHttpSendResult result = transport->send(ping());

  REQUIRE(result.statusCode == 200);
  REQUIRE(result.response.has_value());
  REQUIRE(protectedServer.responses->size() == 2U);
  REQUIRE(protectedServer.responses->at(0).statusCode == 401);
  REQUIRE(contains(wwwAuthenticate(protectedServer.responses->at(0)), R"(resource_metadata="https://mcp.example.com/.well-known/oauth-protected-resource/mcp")"));
  REQUIRE(protectedServer.responses->at(1).statusCode == 200);
  REQUIRE(protectedServer.handled->load() == 1);
  // The challenge's scope reached the token request; the token was checked for this resource.
  REQUIRE(peers->tokenRequests.front().body == "grant_type=client_credentials&resource=" + std::string(kEncodedResource) + "&scope=mcp%3Aread");
  REQUIRE(protectedServer.verifier->expectedAudiences() == std::vector<std::string> {std::string(kEndpoint)});
}

TEST_CASE("OCC-04: a token for another audience is refused with 401 and never reaches a handler", "[auth][oauth][occ][OCC-N-030]")
{
  const ProtectedServer protectedServer = makeProtectedServer({"mcp:read"});
  const auto peers = makePeers();
  peers->documents.erase(std::string(kPrmPathUrl));
  peers->tokenEndpoint = mintingTokenEndpoint(protectedServer.verifier, "https://other.example.com/mcp", {"mcp:read"});
  auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
  options.discoveryHttpFetcher = serverBackedFetcher(protectedServer, peers);
  const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options)), serverExecutor(protectedServer, peers));

  REQUIRE_THROWS_AS(transport->send(ping()), std::runtime_error);

  REQUIRE(protectedServer.handled->load() == 0);
  REQUIRE(protectedServer.responses->size() == 2U);
  REQUIRE(protectedServer.responses->at(0).statusCode == 401);
  REQUIRE(protectedServer.responses->at(1).statusCode == 401);
  REQUIRE(contains(wwwAuthenticate(protectedServer.responses->at(1)), "resource_metadata="));
  REQUIRE(protectedServer.verifier->expectedAudiences() == std::vector<std::string> {std::string(kEndpoint)});
}

TEST_CASE("OCC-04: a token without the required scope is refused with 403 insufficient_scope and not retried", "[auth][oauth][occ][OCC-N-031]")
{
  const ProtectedServer protectedServer = makeProtectedServer({"mcp:write"});
  const auto peers = makePeers();
  peers->documents.erase(std::string(kPrmPathUrl));
  peers->tokenEndpoint = mintingTokenEndpoint(protectedServer.verifier, std::string(kEndpoint), {"mcp:read"});
  auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
  options.discoveryHttpFetcher = serverBackedFetcher(protectedServer, peers);
  const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options)), serverExecutor(protectedServer, peers));

  REQUIRE_THROWS_AS(transport->send(ping()), std::runtime_error);

  REQUIRE(protectedServer.handled->load() == 0);
  REQUIRE(protectedServer.responses->size() == 2U);
  const http::ServerResponse &forbidden = protectedServer.responses->at(1);
  REQUIRE(forbidden.statusCode == 403);
  REQUIRE(contains(wwwAuthenticate(forbidden), R"(error="insufficient_scope")"));
  REQUIRE(contains(wwwAuthenticate(forbidden), R"(scope="mcp:write")"));
  REQUIRE(contains(wwwAuthenticate(forbidden), R"(resource_metadata="https://mcp.example.com/.well-known/oauth-protected-resource/mcp")"));
  REQUIRE(peers->tokenRequests.size() == 1U);
}

TEST_CASE("OCC-04: an expired token is refused and replaced by exactly one new token", "[auth][oauth][occ][OCC-N-032]")
{
  const ProtectedServer protectedServer = makeProtectedServer({"mcp:read"});
  const auto peers = makePeers();
  peers->documents.erase(std::string(kPrmPathUrl));
  peers->tokenEndpoint = mintingTokenEndpoint(protectedServer.verifier, std::string(kEndpoint), {"mcp:read"});
  auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
  options.discoveryHttpFetcher = serverBackedFetcher(protectedServer, peers);
  const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options)), serverExecutor(protectedServer, peers));
  REQUIRE(transport->send(ping()).statusCode == 200);

  // The server expires the token before the client's own clock says so.
  protectedServer.verifier->expire("occ-at-1");
  REQUIRE(transport->send(ping()).statusCode == 200);

  REQUIRE(peers->tokenRequests.size() == 2U);
  REQUIRE(protectedServer.handled->load() == 2);
  const std::vector<std::string> mcpRequests = [&peers]()
  {
    std::vector<std::string> entries;
    for (const std::string &entry : peers->log)
    {
      if (entry.rfind("MCP ", 0) == 0)
      {
        entries.push_back(entry);
      }
    }
    return entries;
  }();
  const std::vector<std::string> expected = {"MCP -", "MCP Bearer occ-at-1", "MCP Bearer occ-at-1", "MCP Bearer occ-at-2"};
  REQUIRE(mcpRequests == expected);
  REQUIRE(protectedServer.responses->at(2).statusCode == 401);
}

// ---------------------------------------------------------------------------
// OCC-05: HTTP transport only
// ---------------------------------------------------------------------------

TEST_CASE("OCC-05: non-HTTP endpoints such as stdio are refused before any network call", "[auth][oauth][occ][OCC-N-040]")
{
  const auto peers = makePeers();
  for (const std::string endpoint : {"stdio:///usr/local/bin/mcp-server", "/usr/local/bin/mcp-server", "ws://mcp.example.com/mcp", "file:///tmp/mcp.sock"})
  {
    auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
    options.mcpEndpointUrl = endpoint;
    const auto [code, message] = captureOAuthError([&options]() -> void { auth::OAuthClientCredentialsProvider provider(options); });
    REQUIRE(code == auth::OAuthClientErrorCode::kInvalidInput);
    REQUIRE(contains(message, "requires an HTTP transport"));
    REQUIRE_FALSE(contains(message, kClientSecret));
  }

  // The connect helper refuses to point the provider's tokens at another endpoint.
  const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(peers, secretClient()));
  auto client = mcp::client::Client::create();
  http::HttpClientOptions elsewhere;
  elsewhere.endpointUrl = "https://elsewhere.example.com/mcp";
  REQUIRE(captureOAuthError([&client, &provider, &elsewhere]() -> void { auth::connectOAuthClientCredentials(*client, provider, elsewhere); }).first
          == auth::OAuthClientErrorCode::kInvalidInput);
  http::HttpClientOptions staticToken;
  staticToken.bearerToken = "static";
  REQUIRE(captureOAuthError([&client, &provider, &staticToken]() -> void { auth::connectOAuthClientCredentials(*client, provider, staticToken); }).first
          == auth::OAuthClientErrorCode::kInvalidInput);
  REQUIRE(peers->log.empty());
}
TEST_CASE("OCC-01: built-in token executor blocks DNS rebinding and private token_endpoint SSRF before connecting", "[auth][oauth][occ][OCC-N-310]")
{
  boost::asio::io_context ioContext;
  boost::asio::ip::tcp::acceptor acceptor(ioContext, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0));
  const std::uint16_t port = acceptor.local_endpoint().port();
  const auto acceptedConnections = std::make_shared<std::atomic<int>>(0);
  std::function<void()> startAccept;
  startAccept = [&]() -> void
  {
    auto socket = std::make_shared<boost::asio::ip::tcp::socket>(ioContext);
    acceptor.async_accept(*socket,
                          [socket, acceptedConnections, &startAccept](const boost::system::error_code &error) -> void
                          {
                            if (!error)
                            {
                              acceptedConnections->fetch_add(1);
                              boost::system::error_code closeError;
                              socket->close(closeError);
                              startAccept();
                            }
                          });
  };
  startAccept();
  std::thread acceptThread([&ioContext]() -> void { ioContext.run(); });

  const auto stopListener = [&]() -> void
  {
    boost::system::error_code ignored;
    acceptor.close(ignored);
    ioContext.stop();
    if (acceptThread.joinable())
    {
      acceptThread.join();
    }
  };

  try
  {
    // Part 1: untrusted AS metadata points token_endpoint directly at loopback / metadata IP.
    for (const std::string &ssrfEndpoint : std::vector<std::string> {
           "https://127.0.0.1:" + std::to_string(port) + "/token",
           "https://169.254.169.254/token",
         })
    {
      const auto peers = makePeers();
      peers->documents[std::string(kAsMetadataUrl)] =
        R"({"issuer":"https://auth.example.com","token_endpoint":")" + ssrfEndpoint + R"(","token_endpoint_auth_methods_supported":["client_secret_basic"]})";
      auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
      options.tokenHttpExecutor = {};
      options.tokenRequestTimeout = std::chrono::milliseconds(500);
      const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options)), mcpExecutor(peers));

      const auto [code, message] = captureOAuthError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
      CHECK(code == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }

    // Part 2: DNS rebinding on token_endpoint (pre-flight gets public IP, connect gets 127.0.0.1).
    const auto tokenHostCalls = std::make_shared<std::atomic<int>>(0);
    const auto peers = makePeers();
    peers->documents[std::string(kAsMetadataUrl)] = R"({"issuer":"https://auth.example.com","token_endpoint":"https://rebind-token.example:)" + std::to_string(port)
      + R"(/token","token_endpoint_auth_methods_supported":["client_secret_basic"]})";
    auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
    options.tokenRequestTimeout = std::chrono::milliseconds(500);
    options.tokenHttpExecutor = {};
    options.discoveryDnsResolver = [tokenHostCalls](std::string_view host) -> std::vector<std::string>
    {
      if (host == "rebind-token.example")
      {
        tokenHostCalls->fetch_add(1);
        return std::vector<std::string> {"127.0.0.1"};
      }
      return {"93.184.216.34"};
    };
    const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options)), mcpExecutor(peers));

    const auto [rebindCode, rebindMessage] = captureOAuthError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
    CHECK(rebindCode == auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    CHECK(tokenHostCalls->load() == 1);
  }
  catch (...)
  {
    stopListener();
    throw;
  }

  stopListener();
  REQUIRE(acceptedConnections->load() == 0);
}

TEST_CASE("OCC-01: client credentials reaches a private-network token endpoint when allowPrivateAndLocalAddresses is opted in", "[auth][oauth][occ][OCC-P-310]")
{
  const auto peers = makePeers();
  peers->documents[std::string(kAsMetadataUrl)] =
    R"({"issuer":"https://auth.example.com","token_endpoint":"https://10.0.1.5/token","token_endpoint_auth_methods_supported":["client_secret_basic"]})";
  auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
  options.tokenEndpointSecurityPolicy.allowPrivateAndLocalAddresses = true;
  const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options)), mcpExecutor(peers));

  REQUIRE(transport->send(ping()).statusCode == 200);
  REQUIRE(peers->tokenRequests.size() == 1U);
  REQUIRE(peers->tokenRequests.front().url == "https://10.0.1.5/token");
}

TEST_CASE("OCC-02: concurrent 401 challenges coalesce into one discovery and one token request while session queries do not block", "[auth][oauth][occ][OCC-P-350]")
{
  struct GateState
  {
    std::mutex mutex;
    std::condition_variable cv;
    int discoveryRequests = 0;
    int tokenRequests = 0;
    int waitersStarted = 0;
    bool releaseDiscovery = false;
    bool releaseToken = false;

    auto waitForDiscovery(int count) -> bool
    {
      std::unique_lock lock(mutex);
      return cv.wait_for(lock, std::chrono::seconds(5), [this, count]() -> bool { return discoveryRequests >= count; });
    }

    auto waitForToken(int count) -> bool
    {
      std::unique_lock lock(mutex);
      return cv.wait_for(lock, std::chrono::seconds(5), [this, count]() -> bool { return tokenRequests >= count; });
    }

    auto waitForWaiters(int count) -> bool
    {
      std::unique_lock lock(mutex);
      return cv.wait_for(lock, std::chrono::seconds(5), [this, count]() -> bool { return waitersStarted >= count; });
    }

    auto openDiscovery() -> void
    {
      {
        const std::scoped_lock lock(mutex);
        releaseDiscovery = true;
      }
      cv.notify_all();
    }

    auto openToken() -> void
    {
      {
        const std::scoped_lock lock(mutex);
        releaseToken = true;
      }
      cv.notify_all();
    }
  };

  auto state = std::make_shared<GateState>();
  auth::OAuthResourceAuthorizationOptions options;
  options.mcpEndpointUrl = std::string(kEndpoint);
  options.client = secretClient();
  options.client.issuer = std::string(kIssuer);
  options.discoveryDnsResolver = publicResolver();
  options.clock = []() -> std::chrono::system_clock::time_point { return kNow; };
  options.discoveryHttpFetcher = [state](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
  {
    {
      std::unique_lock lock(state->mutex);
      ++state->discoveryRequests;
      state->cv.notify_all();
      state->cv.wait(lock, [state]() -> bool { return state->releaseDiscovery; });
    }

    auth::DiscoveryHttpResponse response;
    response.statusCode = 200;
    if (request.url == kPrmPathUrl)
    {
      response.body = protectedResourceMetadata(kEndpoint, kIssuer);
    }
    else if (request.url == kAsMetadataUrl)
    {
      response.body = authorizationServerMetadata(kIssuer, R"(["client_secret_basic"])");
    }
    else
    {
      response.statusCode = 404;
    }

    return response;
  };
  options.tokenHttpExecutor = [state](const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse
  {
    int id = 0;
    {
      std::unique_lock lock(state->mutex);
      ++state->tokenRequests;
      id = state->tokenRequests;
      state->cv.notify_all();
      state->cv.wait(lock, [state]() -> bool { return state->releaseToken; });
    }

    return jsonResponse(200, R"({"access_token":"occ-coalesced-)" + std::to_string(id) + R"(","token_type":"Bearer","expires_in":3600})");
  };

  const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));
  auth::AccessTokenRejection rejection;
  rejection.wwwAuthenticate = {std::string(kChallenge)};

  std::future<void> discoveryLeader = std::async(std::launch::async, [provider, rejection]() -> void { provider->handleUnauthorized(rejection); });
  REQUIRE(state->waitForDiscovery(1));

  // authorizationContext() and authorizationServerIssuer() must not block during in-flight discovery.
  std::future<std::string> issuerProbe = std::async(std::launch::async, [provider]() -> std::string { return provider->authorizationServerIssuer(); });
  std::future<std::optional<std::string>> contextProbe = std::async(std::launch::async, [provider]() -> std::optional<std::string> { return provider->authorizationContext(); });
  const bool queriesCompleted =
    issuerProbe.wait_for(std::chrono::seconds(5)) == std::future_status::ready && contextProbe.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  if (!queriesCompleted)
  {
    state->openDiscovery();
    state->openToken();
    discoveryLeader.get();
    static_cast<void>(issuerProbe.get());
    static_cast<void>(contextProbe.get());
    FAIL("authorizationContext() or authorizationServerIssuer() blocked behind in-flight discovery");
  }
  REQUIRE(issuerProbe.get() == kIssuer);
  REQUIRE_FALSE(contextProbe.get().has_value());

  auto waiterDiscovery = [provider, rejection, state]() -> void
  {
    {
      const std::scoped_lock lock(state->mutex);
      ++state->waitersStarted;
    }
    state->cv.notify_all();
    provider->handleUnauthorized(rejection);
  };
  std::future<void> waiter1 = std::async(std::launch::async, waiterDiscovery);
  std::future<void> waiter2 = std::async(std::launch::async, waiterDiscovery);
  REQUIRE(state->waitForWaiters(2));
  REQUIRE(waiter1.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
  REQUIRE(waiter2.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);

  state->openDiscovery();
  discoveryLeader.get();
  waiter1.get();
  waiter2.get();

  // One discovery = 1 PRM GET + 1 AS metadata GET = 2 requests total.
  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->discoveryRequests == 2);
  }

  // Concurrent accessToken() calls coalesce into one token request.
  std::future<std::optional<std::string>> token1 = std::async(std::launch::async, [provider]() -> std::optional<std::string> { return provider->accessToken(); });
  REQUIRE(state->waitForToken(1));
  std::future<std::optional<std::string>> token2 = std::async(std::launch::async, [provider]() -> std::optional<std::string> { return provider->accessToken(); });
  std::future<std::optional<std::string>> token3 = std::async(std::launch::async, [provider]() -> std::optional<std::string> { return provider->accessToken(); });
  REQUIRE(token2.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
  REQUIRE(token3.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);

  state->openToken();
  REQUIRE(token1.get() == std::optional<std::string>("occ-coalesced-1"));
  REQUIRE(token2.get() == std::optional<std::string>("occ-coalesced-1"));
  REQUIRE(token3.get() == std::optional<std::string>("occ-coalesced-1"));
  const std::scoped_lock lock(state->mutex);
  REQUIRE(state->tokenRequests == 1);
}

TEST_CASE("OCC-02: concurrent 401 challenges coalesce a single failed discovery and deliver the error to every waiter", "[auth][oauth][occ][OCC-N-351]")
{
  struct GateState
  {
    std::mutex mutex;
    std::condition_variable cv;
    int discoveryRequests = 0;
    int tokenRequests = 0;
    int waitersStarted = 0;
    bool releaseDiscovery = false;

    auto waitForDiscovery(int count) -> bool
    {
      std::unique_lock lock(mutex);
      return cv.wait_for(lock, std::chrono::seconds(5), [this, count]() -> bool { return discoveryRequests >= count; });
    }

    auto waitForWaiters(int count) -> bool
    {
      std::unique_lock lock(mutex);
      return cv.wait_for(lock, std::chrono::seconds(5), [this, count]() -> bool { return waitersStarted >= count; });
    }

    auto openDiscovery() -> void
    {
      {
        const std::scoped_lock lock(mutex);
        releaseDiscovery = true;
      }
      cv.notify_all();
    }
  };

  auto state = std::make_shared<GateState>();
  auth::OAuthResourceAuthorizationOptions options;
  options.mcpEndpointUrl = std::string(kEndpoint);
  options.client = secretClient();
  options.client.issuer = std::string(kIssuer);
  options.discoveryDnsResolver = publicResolver();
  options.clock = []() -> std::chrono::system_clock::time_point { return kNow; };
  options.discoveryHttpFetcher = [state](const auth::DiscoveryHttpRequest &) -> auth::DiscoveryHttpResponse
  {
    std::unique_lock lock(state->mutex);
    ++state->discoveryRequests;
    state->cv.notify_all();
    state->cv.wait(lock, [state]() -> bool { return state->releaseDiscovery; });
    auth::DiscoveryHttpResponse notFound;
    notFound.statusCode = 404;
    return notFound;
  };
  options.tokenHttpExecutor = [state](const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse
  {
    const std::scoped_lock lock(state->mutex);
    ++state->tokenRequests;
    return jsonResponse(500, R"({"error":"server_error"})");
  };

  const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));
  auth::AccessTokenRejection rejection;
  rejection.wwwAuthenticate = {std::string(kChallenge)};

  auto runDiscovery = [provider, rejection, state](bool signalWaiter) -> auth::AuthorizationDiscoveryErrorCode
  {
    if (signalWaiter)
    {
      {
        const std::scoped_lock lock(state->mutex);
        ++state->waitersStarted;
      }
      state->cv.notify_all();
    }

    try
    {
      provider->handleUnauthorized(rejection);
    }
    catch (const auth::AuthorizationDiscoveryError &error)
    {
      return error.code();
    }

    return auth::AuthorizationDiscoveryErrorCode::kInvalidInput;
  };

  std::future<auth::AuthorizationDiscoveryErrorCode> leader = std::async(std::launch::async, runDiscovery, false);
  REQUIRE(state->waitForDiscovery(1));

  std::future<auth::AuthorizationDiscoveryErrorCode> waiter1 = std::async(std::launch::async, runDiscovery, true);
  std::future<auth::AuthorizationDiscoveryErrorCode> waiter2 = std::async(std::launch::async, runDiscovery, true);
  REQUIRE(state->waitForWaiters(2));
  REQUIRE(waiter1.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
  REQUIRE(waiter2.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);

  state->openDiscovery();
  REQUIRE(leader.get() == auth::AuthorizationDiscoveryErrorCode::kNotFound);
  REQUIRE(waiter1.get() == auth::AuthorizationDiscoveryErrorCode::kNotFound);
  REQUIRE(waiter2.get() == auth::AuthorizationDiscoveryErrorCode::kNotFound);

  const std::scoped_lock lock(state->mutex);
  REQUIRE(state->discoveryRequests == 1);
  REQUIRE(state->tokenRequests == 0);
}

TEST_CASE("OCC-01/02: callbacks re-entering the authorization session never deadlock on AB-BA lock inversion", "[auth][oauth][occ][OCC-P-352]")
{
  struct ReentryState
  {
    std::mutex mutex;
    std::shared_ptr<auth::OAuthClientCredentialsProvider> provider;
    bool reenteredDiscovery = false;
    bool reenteredToken = false;
    std::string observedIssuerInDiscovery;
    std::string observedIssuerInToken;
    std::optional<std::string> observedContextInToken;
  };

  auto state = std::make_shared<ReentryState>();
  auth::OAuthResourceAuthorizationOptions options;
  options.mcpEndpointUrl = std::string(kEndpoint);
  options.client = secretClient();
  options.client.issuer = std::string(kIssuer);
  options.discoveryDnsResolver = publicResolver();
  options.clock = []() -> std::chrono::system_clock::time_point { return kNow; };
  options.discoveryHttpFetcher = [state](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
  {
    std::shared_ptr<auth::OAuthClientCredentialsProvider> current;
    bool shouldReenter = false;
    {
      const std::scoped_lock lock(state->mutex);
      current = state->provider;
      if (!state->reenteredDiscovery)
      {
        state->reenteredDiscovery = true;
        shouldReenter = true;
      }
    }

    if (shouldReenter && current != nullptr)
    {
      const std::string issuer = current->authorizationServerIssuer();
      static_cast<void>(current->authorizationContext());
      const std::scoped_lock lock(state->mutex);
      state->observedIssuerInDiscovery = issuer;
    }

    auth::DiscoveryHttpResponse response;
    response.statusCode = 200;
    if (request.url == kPrmPathUrl)
    {
      response.body = protectedResourceMetadata(kEndpoint, kIssuer);
    }
    else if (request.url == kAsMetadataUrl)
    {
      response.body = authorizationServerMetadata(kIssuer, R"(["client_secret_basic"])");
    }
    else
    {
      response.statusCode = 404;
    }

    return response;
  };
  options.tokenHttpExecutor = [state](const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse
  {
    std::shared_ptr<auth::OAuthClientCredentialsProvider> current;
    bool shouldReenter = false;
    {
      const std::scoped_lock lock(state->mutex);
      current = state->provider;
      if (!state->reenteredToken)
      {
        state->reenteredToken = true;
        shouldReenter = true;
      }
    }

    if (shouldReenter && current != nullptr)
    {
      const std::string issuer = current->authorizationServerIssuer();
      const std::optional<std::string> context = current->authorizationContext();
      auth::AccessTokenRejection nestedRejection;
      nestedRejection.wwwAuthenticate = {std::string(kChallenge)};
      // Re-entering handleUnauthorized() from inside an in-flight token request triggers the
      // classic AB-BA inversion if either mutex is held across callbacks.
      current->handleUnauthorized(nestedRejection);
      const std::scoped_lock lock(state->mutex);
      state->observedIssuerInToken = issuer;
      state->observedContextInToken = context;
    }

    return jsonResponse(200, R"({"access_token":"reentrant-tok-1","token_type":"Bearer","expires_in":3600})");
  };

  auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));
  {
    const std::scoped_lock lock(state->mutex);
    state->provider = provider;
  }

  auto resultToken = std::make_shared<std::optional<std::string>>();
  const std::optional<std::exception_ptr> outcome = runWithin(
    [provider, resultToken]() -> void
    {
      auth::AccessTokenRejection rejection;
      rejection.wwwAuthenticate = {std::string(kChallenge)};
      provider->handleUnauthorized(rejection);
      *resultToken = provider->accessToken();
    },
    std::chrono::seconds(5));

  // Clear cyclic shared_ptr reference from state before asserting.
  {
    const std::scoped_lock lock(state->mutex);
    state->provider.reset();
  }

  REQUIRE(outcome.has_value());
  REQUIRE(*outcome == nullptr);
  REQUIRE(*resultToken == std::optional<std::string>("reentrant-tok-1"));
  const std::scoped_lock lock(state->mutex);
  REQUIRE(state->observedIssuerInDiscovery == kIssuer);
  REQUIRE(state->observedIssuerInToken == kIssuer);
  REQUIRE(state->observedContextInToken.has_value());
}

TEST_CASE("OCC-01: explicit client authentication method none is refused even when credentials are configured", "[auth][oauth][occ][OCC-N-353]")
{
  const auto peers = makePeers(R"(["none","client_secret_basic"])");

  auth::OAuthClientAuthentication secretWithNone = secretClient();
  secretWithNone.method = auth::ClientAuthenticationMethod::kNone;
  const auto [secretCode, secretMessage] =
    captureOAuthError([&peers, &secretWithNone]() -> void { auth::OAuthClientCredentialsProvider provider(makeOptions(peers, secretWithNone)); });
  REQUIRE(secretCode == auth::OAuthClientErrorCode::kInvalidInput);
  REQUIRE_FALSE(contains(secretMessage, kClientSecret));

  const auto signer = std::make_shared<jose::PemJwsSigner>(kEcPrivateKeyPem);
  auth::OAuthClientAuthentication signerWithNone = jwtClient(signer);
  signerWithNone.method = auth::ClientAuthenticationMethod::kNone;
  const auto [signerCode, signerMessage] =
    captureOAuthError([&peers, &signerWithNone]() -> void { auth::OAuthClientCredentialsProvider provider(makeOptions(peers, signerWithNone)); });
  REQUIRE(signerCode == auth::OAuthClientErrorCode::kInvalidInput);
  REQUIRE(peers->log.empty());
  REQUIRE(peers->tokenRequests.empty());
}

TEST_CASE("OCC-02: a pre-registered secret bound to an issuer never falls back to another listed authorization server", "[auth][oauth][occ][OCC-N-354]")
{
  SECTION("explicitly pinned client secret does not fall back when pinned issuer fails discovery")
  {
    const auto peers = std::make_shared<Peers>();
    peers->documents[std::string(kPrmPathUrl)] = R"({"resource":"https://mcp.example.com/mcp","authorization_servers":["https://as-a.example.com","https://as-b.example.com"]})";
    peers->documents["https://as-b.example.com/.well-known/oauth-authorization-server"] = authorizationServerMetadata("https://as-b.example.com", R"(["client_secret_basic"])");
    peers->tokenEndpoint = issueBearerToken;

    auth::OAuthClientAuthentication client = secretClient();
    client.issuer = "https://as-a.example.com";
    auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, client);
    options.bindCredentialsOnFirstDiscovery = false;
    const auto transport = makeTransport(std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options)), mcpExecutor(peers));

    const auto [code, message] = captureDiscoveryError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
    REQUIRE(code == auth::AuthorizationDiscoveryErrorCode::kNotFound);
    REQUIRE_FALSE(contains(message, kClientSecret));
    REQUIRE(countPrefix(peers->log, "GET https://as-b.example.com") == 0U);
    REQUIRE(peers->tokenRequests.empty());
  }

  SECTION("first-discovery bound client secret never falls back to another server on a subsequent 401")
  {
    const auto peers = makePeers();
    const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(makeOptions(peers, secretClient()));
    const auto transport = makeTransport(provider, mcpExecutor(peers));
    REQUIRE(transport->send(ping()).statusCode == 200);
    REQUIRE(provider->authorizationServerIssuer() == kIssuer);

    // Later 401: PRM still lists the bound issuer first plus a second issuer, while the bound
    // issuer's metadata endpoint now returns 404. Must fail without probing or sending secrets
    // to the second issuer.
    peers->acceptedTokens.clear();
    peers->documents[std::string(kPrmPathUrl)] =
      R"({"resource":"https://mcp.example.com/mcp","authorization_servers":["https://auth.example.com","https://other-as.example.com"]})";
    peers->documents.erase(std::string(kAsMetadataUrl));
    peers->documents["https://other-as.example.com/.well-known/oauth-authorization-server"] =
      authorizationServerMetadata("https://other-as.example.com", R"(["client_secret_basic"])");

    const auto [code, message] = captureDiscoveryError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
    REQUIRE(code == auth::AuthorizationDiscoveryErrorCode::kNotFound);
    REQUIRE_FALSE(contains(message, kClientSecret));
    REQUIRE(countPrefix(peers->log, "GET https://other-as.example.com") == 0U);
    REQUIRE(countPrefix(peers->log, "POST https://other-as.example.com") == 0U);
    REQUIRE(peers->tokenRequests.size() == 1U);
    REQUIRE(provider->authorizationServerIssuer() == kIssuer);
  }
}

TEST_CASE("OCC-02: a pre-registered client secret with bindCredentialsOnFirstDiscovery never falls back to a second authorization server", "[auth][oauth][occ][OCC-N-670]")
{
  enum class FirstServerFailure : std::uint8_t
  {
    kServiceUnavailable,
    kNetworkError,
    kIssuerMismatch,
  };

  for (const FirstServerFailure failureMode : {FirstServerFailure::kServiceUnavailable, FirstServerFailure::kNetworkError, FirstServerFailure::kIssuerMismatch})
  {
    const auto peers = std::make_shared<Peers>();
    peers->documents[std::string(kPrmPathUrl)] = R"({"resource":"https://mcp.example.com/mcp","authorization_servers":["https://as-a.example.com","https://as-b.example.com"]})";
    peers->documents["https://as-b.example.com/.well-known/oauth-authorization-server"] = authorizationServerMetadata("https://as-b.example.com", R"(["client_secret_basic"])");
    peers->tokenEndpoint = issueBearerToken;

    const auto firstServerHealthy = std::make_shared<bool>(false);
    auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, secretClient());
    options.bindCredentialsOnFirstDiscovery = true;
    options.discoveryHttpFetcher = [peers, firstServerHealthy, failureMode](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
    {
      peers->log.push_back("GET " + request.url);
      if (request.url.rfind("https://as-a.example.com/", 0) == 0 && !*firstServerHealthy)
      {
        if (failureMode == FirstServerFailure::kNetworkError)
        {
          throw auth::AuthorizationDiscoveryError(auth::AuthorizationDiscoveryErrorCode::kNetworkFailure, "as-a unreachable");
        }
        auth::DiscoveryHttpResponse response;
        if (failureMode == FirstServerFailure::kServiceUnavailable)
        {
          response.statusCode = 503;
          return response;
        }
        response.statusCode = 200;
        response.headers.push_back(auth::DiscoveryHeader {"Content-Type", "application/json"});
        response.body = authorizationServerMetadata("https://wrong-issuer.example.com", R"(["client_secret_basic"])");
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

    const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));
    const auto transport = makeTransport(provider, mcpExecutor(peers));

    const auto [code, message] = captureDiscoveryError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
    const auth::AuthorizationDiscoveryErrorCode expectedCode =
      failureMode == FirstServerFailure::kNetworkError ? auth::AuthorizationDiscoveryErrorCode::kNetworkFailure : auth::AuthorizationDiscoveryErrorCode::kNotFound;
    REQUIRE(code == expectedCode);
    REQUIRE_FALSE(contains(message, kClientSecret));
    REQUIRE(countPrefix(peers->log, "GET https://as-b.example.com") == 0U);
    REQUIRE(countPrefix(peers->log, "POST https://as-b.example.com") == 0U);
    REQUIRE(peers->tokenRequests.empty());
    REQUIRE(provider->authorizationServerIssuer().empty());

    // Once the first authorization server recovers, a later attempt succeeds against it and binds to it.
    peers->documents["https://as-a.example.com/.well-known/oauth-authorization-server"] = authorizationServerMetadata("https://as-a.example.com", R"(["client_secret_basic"])");
    *firstServerHealthy = true;
    REQUIRE(transport->send(ping()).statusCode == 200);
    REQUIRE(provider->authorizationServerIssuer() == "https://as-a.example.com");
    REQUIRE(peers->tokenRequests.size() == 1U);
    REQUIRE(peers->tokenRequests.front().url == "https://as-a.example.com/token");
    REQUIRE(countPrefix(peers->log, "POST https://as-b.example.com") == 0U);
  }
}

TEST_CASE("OCC-02: an unpinned assertion-signer client never falls back to a second listed authorization server", "[auth][oauth][occ][OCC-N-671]")
{
  enum class FirstServerFailure : std::uint8_t
  {
    kServiceUnavailable,
    kNetworkError,
    kIssuerMismatch,
  };

  for (const FirstServerFailure failureMode : {FirstServerFailure::kServiceUnavailable, FirstServerFailure::kNetworkError, FirstServerFailure::kIssuerMismatch})
  {
    const auto peers = std::make_shared<Peers>();
    peers->documents[std::string(kPrmPathUrl)] =
      R"({"resource":"https://mcp.example.com/mcp","authorization_servers":["https://down-as.example.com","https://backup-as.example.com"]})";
    peers->documents["https://backup-as.example.com/.well-known/oauth-authorization-server"] =
      authorizationServerMetadata("https://backup-as.example.com", R"(["private_key_jwt"])", R"(,"token_endpoint_auth_signing_alg_values_supported":["ES256"])");
    peers->tokenEndpoint = issueBearerToken;

    const auto firstServerHealthy = std::make_shared<bool>(false);
    const auto signer = std::make_shared<jose::PemJwsSigner>(kEcPrivateKeyPem);
    auth::OAuthResourceAuthorizationOptions options = makeOptions(peers, jwtClient(signer));
    options.bindCredentialsOnFirstDiscovery = false;
    options.discoveryHttpFetcher = [peers, firstServerHealthy, failureMode](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
    {
      peers->log.push_back("GET " + request.url);
      if (request.url.rfind("https://down-as.example.com/", 0) == 0 && !*firstServerHealthy)
      {
        if (failureMode == FirstServerFailure::kNetworkError)
        {
          throw auth::AuthorizationDiscoveryError(auth::AuthorizationDiscoveryErrorCode::kNetworkFailure, "down-as unreachable");
        }
        auth::DiscoveryHttpResponse response;
        if (failureMode == FirstServerFailure::kServiceUnavailable)
        {
          response.statusCode = 503;
          return response;
        }
        response.statusCode = 200;
        response.headers.push_back(auth::DiscoveryHeader {"Content-Type", "application/json"});
        response.body =
          authorizationServerMetadata("https://wrong-issuer.example.com", R"(["private_key_jwt"])", R"(,"token_endpoint_auth_signing_alg_values_supported":["ES256"])");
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

    const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));
    const auto transport = makeTransport(provider, mcpExecutor(peers));

    const auto [code, message] = captureDiscoveryError([&transport]() -> void { static_cast<void>(transport->send(ping())); });
    const auth::AuthorizationDiscoveryErrorCode expectedCode =
      failureMode == FirstServerFailure::kNetworkError ? auth::AuthorizationDiscoveryErrorCode::kNetworkFailure : auth::AuthorizationDiscoveryErrorCode::kNotFound;
    REQUIRE(code == expectedCode);
    REQUIRE(countPrefix(peers->log, "GET https://backup-as.example.com") == 0U);
    REQUIRE(countPrefix(peers->log, "POST https://backup-as.example.com") == 0U);
    REQUIRE(peers->tokenRequests.empty());
    REQUIRE(provider->authorizationServerIssuer().empty());

    peers->documents["https://down-as.example.com/.well-known/oauth-authorization-server"] =
      authorizationServerMetadata("https://down-as.example.com", R"(["private_key_jwt"])", R"(,"token_endpoint_auth_signing_alg_values_supported":["ES256"])");
    *firstServerHealthy = true;
    REQUIRE(transport->send(ping()).statusCode == 200);
    REQUIRE(provider->authorizationServerIssuer() == "https://down-as.example.com");
    REQUIRE(peers->tokenRequests.size() == 1U);
    REQUIRE(peers->tokenRequests.front().url == "https://down-as.example.com/token");
    REQUIRE(countPrefix(peers->log, "POST https://backup-as.example.com") == 0U);
  }
}

TEST_CASE("OCC-02: concurrent failed discovery waiters each receive an independent AuthorizationDiscoveryError instance", "[auth][oauth][occ][OCC-N-683]")
{
  struct SyncState
  {
    std::mutex mutex;
    std::condition_variable cv;
    int discoveryCalls = 0;
    int waitersStarted = 0;
    int insideCatch = 0;
    bool releaseDiscovery = false;
    bool releaseCatch = false;

    auto waitForDiscovery() -> bool
    {
      std::unique_lock lock(mutex);
      return cv.wait_for(lock, std::chrono::seconds(5), [this]() -> bool { return discoveryCalls >= 1; });
    }

    auto waitForWaiters() -> bool
    {
      std::unique_lock lock(mutex);
      return cv.wait_for(lock, std::chrono::seconds(5), [this]() -> bool { return waitersStarted >= 2; });
    }
  };

  const auto state = std::make_shared<SyncState>();
  auth::OAuthResourceAuthorizationOptions options;
  options.mcpEndpointUrl = std::string(kEndpoint);
  options.client = secretClient();
  options.client.issuer = std::string(kIssuer);
  options.discoveryDnsResolver = publicResolver();
  options.discoveryHttpFetcher = [state](const auth::DiscoveryHttpRequest &) -> auth::DiscoveryHttpResponse
  {
    std::unique_lock lock(state->mutex);
    ++state->discoveryCalls;
    state->cv.notify_all();
    state->cv.wait_for(lock, std::chrono::seconds(5), [state]() -> bool { return state->releaseDiscovery; });
    auth::DiscoveryHttpResponse notFound;
    notFound.statusCode = 404;
    return notFound;
  };
  options.tokenHttpExecutor = [](const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse { return jsonResponse(500, R"({"error":"server_error"})"); };

  const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));
  auth::AccessTokenRejection rejection;
  rejection.wwwAuthenticate = {std::string(kChallenge)};

  struct CatchObservation
  {
    auth::AuthorizationDiscoveryErrorCode code = auth::AuthorizationDiscoveryErrorCode::kInvalidInput;
    std::uintptr_t address = 0;
  };

  auto runOnce = [provider, rejection, state](bool isWaiter) -> CatchObservation
  {
    if (isWaiter)
    {
      {
        const std::scoped_lock lock(state->mutex);
        ++state->waitersStarted;
      }
      state->cv.notify_all();
    }

    try
    {
      provider->handleUnauthorized(rejection);
    }
    catch (const auth::AuthorizationDiscoveryError &error)
    {
      CatchObservation observed;
      observed.code = error.code();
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

  std::future<CatchObservation> leader = std::async(std::launch::async, runOnce, false);
  REQUIRE(state->waitForDiscovery());
  std::future<CatchObservation> waiter1 = std::async(std::launch::async, runOnce, true);
  std::future<CatchObservation> waiter2 = std::async(std::launch::async, runOnce, true);
  REQUIRE(state->waitForWaiters());

  {
    const std::scoped_lock lock(state->mutex);
    state->releaseDiscovery = true;
  }
  state->cv.notify_all();

  const CatchObservation o0 = leader.get();
  const CatchObservation o1 = waiter1.get();
  const CatchObservation o2 = waiter2.get();

  REQUIRE(o0.code == auth::AuthorizationDiscoveryErrorCode::kNotFound);
  REQUIRE(o1.code == auth::AuthorizationDiscoveryErrorCode::kNotFound);
  REQUIRE(o2.code == auth::AuthorizationDiscoveryErrorCode::kNotFound);
  REQUIRE(o0.address != 0U);
  REQUIRE(o0.address != o1.address);
  REQUIRE(o0.address != o2.address);
  REQUIRE(o1.address != o2.address);
}

TEST_CASE("OCC-01: built-in token executor connects to an allowed address of a dual-homed host in one DNS lookup", "[auth][oauth][occ][OCC-P-681]")
{
  http::HttpServerOptions serverOptions;
  serverOptions.endpoint.bindAddress = "127.0.0.1";
  serverOptions.endpoint.port = 0;
  http::HttpServerRuntime server(serverOptions);
  const auto tokenHits = std::make_shared<std::atomic<int>>(0);
  server.setRequestHandler(
    [tokenHits](const http::ServerRequest &request) -> http::ServerResponse
    {
      http::ServerResponse response;
      http::setHeader(response.headers, http::kHeaderContentType, "application/json");
      if (request.path == "/token")
      {
        tokenHits->fetch_add(1);
        response.statusCode = 200;
        response.body = R"({"access_token":"dual-homed-token","token_type":"Bearer","expires_in":3600})";
        return response;
      }
      response.statusCode = 404;
      return response;
    });
  server.start();
  struct StopGuard
  {
    http::HttpServerRuntime *target;
    ~StopGuard() noexcept { target->stop(); }
  };
  const StopGuard stopGuard {&server};

  const std::string origin = "http://localhost:" + std::to_string(server.localPort());
  const std::string endpointUrl = origin + "/mcp";
  const std::string prmUrl = origin + "/.well-known/oauth-protected-resource/mcp";
  const std::string asMetadataUrl = origin + "/.well-known/oauth-authorization-server";
  const std::string tokenUrl = origin + "/token";

  const auto peers = std::make_shared<Peers>();
  peers->challenge = {R"(Bearer resource_metadata=")" + prmUrl + R"(")"};
  peers->documents[prmUrl] = protectedResourceMetadata(endpointUrl, origin);
  peers->documents[asMetadataUrl] = authorizationServerMetadata(origin, R"(["client_secret_basic"])");
  peers->acceptedTokens.push_back("dual-homed-token");

  const auto tokenDnsCalls = std::make_shared<std::atomic<int>>(0);
  auth::OAuthResourceAuthorizationOptions options;
  options.mcpEndpointUrl = endpointUrl;
  options.client = secretClient();
  options.client.issuer = origin;
  options.discoveryHttpFetcher = discoveryFetcher(peers);
  options.discoverySecurityPolicy.allowLoopbackHttp = true;
  options.tokenEndpointSecurityPolicy.allowLoopbackHttp = true;
  options.tokenEndpointSecurityPolicy.dnsResolver = [tokenDnsCalls](std::string_view) -> std::vector<std::string>
  {
    tokenDnsCalls->fetch_add(1);
    return {"10.255.255.1", "169.254.169.254", "127.0.0.1"};
  };
  options.clock = []() -> std::chrono::system_clock::time_point { return kNow; };

  http::StreamableHttpClientOptions transportOptions;
  transportOptions.endpointUrl = endpointUrl;
  transportOptions.accessTokenProvider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));
  transportOptions.enableGetListen = false;
  const auto transport = std::make_unique<http::StreamableHttpClient>(std::move(transportOptions), mcpExecutor(peers));

  REQUIRE(transport->send(ping()).statusCode == 200);
  REQUIRE(tokenHits->load() == 1);
  REQUIRE(tokenDnsCalls->load() == 1);
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
