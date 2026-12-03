#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/util/all.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)

namespace
{

namespace mcp_http = mcp::transport::http;

auto makeHeaderedRequest(mcp_http::ServerRequestMethod method,
                         std::string path,
                         std::optional<std::string_view> body = std::nullopt,
                         std::optional<std::string_view> sessionId = std::nullopt,
                         std::optional<std::string_view> lastEventId = std::nullopt,
                         std::optional<std::string_view> authorization = std::nullopt,
                         std::optional<std::string_view> contentType = std::optional<std::string_view> {"application/json"}) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = method;
  request.path = std::move(path);

  if (body.has_value())
  {
    request.body = std::string(*body);

    if (contentType.has_value())
    {
      mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, std::string(*contentType));
    }
  }

  if (sessionId.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpSessionId, std::string(*sessionId));
  }

  if (lastEventId.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderLastEventId, std::string(*lastEventId));
  }

  if (authorization.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderAuthorization, std::string(*authorization));
  }

  return request;
}

auto makeRequestBody(std::int64_t id, std::string method) -> std::string
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::move(method);
  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {request});
}

auto makeNotificationBody(std::string method) -> std::string
{
  mcp::jsonrpc::Notification notification;
  notification.method = std::move(method);
  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {notification});
}

auto messageFromSseEvent(const mcp::http::sse::Event &event) -> mcp::jsonrpc::Message
{
  return mcp::jsonrpc::parseMessage(event.data);
}

auto lastEventId(const std::vector<mcp::http::sse::Event> &events) -> std::optional<std::string>
{
  for (auto it = events.rbegin(); it != events.rend(); ++it)
  {
    if (it->id.has_value())
    {
      return it->id;
    }
  }

  return std::nullopt;
}

/// Builds a stateless ("modern") request body whose params carry `_meta` with
/// the io.modelcontextprotocol/* protocol fields.
auto makeModernRequestBody(std::int64_t id,
                           std::string method,
                           std::string_view protocolVersion = mcp::sdk::kProtocolVersion20260728,
                           bool includeClientCapabilities = true,
                           bool includeMeta = true) -> std::string
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::move(method);

  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  if (includeMeta)
  {
    mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
    meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(protocolVersion);
    if (includeClientCapabilities)
    {
      meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();
    }

    params["_meta"] = std::move(meta);
  }

  if (request.method == "subscriptions/listen")
  {
    params["notifications"] = mcp::jsonrpc::JsonValue::object();
  }

  request.params = std::move(params);
  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {request});
}

/// Builds a POST request carrying the modern MCP-Protocol-Version header and,
/// optionally, routing headers (Mcp-Method) required by the modern revision.
auto makeModernRequest(std::string body,
                       std::optional<std::string_view> protocolVersion = std::string_view(mcp::sdk::kProtocolVersion20260728),
                       std::optional<std::string_view> sessionId = std::nullopt,
                       std::optional<std::string_view> mcpMethod = std::nullopt,
                       std::optional<std::string_view> mcpName = std::nullopt) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request = makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body, sessionId);

  if (protocolVersion.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(*protocolVersion));
  }

  if (mcpMethod.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpMethod, std::string(*mcpMethod));
  }

  if (mcpName.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpName, std::string(*mcpName));
  }

  return request;
}

/// Builds a schema-valid legacy initialize body (InitializeRequest requires
/// params.protocolVersion, params.capabilities, and params.clientInfo).
auto makeLegacyInitializeBody(std::int64_t id) -> std::string
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = "initialize";

  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  params["capabilities"] = mcp::jsonrpc::JsonValue::object();
  mcp::jsonrpc::JsonValue clientInfo = mcp::jsonrpc::JsonValue::object();
  clientInfo["name"] = "test-client";
  clientInfo["version"] = "1.0.0";
  params["clientInfo"] = std::move(clientInfo);
  request.params = std::move(params);

  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {request});
}

/// Builds a schema-valid initialize body that additionally carries the modern
/// `_meta` protocol fields: the request is a well-formed legacy initialize
/// that declares a stateless revision, exercising the transport's modern-era
/// rejection (initialize is not a modern method) rather than the schema.
auto makeModernInitializeBody(std::int64_t id) -> std::string
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = "initialize";

  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  params["capabilities"] = mcp::jsonrpc::JsonValue::object();
  mcp::jsonrpc::JsonValue clientInfo = mcp::jsonrpc::JsonValue::object();
  clientInfo["name"] = "test-client";
  clientInfo["version"] = "1.0.0";
  params["clientInfo"] = std::move(clientInfo);

  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();
  params["_meta"] = std::move(meta);

  request.params = std::move(params);
  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {request});
}

/// Parses an ErrorResponse out of an HTTP response body, failing the test when
/// the status code or body is wrong. Returns by value: the parsed Message is
/// local and must not outlive the call.
auto requireErrorResponse(const mcp_http::ServerResponse &response, std::uint16_t expectedStatus = mcp_http::detail::kHttpStatusBadRequest) -> mcp::jsonrpc::ErrorResponse
{
  REQUIRE(response.statusCode == expectedStatus);
  const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(response.body);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(message));
  return std::get<mcp::jsonrpc::ErrorResponse>(message);
}

class TestTokenVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  struct Rule
  {
    mcp::auth::OAuthTokenVerificationStatus status = mcp::auth::OAuthTokenVerificationStatus::kInvalidToken;
    bool audienceBound = false;
    std::string taskIsolationKey;
    std::vector<std::string> grantedScopes;
  };

  auto setRule(std::string token, Rule rule) -> void { rules_[std::move(token)] = std::move(rule); }

  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest &request) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    const auto rule = rules_.find(request.bearerToken);
    if (rule == rules_.end())
    {
      return {};
    }

    mcp::auth::OAuthTokenVerificationResult result;
    result.status = rule->second.status;
    result.audienceBound = rule->second.audienceBound;
    result.authorizationContext.taskIsolationKey = rule->second.taskIsolationKey;
    result.authorizationContext.grantedScopes.values = rule->second.grantedScopes;
    return result;
  }

private:
  std::unordered_map<std::string, Rule> rules_;
};

template <typename Verifier>
auto makeAuthorizationOptions(std::shared_ptr<Verifier> verifier, std::string endpointResource = "https://mcp.example.com/mcp")
  -> mcp::auth::OAuthServerAuthorizationOptions
{
  mcp::auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = std::move(verifier);
  authorization.protectedResourceMetadata.resource = std::move(endpointResource);
  authorization.protectedResourceMetadata.authorizationServers = {"https://auth.example.com"};
  authorization.protectedResourceMetadata.scopesSupported.values = {"mcp:read", "mcp:write"};
  authorization.defaultRequiredScopes.values = {"mcp:read"};
  return authorization;
}

auto requireChallengeContains(const mcp_http::ServerResponse &response, std::string_view fragment) -> void
{
  const auto challenge = mcp_http::getHeader(response.headers, mcp_http::kHeaderWwwAuthenticate);
  REQUIRE(challenge.has_value());
  REQUIRE(challenge->find(fragment) != std::string::npos);
}

/// Verifier that records the thread running verifyToken() so tests can pin
/// down where bearer-token verification executes.
class RecordingTokenVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  bool throwOnVerify = false;
  mutable std::thread::id verificationThreadId {};

  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest & /*request*/) const
    -> mcp::auth::OAuthTokenVerificationResult override
  {
    verificationThreadId = std::this_thread::get_id();
    if (throwOnVerify)
    {
      throw std::runtime_error("verifier exploded");
    }

    mcp::auth::OAuthTokenVerificationResult result;
    result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
    result.audienceBound = true;
    result.authorizationContext.taskIsolationKey = "principal-a";
    result.authorizationContext.grantedScopes.values = {"mcp:read"};
    return result;
  }
};

}  // namespace

TEST_CASE("HTTP server handles POST request with JSON response", "[transport][http][server]")
{
  mcp_http::StreamableHttpServer server;
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;

      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      response.result["ok"] = true;
      result.response = response;
      return result;
    });

  const std::string body = makeRequestBody(7, "ping");
  const mcp_http::ServerResponse response = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body));

  REQUIRE(response.statusCode == 200);
  REQUIRE(mcp_http::getHeader(response.headers, mcp_http::kHeaderContentType) == std::optional<std::string> {"application/json"});
  REQUIRE_FALSE(response.sse.has_value());

  const mcp::jsonrpc::Message responseMessage = mcp::jsonrpc::parseMessage(response.body);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(responseMessage));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(responseMessage).id == mcp::jsonrpc::RequestId {std::int64_t {7}});
}

TEST_CASE("HTTP request headers remain request-scoped across protocol revisions", "[transport][http][server][headers]")
{
  for (const std::string_view version : {mcp::sdk::kProtocolVersion20250326, mcp::sdk::kProtocolVersion20251125, mcp::sdk::kProtocolVersion20260728})
  {
    CAPTURE(version);
    auto verifier = std::make_shared<TestTokenVerifier>();
    verifier->setRule("valid-token", {mcp::auth::OAuthTokenVerificationStatus::kValid, true, "principal-a", {"mcp:read"}});
    mcp_http::StreamableHttpServerOptions options;
    options.http.requireSessionId = true;
    options.http.authorization = makeAuthorizationOptions(std::move(verifier));
    mcp_http::StreamableHttpServer server(options);
    server.setRequestHandler(
      [](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
      {
        mcp::jsonrpc::SuccessResponse response;
        response.id = request.id;
        response.result = mcp::jsonrpc::JsonValue::object();
        if (request.method == "initialize")
        {
          response.result["protocolVersion"] = (*request.params)["protocolVersion"];
          response.result["capabilities"] = mcp::jsonrpc::JsonValue::object();
          response.result["serverInfo"] = mcp::jsonrpc::JsonValue::object();
          response.result["serverInfo"]["name"] = "header-test";
          response.result["serverInfo"]["version"] = "1";
        }
        else
        {
          response.result["principal"] = context.authContext.value_or("");
          response.result["tenant"] = "";
          response.result["graph"] = "";
          for (const auto &[name, value] : context.transportHeaders)
          {
            if (name == "X-Tenant-Id")
            {
              response.result["tenant"] = value;
            }
            if (name == "X-Graph-Ids")
            {
              response.result["graph"] = value;
            }
          }
        }
        mcp_http::StreamableRequestResult result;
        result.response = std::move(response);
        return result;
      });

    const bool modern = version == mcp::sdk::kProtocolVersion20260728;
    std::optional<std::string> session;
    if (!modern)
    {
      auto init = std::get<mcp::jsonrpc::Request>(mcp::jsonrpc::parseMessage(makeLegacyInitializeBody(1)));
      (*init.params)["protocolVersion"] = std::string(version);
      auto post = makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost,
                                      "/mcp",
                                      mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {init}),
                                      std::nullopt,
                                      std::nullopt,
                                      "Bearer valid-token");
      mcp_http::setHeader(post.headers, "X-Graph-Ids", "initialize-only");
      const auto initialized = server.handleRequest(post);
      REQUIRE(initialized.statusCode == 200);
      session = mcp_http::getHeader(initialized.headers, mcp_http::kHeaderMcpSessionId);
      REQUIRE(session.has_value());
    }

    std::int64_t id = 2;
    for (const std::string_view method : {"tools/call", "resources/read"})
    {
      for (const std::string_view graph : {"graph-a", "graph-b", ""})
      {
        mcp::jsonrpc::Request message;
        message.id = id++;
        message.method = std::string(method);
        message.params = mcp::jsonrpc::JsonValue::object();
        const std::string name = method == "tools/call" ? "echo" : "resource://test";
        (*message.params)[method == "tools/call" ? "name" : "uri"] = name;
        if (method == "tools/call")
        {
          (*message.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
        }
        if (modern)
        {
          (*message.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
          (*message.params)["_meta"]["io.modelcontextprotocol/protocolVersion"] = std::string(version);
          (*message.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"] = mcp::jsonrpc::JsonValue::object();
        }
        auto post = makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost,
                                        "/mcp",
                                        mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {message}),
                                        session.has_value() ? std::optional<std::string_view> {*session} : std::nullopt,
                                        std::nullopt,
                                        "Bearer valid-token");
        mcp_http::setHeader(post.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(version));
        mcp_http::setHeader(post.headers, "X-Tenant-Id", "tenant-a");
        if (!graph.empty())
        {
          mcp_http::setHeader(post.headers, "X-Graph-Ids", std::string(graph));
        }
        if (modern)
        {
          mcp_http::setHeader(post.headers, mcp_http::kHeaderMcpMethod, std::string(method));
          mcp_http::setHeader(post.headers, mcp_http::kHeaderMcpName, name);
        }
        const auto response = server.handleRequest(post);
        REQUIRE(response.statusCode == 200);
        const auto parsed = mcp::jsonrpc::parseMessage(response.body);
        REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(parsed));
        const auto &result = std::get<mcp::jsonrpc::SuccessResponse>(parsed).result;
        REQUIRE(result.at("principal").as<std::string>() == "principal-a");
        REQUIRE(result.at("tenant").as<std::string>() == "tenant-a");
        REQUIRE(result.at("graph").as<std::string>() == graph);
      }
    }
  }
}

TEST_CASE("HTTP server handles POST request with SSE pre-response messages", "[transport][http][server]")
{
  mcp_http::StreamableHttpServer server;
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.useSse = true;

      mcp::jsonrpc::Notification progress;
      progress.method = "notifications/initialized";
      result.preResponseMessages.push_back(mcp::jsonrpc::Message {progress});

      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      response.result["done"] = true;
      result.response = response;
      return result;
    });

  const std::string body = makeRequestBody(42, "longRunning");
  const mcp_http::ServerResponse response = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body));

  REQUIRE(response.statusCode == 200);
  REQUIRE(mcp_http::getHeader(response.headers, mcp_http::kHeaderContentType) == std::optional<std::string> {"text/event-stream"});
  REQUIRE(response.sse.has_value());
  REQUIRE(response.sse->terminateStream);
  REQUIRE(response.sse->events.size() == 3);

  const mcp::http::sse::Event &priming = response.sse->events[0];
  REQUIRE(priming.id.has_value());
  REQUIRE(priming.data.empty());
  REQUIRE(mcp::http::sse::parseEventId(*priming.id).has_value());

  const mcp::jsonrpc::Message progressMessage = messageFromSseEvent(response.sse->events[1]);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Notification>(progressMessage));
  REQUIRE(std::get<mcp::jsonrpc::Notification>(progressMessage).method == "notifications/initialized");

  const mcp::jsonrpc::Message finalMessage = messageFromSseEvent(response.sse->events[2]);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(finalMessage));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(finalMessage).id == mcp::jsonrpc::RequestId {std::int64_t {42}});
}

TEST_CASE("HTTP server accepts POST notifications and responses with 202", "[transport][http][server]")
{
  mcp_http::StreamableHttpServer server;

  SECTION("Notification")
  {
    const std::string body = makeNotificationBody("notifications/initialized");
    const mcp_http::ServerResponse response = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body));
    REQUIRE(response.statusCode == 202);
    REQUIRE(response.body.empty());
  }

  SECTION("Response")
  {
    mcp::jsonrpc::SuccessResponse success;
    success.id = std::int64_t {3};
    success.result = mcp::jsonrpc::JsonValue::object();
    success.result["ok"] = true;

    const std::string body = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {success});
    const mcp_http::ServerResponse response = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body));
    REQUIRE(response.statusCode == 202);
    REQUIRE(response.body.empty());
  }
}

TEST_CASE("HTTP server GET stream carries server-initiated notifications", "[transport][http][server]")
{
  mcp_http::StreamableHttpServer server;

  const mcp_http::ServerResponse openResponse = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp"));
  REQUIRE(openResponse.statusCode == 200);
  REQUIRE(openResponse.sse.has_value());
  REQUIRE(openResponse.sse->events.size() == 1);

  const std::string primingEventId = *openResponse.sse->events.front().id;

  mcp::jsonrpc::Notification outbound;
  outbound.method = "notifications/initialized";
  REQUIRE(server.enqueueServerMessage(mcp::jsonrpc::Message {outbound}));

  const mcp_http::ServerResponse replayResponse =
    server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, std::nullopt, primingEventId));

  REQUIRE(replayResponse.statusCode == 200);
  REQUIRE(replayResponse.sse.has_value());
  REQUIRE(replayResponse.sse->events.size() == 1);

  const mcp::jsonrpc::Message replayedMessage = messageFromSseEvent(replayResponse.sse->events.front());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Notification>(replayedMessage));
  REQUIRE(std::get<mcp::jsonrpc::Notification>(replayedMessage).method == "notifications/initialized");
}

TEST_CASE("HTTP server Last-Event-ID replay is stream-local", "[transport][http][server]")
{
  mcp_http::StreamableHttpServer server;

  const mcp_http::ServerResponse streamA = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp"));
  const mcp_http::ServerResponse streamB = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp"));

  REQUIRE(streamA.sse.has_value());
  REQUIRE(streamB.sse.has_value());

  const std::string streamAId = *streamA.sse->events.front().id;
  const std::string streamBId = *streamB.sse->events.front().id;

  mcp::jsonrpc::Notification outbound;
  outbound.method = "notifications/initialized";
  REQUIRE(server.enqueueServerMessage(mcp::jsonrpc::Message {outbound}));

  const mcp_http::ServerResponse replayA = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, std::nullopt, streamAId));
  const mcp_http::ServerResponse replayB = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, std::nullopt, streamBId));

  REQUIRE(replayA.sse.has_value());
  REQUIRE(replayA.sse->events.size() == 1);

  const mcp::jsonrpc::Message replayed = messageFromSseEvent(replayA.sse->events.front());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Notification>(replayed));
  REQUIRE(std::get<mcp::jsonrpc::Notification>(replayed).method == "notifications/initialized");

  REQUIRE(replayB.sse.has_value());
  REQUIRE(replayB.sse->events.empty());
}

TEST_CASE("HTTP server Last-Event-ID resume rejects cross-stream and stale IDs", "[transport][http][server]")
{
  SECTION("Malformed Last-Event-ID is rejected with 400")
  {
    mcp_http::StreamableHttpServer server;

    const mcp_http::ServerResponse malformedResume =
      server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, std::nullopt, "not-a-valid-event-id"));

    REQUIRE(malformedResume.statusCode == 400);
    REQUIRE_FALSE(malformedResume.sse.has_value());
    REQUIRE(malformedResume.body.find("Invalid Last-Event-ID") != std::string::npos);
  }

  SECTION("Cross-stream Last-Event-ID is rejected with 404")
  {
    mcp_http::StreamableHttpServerOptions options;
    options.http.requireSessionId = true;

    mcp_http::StreamableHttpServer server(options);
    server.upsertSession("session-a", mcp_http::SessionLookupState::kActive, std::string(mcp::kLatestProtocolVersion));
    server.upsertSession("session-b", mcp_http::SessionLookupState::kActive, std::string(mcp::kLatestProtocolVersion));

    const mcp_http::ServerResponse streamA = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, "session-a"));
    const mcp_http::ServerResponse streamB = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, "session-b"));

    REQUIRE(streamA.statusCode == 200);
    REQUIRE(streamA.sse.has_value());
    REQUIRE(streamA.sse->events.size() == 1);
    REQUIRE(streamA.sse->events.front().id.has_value());

    REQUIRE(streamB.statusCode == 200);
    REQUIRE(streamB.sse.has_value());

    const std::string streamAEventId = *streamA.sse->events.front().id;
    const mcp_http::ServerResponse crossStreamResume =
      server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, "session-b", streamAEventId));

    REQUIRE(crossStreamResume.statusCode == 404);
    REQUIRE_FALSE(crossStreamResume.sse.has_value());
  }

  SECTION("Stale Last-Event-ID is rejected with 409")
  {
    mcp_http::StreamableHttpServerOptions options;
    options.http.limits.maxSseBufferedMessages = 1;
    options.http.requireSessionId = true;

    mcp_http::StreamableHttpServer server(options);
    server.upsertSession("session-live", mcp_http::SessionLookupState::kActive, std::string(mcp::kLatestProtocolVersion));

    const mcp_http::ServerResponse opened = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, "session-live"));
    REQUIRE(opened.statusCode == 200);
    REQUIRE(opened.sse.has_value());
    REQUIRE(opened.sse->events.size() == 1);
    REQUIRE(opened.sse->events.front().id.has_value());

    mcp::jsonrpc::Notification first;
    first.method = "notifications/first";
    REQUIRE(server.enqueueServerMessage(mcp::jsonrpc::Message {first}, "session-live"));

    mcp::jsonrpc::Notification second;
    second.method = "notifications/second";
    REQUIRE(server.enqueueServerMessage(mcp::jsonrpc::Message {second}, "session-live"));

    const std::string primingEventId = *opened.sse->events.front().id;
    const mcp_http::ServerResponse staleResume =
      server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, "session-live", primingEventId));

    REQUIRE(staleResume.statusCode == 409);
    REQUIRE_FALSE(staleResume.sse.has_value());
    REQUIRE(staleResume.body.find("retained SSE buffer window") != std::string::npos);
  }
}

TEST_CASE("HTTP server emits SSE priming event with event ID and empty data", "[transport][http][server]")
{
  mcp_http::StreamableHttpServer server;

  const mcp_http::ServerResponse response = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp"));
  REQUIRE(response.statusCode == 200);
  REQUIRE(response.sse.has_value());
  REQUIRE(response.sse->events.size() == 1);

  const mcp::http::sse::Event &priming = response.sse->events.front();
  REQUIRE(priming.id.has_value());
  REQUIRE(priming.data.empty());
  REQUIRE(mcp::http::sse::parseEventId(*priming.id).has_value());
  REQUIRE(response.body.find("data:\n\n") != std::string::npos);
}

TEST_CASE("HTTP server session termination and expiry return 404", "[transport][http][server]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.requireSessionId = true;
  options.allowDeleteSession = true;

  mcp_http::StreamableHttpServer server(options);
  server.upsertSession("session-live", mcp_http::SessionLookupState::kActive, std::string(mcp::kLatestProtocolVersion));
  server.upsertSession("session-expired", mcp_http::SessionLookupState::kExpired, std::string(mcp::kLatestProtocolVersion));

  SECTION("Expired session is not accepted")
  {
    const mcp_http::ServerResponse expired = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, "session-expired"));
    REQUIRE(expired.statusCode == 404);
  }

  SECTION("DELETE terminates session and subsequent requests are 404")
  {
    const mcp_http::ServerResponse beforeTerminate = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, "session-live"));
    REQUIRE(beforeTerminate.statusCode == 200);

    const mcp_http::ServerResponse terminated = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, "session-live"));
    REQUIRE(terminated.statusCode == 204);

    const mcp_http::ServerResponse afterTerminate = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, "session-live"));
    REQUIRE(afterTerminate.statusCode == 404);
  }
}

TEST_CASE("HTTP server returns 405 when GET SSE is disabled", "[transport][http][server]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.allowGetSse = false;

  mcp_http::StreamableHttpServer server(options);
  const mcp_http::ServerResponse response = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp"));

  REQUIRE(response.statusCode == 405);
}

TEST_CASE("HTTP server rejects POST bodies with missing or invalid Content-Type", "[transport][http][server]")
{
  mcp_http::StreamableHttpServer server;
  const std::string validRequestBody = makeRequestBody(64, "ping");

  SECTION("Missing Content-Type")
  {
    const mcp_http::ServerResponse response =
      server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", validRequestBody, std::nullopt, std::nullopt, std::nullopt, std::nullopt));
    REQUIRE(response.statusCode == 400);
    REQUIRE(response.body.find("Content-Type") != std::string::npos);
  }

  SECTION("Invalid Content-Type")
  {
    const mcp_http::ServerResponse response =
      server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", validRequestBody, std::nullopt, std::nullopt, std::nullopt, "text/plain"));
    REQUIRE(response.statusCode == 400);
    REQUIRE(response.body.find("Content-Type") != std::string::npos);
  }
}

TEST_CASE("HTTP server rejects POST bodies that are not a single JSON-RPC message", "[transport][http][server]")
{
  mcp_http::StreamableHttpServer server;

  SECTION("JSON-RPC batch array is rejected")
  {
    const mcp_http::ServerResponse response =
      server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", R"([{"jsonrpc":"2.0","id":1,"method":"ping"}])"));
    REQUIRE(response.statusCode == 400);
  }

  SECTION("Multiple JSON objects in one POST body are rejected")
  {
    const char *body = R"({"jsonrpc":"2.0","id":1,"method":"ping"}{"jsonrpc":"2.0","id":2,"method":"ping"})";
    const mcp_http::ServerResponse response = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body));
    REQUIRE(response.statusCode == 400);
  }
}

TEST_CASE("HTTP server supports disconnect and resume without cancelling request", "[transport][http][server]")
{
  mcp_http::StreamableHttpServer server;
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.useSse = true;
      result.closeSseConnection = true;
      result.retryMilliseconds = 250;

      mcp::jsonrpc::Notification inFlight;
      inFlight.method = "notifications/initialized";
      result.preResponseMessages.push_back(mcp::jsonrpc::Message {inFlight});
      return result;
    });

  const std::string requestBody = makeRequestBody(91, "delayed");
  const mcp_http::ServerResponse firstChunk = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", requestBody));

  REQUIRE(firstChunk.statusCode == 200);
  REQUIRE(firstChunk.sse.has_value());
  REQUIRE_FALSE(firstChunk.sse->terminateStream);
  REQUIRE(firstChunk.body.find("retry: 250") != std::string::npos);

  const std::optional<std::string> cursor = lastEventId(firstChunk.sse->events);
  REQUIRE(cursor.has_value());

  mcp::jsonrpc::SuccessResponse lateResponse;
  lateResponse.id = std::int64_t {91};
  lateResponse.result = mcp::jsonrpc::JsonValue::object();
  lateResponse.result["completed"] = true;
  REQUIRE(server.enqueueServerMessage(mcp::jsonrpc::Message {lateResponse}));

  const mcp_http::ServerResponse resumed = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, std::nullopt, *cursor));

  REQUIRE(resumed.statusCode == 200);
  REQUIRE(resumed.sse.has_value());
  REQUIRE(resumed.sse->terminateStream);
  REQUIRE(resumed.sse->events.size() == 1);

  const mcp::jsonrpc::Message responseMessage = messageFromSseEvent(resumed.sse->events.front());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(responseMessage));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(responseMessage).id == mcp::jsonrpc::RequestId {std::int64_t {91}});
}

TEST_CASE("HTTP server returns 401 with OAuth challenge for missing or invalid bearer token", "[transport][http][server][auth]")
{
  auto verifier = std::make_shared<TestTokenVerifier>();
  verifier->setRule("valid-token",
                    {
                      mcp::auth::OAuthTokenVerificationStatus::kValid,
                      true,
                      "principal-a",
                      {"mcp:read"},
                    });

  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = makeAuthorizationOptions(std::move(verifier));

  mcp_http::StreamableHttpServer server(options);
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      response.result["ok"] = true;
      result.response = response;
      return result;
    });

  const std::string body = makeRequestBody(71, "ping");

  SECTION("Missing Authorization header")
  {
    const mcp_http::ServerResponse response = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body));
    REQUIRE(response.statusCode == 401);
    requireChallengeContains(response, "Bearer resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/mcp\"");
    requireChallengeContains(response, "scope=\"mcp:read\"");
  }

  SECTION("Unknown bearer token")
  {
    const mcp_http::ServerResponse response =
      server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body, std::nullopt, std::nullopt, "Bearer unknown-token"));
    REQUIRE(response.statusCode == 401);
    requireChallengeContains(response, "Bearer resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/mcp\"");
    requireChallengeContains(response, "scope=\"mcp:read\"");
  }
}

TEST_CASE("HTTP server returns 403 with insufficient_scope challenge", "[transport][http][server][auth]")
{
  auto verifier = std::make_shared<TestTokenVerifier>();
  verifier->setRule("token-read",
                    {
                      mcp::auth::OAuthTokenVerificationStatus::kValid,
                      true,
                      "principal-read",
                      {"mcp:read"},
                    });

  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = makeAuthorizationOptions(std::move(verifier));
  options.http.authorization->requiredScopesResolver = [](const mcp::auth::OAuthAuthorizationRequestContext &) -> mcp::auth::OAuthScopeSet
  {
    mcp::auth::OAuthScopeSet requiredScopes;
    requiredScopes.values = {"mcp:read", "mcp:write"};
    return requiredScopes;
  };

  mcp_http::StreamableHttpServer server(options);
  const std::string body = makeRequestBody(72, "ping");

  const mcp_http::ServerResponse response =
    server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body, std::nullopt, std::nullopt, "Bearer token-read"));

  REQUIRE(response.statusCode == 403);
  requireChallengeContains(response, "Bearer error=\"insufficient_scope\"");
  requireChallengeContains(response, "scope=\"mcp:read mcp:write\"");
  requireChallengeContains(response, "resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/mcp\"");
}

TEST_CASE("HTTP server rejects tokens without audience binding", "[transport][http][server][auth]")
{
  auto verifier = std::make_shared<TestTokenVerifier>();
  verifier->setRule("token-no-audience",
                    {
                      mcp::auth::OAuthTokenVerificationStatus::kValid,
                      false,
                      "principal-a",
                      {"mcp:read"},
                    });

  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = makeAuthorizationOptions(std::move(verifier));

  mcp_http::StreamableHttpServer server(options);
  const std::string body = makeRequestBody(73, "ping");

  const mcp_http::ServerResponse response =
    server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body, std::nullopt, std::nullopt, "Bearer token-no-audience"));

  REQUIRE(response.statusCode == 401);
  requireChallengeContains(response, "resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/mcp\"");
}

TEST_CASE("HTTP server verifies bearer tokens inline when no verification executor is configured", "[transport][http][server][auth]")
{
  auto verifier = std::make_shared<RecordingTokenVerifier>();

  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = makeAuthorizationOptions(verifier);
  REQUIRE_FALSE(options.http.authorization->tokenVerificationExecutor);

  mcp_http::StreamableHttpServer server(options);
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      response.result["ok"] = true;
      result.response = response;
      return result;
    });

  const std::string body = makeRequestBody(98, "ping");
  const mcp_http::ServerResponse response =
    server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body, std::nullopt, std::nullopt, "Bearer valid-token"));

  REQUIRE(response.statusCode == 200);
  // Historical behavior: with the executor unset, verification runs inline on
  // the thread driving the request pipeline.
  REQUIRE(verifier->verificationThreadId == std::this_thread::get_id());
}

TEST_CASE("HTTP server offloads bearer-token verification to the configured executor", "[transport][http][server][auth]")
{
  auto verifier = std::make_shared<RecordingTokenVerifier>();

  mcp::auth::OAuthServerAuthorizationOptions authorization = makeAuthorizationOptions(verifier);
  std::thread::id executorThreadId;
  authorization.tokenVerificationExecutor =
    [&executorThreadId](std::function<void()> task) -> void
    {
      std::thread runner(
        [&task, &executorThreadId]() -> void
        {
          executorThreadId = std::this_thread::get_id();
          task();
        });
      runner.join();
    };

  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = std::move(authorization);

  mcp_http::StreamableHttpServer server(options);
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      response.result["ok"] = true;
      result.response = response;
      return result;
    });

  const std::string body = makeRequestBody(99, "ping");
  const mcp_http::ServerResponse response =
    server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body, std::nullopt, std::nullopt, "Bearer valid-token"));

  REQUIRE(response.statusCode == 200);
  // The verification compute ran on the executor's thread, not the thread
  // driving the request pipeline.
  REQUIRE(verifier->verificationThreadId == executorThreadId);
  REQUIRE(verifier->verificationThreadId != std::this_thread::get_id());
}

TEST_CASE("HTTP server surfaces executor-thread verifier failures as 401 challenge", "[transport][http][server][auth]")
{
  auto verifier = std::make_shared<RecordingTokenVerifier>();
  verifier->throwOnVerify = true;

  mcp::auth::OAuthServerAuthorizationOptions authorization = makeAuthorizationOptions(verifier);
  std::thread::id executorThreadId;
  authorization.tokenVerificationExecutor =
    [&executorThreadId](std::function<void()> task) -> void
    {
      std::thread runner(
        [&task, &executorThreadId]() -> void
        {
          executorThreadId = std::this_thread::get_id();
          task();
        });
      runner.join();
    };

  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = std::move(authorization);

  mcp_http::StreamableHttpServer server(options);
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      response.result["ok"] = true;
      result.response = response;
      return result;
    });

  const std::string body = makeRequestBody(100, "ping");
  const mcp_http::ServerResponse response =
    server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body, std::nullopt, std::nullopt, "Bearer valid-token"));

  REQUIRE(response.statusCode == 401);
  requireChallengeContains(response, "Bearer resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/mcp\"");
  // The throwing verifier ran on the executor's thread; the exception crossed
  // the executor boundary through the packaged result.
  REQUIRE(verifier->verificationThreadId == executorThreadId);
  REQUIRE(verifier->verificationThreadId != std::this_thread::get_id());
}

TEST_CASE("HTTP server publishes OAuth protected resource metadata at root and path well-known URIs", "[transport][http][server][auth]")
{
  auto verifier = std::make_shared<TestTokenVerifier>();

  mcp_http::StreamableHttpServerOptions options;
  options.http.endpoint.path = "/public/mcp";
  options.http.authorization = makeAuthorizationOptions(std::move(verifier), "https://mcp.example.com/public/mcp");

  mcp_http::StreamableHttpServer server(options);

  const mcp_http::ServerResponse pathMetadata = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/.well-known/oauth-protected-resource/public/mcp"));
  REQUIRE(pathMetadata.statusCode == 200);

  const mcp::jsonrpc::JsonValue metadata = mcp::jsonrpc::JsonValue::parse(pathMetadata.body);
  REQUIRE(metadata["resource"].as<std::string>() == "https://mcp.example.com/public/mcp");
  REQUIRE(metadata["authorization_servers"].size() == 1);
  REQUIRE(metadata["authorization_servers"][0].as<std::string>() == "https://auth.example.com");
  REQUIRE(metadata["scopes_supported"].size() == 2);

  const mcp_http::ServerResponse rootMetadata = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/.well-known/oauth-protected-resource"));
  REQUIRE(rootMetadata.statusCode == 200);
}

TEST_CASE("HTTP authorization context binds into task isolation through RequestContext", "[transport][http][server][auth][tasks]")
{
  auto verifier = std::make_shared<TestTokenVerifier>();
  verifier->setRule("token-a",
                    {
                      mcp::auth::OAuthTokenVerificationStatus::kValid,
                      true,
                      "principal-a",
                      {"mcp:read"},
                    });
  verifier->setRule("token-b",
                    {
                      mcp::auth::OAuthTokenVerificationStatus::kValid,
                      true,
                      "principal-b",
                      {"mcp:read"},
                    });

  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = makeAuthorizationOptions(std::move(verifier));

  auto taskStore = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver taskReceiver(taskStore);

  mcp_http::StreamableHttpServer server(options);
  server.setRequestHandler(
    [&taskReceiver](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;

      if (request.method == "test/createTask")
      {
        mcp::util::TaskAugmentationRequest augmentation;
        augmentation.requested = true;
        const mcp::util::CreateTaskResult created = taskReceiver.createTask(context, augmentation);

        mcp::jsonrpc::SuccessResponse response;
        response.id = request.id;
        response.result = mcp::jsonrpc::JsonValue::object();
        response.result["taskId"] = created.task.taskId;
        result.response = response;
        return result;
      }

      if (request.method == "tasks/get")
      {
        result.response = taskReceiver.handleTasksGetRequest(context, request);
        return result;
      }

      result.response = mcp::jsonrpc::makeErrorResponse(mcp::jsonrpc::makeMethodNotFoundError(), request.id);
      return result;
    });

  mcp::jsonrpc::Request createRequest;
  createRequest.id = std::int64_t {81};
  createRequest.method = "test/createTask";
  createRequest.params = mcp::jsonrpc::JsonValue::object();
  const std::string createRequestBody = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {createRequest});

  const mcp_http::ServerResponse createResponse =
    server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", createRequestBody, std::nullopt, std::nullopt, "Bearer token-a"));
  REQUIRE(createResponse.statusCode == 200);
  const mcp::jsonrpc::Message createResponseMessage = mcp::jsonrpc::parseMessage(createResponse.body);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(createResponseMessage));
  const std::string taskId = std::get<mcp::jsonrpc::SuccessResponse>(createResponseMessage).result["taskId"].as<std::string>();

  mcp::jsonrpc::Request getRequest;
  getRequest.id = std::int64_t {82};
  getRequest.method = "tasks/get";
  getRequest.params = mcp::jsonrpc::JsonValue::object();
  (*getRequest.params)["taskId"] = taskId;
  const std::string getRequestBody = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {getRequest});

  const mcp_http::ServerResponse deniedResponse =
    server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", getRequestBody, std::nullopt, std::nullopt, "Bearer token-b"));
  REQUIRE(deniedResponse.statusCode == 200);
  const mcp::jsonrpc::Message deniedMessage = mcp::jsonrpc::parseMessage(deniedResponse.body);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(deniedMessage));
  REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(deniedMessage).error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidParams));
}

TEST_CASE("HTTP server serves stateless modern requests without sessions", "[transport][http][server][stateless]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.requireSessionId = true;

  std::optional<mcp::jsonrpc::RequestContext> seenContext;
  mcp_http::StreamableHttpServer server(options);
  server.setRequestHandler(
    [&seenContext](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      seenContext = context;
      mcp_http::StreamableRequestResult result;
      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      response.result["ok"] = true;

      if (request.method == "initialize")
      {
        response.result = mcp::jsonrpc::JsonValue::object();
        response.result["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
        response.result["capabilities"] = mcp::jsonrpc::JsonValue::object();
        response.result["serverInfo"] = mcp::jsonrpc::JsonValue::object();
        response.result["serverInfo"]["name"] = "test-server";
        response.result["serverInfo"]["version"] = "1.0.0";
      }

      result.response = response;
      return result;
    });

  // A modern request needs no session, even with requireSessionId=true.
  const std::string body = makeModernRequestBody(101, "ping");
  const mcp_http::ServerResponse response = server.handleRequest(makeModernRequest(body, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "ping"));

  REQUIRE(response.statusCode == 200);
  REQUIRE_FALSE(mcp_http::getHeader(response.headers, mcp_http::kHeaderMcpSessionId).has_value());

  const mcp::jsonrpc::Message responseMessage = mcp::jsonrpc::parseMessage(response.body);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(responseMessage));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(responseMessage).id == mcp::jsonrpc::RequestId {std::int64_t {101}});

  // Per-request metadata is parsed into the RequestContext for the stateless handler.
  REQUIRE(seenContext.has_value());
  REQUIRE(seenContext->protocolVersion == mcp::sdk::kProtocolVersion20260728);
  REQUIRE_FALSE(seenContext->sessionId.has_value());
  REQUIRE(seenContext->clientCapabilities.has_value());

  // Legacy initialize on the same server still issues a session.
  const mcp_http::ServerResponse initResponse = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeLegacyInitializeBody(102)));
  REQUIRE(initResponse.statusCode == 200);
  REQUIRE(mcp_http::getHeader(initResponse.headers, mcp_http::kHeaderMcpSessionId).has_value());
}

TEST_CASE("HTTP server ignores MCP-Session-Id on modern requests", "[transport][http][server][stateless]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.requireSessionId = true;

  mcp_http::StreamableHttpServer server(options);
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      response.result["ok"] = true;
      result.response = response;
      return result;
    });

  // A modern request carrying a session id must succeed (the header is
  // ignored per the stateless revision) and must not echo or mint one.
  const std::string body = makeModernRequestBody(103, "ping");
  const mcp_http::ServerResponse response = server.handleRequest(makeModernRequest(body, std::string_view(mcp::sdk::kProtocolVersion20260728), "some-session", "ping"));

  REQUIRE(response.statusCode == 200);
  REQUIRE_FALSE(mcp_http::getHeader(response.headers, mcp_http::kHeaderMcpSessionId).has_value());
}

TEST_CASE("HTTP server rejects unsupported modern version with -32022", "[transport][http][server][stateless]")
{
  mcp_http::StreamableHttpServer server;

  const std::string body = makeModernRequestBody(104, "ping", "2027-01-01");
  const mcp_http::ServerResponse response = server.handleRequest(makeModernRequest(body, "2027-01-01", std::nullopt, "ping"));

  const mcp::jsonrpc::ErrorResponse errorResponse = requireErrorResponse(response);
  REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kUnsupportedProtocolVersion));
  REQUIRE(errorResponse.id == mcp::jsonrpc::RequestId {std::int64_t {104}});
  REQUIRE(errorResponse.error.data.has_value());
  REQUIRE((*errorResponse.error.data)["requested"].as<std::string>() == "2027-01-01");

  // The supported list is a JSON array; membership requires element iteration.
  bool foundModern = false;
  for (const auto &supportedVersion : (*errorResponse.error.data)["supported"].array_range())
  {
    if (supportedVersion.as<std::string>() == mcp::sdk::kProtocolVersion20260728)
    {
      foundModern = true;
      break;
    }
  }

  REQUIRE(foundModern);
}

TEST_CASE("HTTP server rejects modern header/body version mismatches with -32020", "[transport][http][server][stateless]")
{
  mcp_http::StreamableHttpServer server;

  SECTION("Header and body versions differ")
  {
    const std::string body = makeModernRequestBody(105, "ping", "2025-11-25");
    const mcp_http::ServerResponse response = server.handleRequest(makeModernRequest(body, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "ping"));

    const mcp::jsonrpc::ErrorResponse errorResponse = requireErrorResponse(response);
    REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
    REQUIRE(errorResponse.id == mcp::jsonrpc::RequestId {std::int64_t {105}});
  }

  SECTION("Body carries no _meta protocolVersion")
  {
    const std::string body = makeModernRequestBody(106, "ping", mcp::sdk::kProtocolVersion20260728, true, false);
    const mcp_http::ServerResponse response = server.handleRequest(makeModernRequest(body, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "ping"));

    const mcp::jsonrpc::ErrorResponse errorResponse = requireErrorResponse(response);
    REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
  }

  SECTION("Missing MCP-Protocol-Version header with modern body")
  {
    const std::string body = makeModernRequestBody(107, "ping");
    const mcp_http::ServerResponse response = server.handleRequest(makeModernRequest(body, std::nullopt, std::nullopt, "ping"));

    const mcp::jsonrpc::ErrorResponse errorResponse = requireErrorResponse(response);
    REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
    REQUIRE(errorResponse.error.message.find("MCP-Protocol-Version") != std::string::npos);
  }
}

TEST_CASE("HTTP server rejects missing Mcp-Method header on modern requests with -32020", "[transport][http][server][stateless]")
{
  mcp_http::StreamableHttpServer server;

  const std::string body = makeModernRequestBody(108, "ping");
  const mcp_http::ServerResponse response = server.handleRequest(makeModernRequest(body, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, std::nullopt));

  const mcp::jsonrpc::ErrorResponse errorResponse = requireErrorResponse(response);
  REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
  REQUIRE(errorResponse.error.message.find("Mcp-Method") != std::string::npos);
}

TEST_CASE("HTTP server rejects modern initialize requests", "[transport][http][server][stateless]")
{
  mcp_http::StreamableHttpServer server;

  // Schema-valid initialize (legacy params) that declares a stateless
  // revision: the transport must reject it as an unknown modern method rather
  // than letting the legacy session flow run on the modern path.
  const std::string body = makeModernInitializeBody(109);
  const mcp_http::ServerResponse response = server.handleRequest(makeModernRequest(body, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "initialize"));

  const mcp::jsonrpc::ErrorResponse errorResponse = requireErrorResponse(response, mcp_http::detail::kHttpStatusNotFound);
  REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound));
  REQUIRE(errorResponse.id == mcp::jsonrpc::RequestId {std::int64_t {109}});
}

TEST_CASE("HTTP server rejects modern GET and DELETE with 405", "[transport][http][server][stateless]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.requireSessionId = true;
  options.allowDeleteSession = true;

  mcp_http::StreamableHttpServer server(options);
  server.upsertSession("legacy-session", mcp_http::SessionLookupState::kActive, std::string(mcp::sdk::kProtocolVersion20251125));

  // Legacy GET stream still works (session-carried, pre-2026-07-28 shape).
  const mcp_http::ServerResponse legacyGet = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, "legacy-session"));
  REQUIRE(legacyGet.statusCode == 200);
  REQUIRE(legacyGet.sse.has_value());

  // Modern-versioned GET is rejected: the stateless revision removed the
  // stream. Dispatch is by the carried revision, so a legacy session artifact
  // does not change the outcome.
  mcp_http::ServerRequest modernGet = makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp");
  mcp_http::setHeader(modernGet.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(mcp::sdk::kProtocolVersion20260728));
  REQUIRE(server.handleRequest(modernGet).statusCode == 405);

  mcp_http::ServerRequest modernGetWithSession = makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, "legacy-session");
  mcp_http::setHeader(modernGetWithSession.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(mcp::sdk::kProtocolVersion20260728));
  REQUIRE(server.handleRequest(modernGetWithSession).statusCode == 405);

  // Legacy DELETE still terminates the session.
  const mcp_http::ServerResponse legacyDelete = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, "legacy-session"));
  REQUIRE(legacyDelete.statusCode == 204);

  // Modern-versioned DELETE is rejected: there is no session to terminate.
  server.upsertSession("legacy-session", mcp_http::SessionLookupState::kActive, std::string(mcp::sdk::kProtocolVersion20251125));
  mcp_http::ServerRequest modernDelete = makeHeaderedRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp");
  mcp_http::setHeader(modernDelete.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(mcp::sdk::kProtocolVersion20260728));
  REQUIRE(server.handleRequest(modernDelete).statusCode == 405);

  mcp_http::ServerRequest modernDeleteWithSession = makeHeaderedRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, "legacy-session");
  mcp_http::setHeader(modernDeleteWithSession.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(mcp::sdk::kProtocolVersion20260728));
  REQUIRE(server.handleRequest(modernDeleteWithSession).statusCode == 405);
}

TEST_CASE("HTTP server modern SSE streams carry no event ids and stay addressable", "[transport][http][server][stateless]")
{
  mcp_http::StreamableHttpServer server;
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.useSse = true;
      result.streamId = "subscription-1";

      // Acknowledgment notification; no final response keeps the stream open.
      mcp::jsonrpc::Notification ack;
      ack.method = "notifications/subscriptions/acknowledged";
      result.preResponseMessages.push_back(mcp::jsonrpc::Message {ack});
      return result;
    });

  const std::string body = makeModernRequestBody(110, "subscriptions/listen");
  const mcp_http::ServerResponse opened = server.handleRequest(makeModernRequest(body, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "subscriptions/listen"));

  REQUIRE(opened.statusCode == 200);
  REQUIRE(opened.sse.has_value());
  REQUIRE_FALSE(opened.sse->terminateStream);
  // No priming event and no event ids on the stateless stream.
  REQUIRE(opened.sse->events.size() == 1);
  REQUIRE_FALSE(opened.sse->events.front().id.has_value());
  REQUIRE(opened.body.find("id:") == std::string::npos);

  // A second listen with the same stream id conflicts.
  const mcp_http::ServerResponse duplicate =
    server.handleRequest(makeModernRequest(body, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "subscriptions/listen"));
  REQUIRE(duplicate.statusCode == 409);

  // Server-initiated change notification is pushed to the exact stream.
  mcp::jsonrpc::Notification change;
  change.method = "notifications/tools/list_changed";
  REQUIRE(server.enqueueServerMessageToStream("subscription-1", mcp::jsonrpc::Message {change}));

  // Unknown streams cannot be addressed.
  mcp::jsonrpc::Notification stray;
  stray.method = "notifications/tools/list_changed";
  REQUIRE_FALSE(server.enqueueServerMessageToStream("no-such-stream", mcp::jsonrpc::Message {stray}));

  // A response message terminates the stream; further pushes fail.
  mcp::jsonrpc::SuccessResponse closeResponse;
  closeResponse.id = std::int64_t {110};
  closeResponse.result = mcp::jsonrpc::JsonValue::object();
  REQUIRE(server.enqueueServerMessageToStream("subscription-1", mcp::jsonrpc::Message {closeResponse}));
  REQUIRE_FALSE(server.enqueueServerMessageToStream("subscription-1", mcp::jsonrpc::Message {change}));
}

TEST_CASE("HTTP server modern SSE stream terminates after final response without ids", "[transport][http][server][stateless]")
{
  mcp_http::StreamableHttpServer server;
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.useSse = true;

      mcp::jsonrpc::Notification progress;
      progress.method = "notifications/progress";
      result.preResponseMessages.push_back(mcp::jsonrpc::Message {progress});

      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      response.result["done"] = true;
      result.response = response;
      return result;
    });

  const std::string body = makeModernRequestBody(111, "longRunning");
  const mcp_http::ServerResponse response = server.handleRequest(makeModernRequest(body, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "longRunning"));

  REQUIRE(response.statusCode == 200);
  REQUIRE(response.sse.has_value());
  REQUIRE(response.sse->terminateStream);
  // No priming event: exactly the pre-response and the final response.
  REQUIRE(response.sse->events.size() == 2);
  for (const mcp::http::sse::Event &event : response.sse->events)
  {
    REQUIRE_FALSE(event.id.has_value());
  }

  REQUIRE(response.body.find("id:") == std::string::npos);
  REQUIRE(response.body.find("retry:") == std::string::npos);
}

TEST_CASE("HTTP server invokes stream-opened hook under lock after ack is queued", "[transport][http][server][stateless]")
{
  mcp_http::StreamableHttpServer server;

  std::vector<std::string> openedStreamIds;
  server.setStreamOpenedHandler([&openedStreamIds](const std::string &streamId) -> void { openedStreamIds.push_back(streamId); });

  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.useSse = true;
      result.streamId = "subscription-2";

      mcp::jsonrpc::Notification ack;
      ack.method = "notifications/subscriptions/acknowledged";
      result.preResponseMessages.push_back(mcp::jsonrpc::Message {ack});
      return result;
    });

  const std::string listenBody = makeModernRequestBody(112, "subscriptions/listen");
  const mcp_http::ServerResponse opened =
    server.handleRequest(makeModernRequest(listenBody, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "subscriptions/listen"));

  REQUIRE(opened.statusCode == 200);
  REQUIRE(opened.sse.has_value());

  // The hook fired exactly once with the handler-chosen stream id, and the
  // stream is immediately addressable (created + ack queued before the hook).
  REQUIRE(openedStreamIds == std::vector<std::string> {"subscription-2"});
  mcp::jsonrpc::Notification change;
  change.method = "notifications/tools/list_changed";
  REQUIRE(server.enqueueServerMessageToStream("subscription-2", mcp::jsonrpc::Message {change}));

  // A request without a handler-chosen stream id does not trigger the hook.
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.useSse = true;

      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      response.result["done"] = true;
      result.response = response;
      return result;
    });

  const std::string plainBody = makeModernRequestBody(113, "longRunning");
  const mcp_http::ServerResponse plain = server.handleRequest(makeModernRequest(plainBody, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "longRunning"));
  REQUIRE(plain.statusCode == 200);
  REQUIRE(openedStreamIds.size() == 1);
}

TEST_CASE("HTTP server maps modern handler error codes to HTTP status", "[transport][http][server][stateless]")
{
  mcp_http::StreamableHttpServer server;
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;

      const std::int64_t id = std::get<std::int64_t>(request.id);
      if (id == 205)
      {
        mcp::jsonrpc::SuccessResponse response;
        response.id = request.id;
        response.result = mcp::jsonrpc::JsonValue::object();
        response.result["ok"] = true;
        result.response = response;
        return result;
      }

      mcp::JsonRpcError error;
      error.message = "mapped";
      switch (id)
      {
        case 200:
          error.code = static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound);
          break;
        case 201:
          error.code = static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidParams);
          break;
        case 202:
          error.code = static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability);
          break;
        case 203:
          error.code = static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kUnsupportedProtocolVersion);
          break;
        default:
          error.code = static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInternalError);
          break;
      }

      result.response = mcp::jsonrpc::makeErrorResponse(error, request.id);
      return result;
    });

  auto modernPost = [&server](std::int64_t id) -> mcp_http::ServerResponse
  { return server.handleRequest(makeModernRequest(makeModernRequestBody(id, "someMethod"), std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "someMethod")); };

  SECTION("MethodNotFound maps to 404")
  {
    const mcp_http::ServerResponse response = modernPost(200);
    const mcp::jsonrpc::ErrorResponse errorResponse = requireErrorResponse(response, mcp_http::detail::kHttpStatusNotFound);
    REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound));
    REQUIRE(errorResponse.id == mcp::jsonrpc::RequestId {std::int64_t {200}});
  }

  SECTION("InvalidParams maps to 400")
  {
    const mcp_http::ServerResponse response = modernPost(201);
    REQUIRE(response.statusCode == 400);
    const mcp::jsonrpc::ErrorResponse errorResponse = requireErrorResponse(response);
    REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidParams));
  }

  SECTION("MissingRequiredClientCapability maps to 400")
  {
    const mcp_http::ServerResponse response = modernPost(202);
    REQUIRE(response.statusCode == 400);
    const mcp::jsonrpc::ErrorResponse errorResponse = requireErrorResponse(response);
    REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability));
  }

  SECTION("UnsupportedProtocolVersion from handler maps to 400")
  {
    const mcp_http::ServerResponse response = modernPost(203);
    REQUIRE(response.statusCode == 400);
    const mcp::jsonrpc::ErrorResponse errorResponse = requireErrorResponse(response);
    REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kUnsupportedProtocolVersion));
  }

  SECTION("InternalError maps to 500")
  {
    const mcp_http::ServerResponse response = modernPost(204);
    REQUIRE(response.statusCode == 500);
    const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(response.body);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(message));
    REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(message).error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInternalError));
  }

  SECTION("Success stays 200")
  {
    const mcp_http::ServerResponse response = modernPost(205);
    REQUIRE(response.statusCode == 200);
    REQUIRE_FALSE(mcp_http::getHeader(response.headers, mcp_http::kHeaderMcpSessionId).has_value());
    const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(response.body);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(message));
  }
}

TEST_CASE("HTTP server rejects duplicate and comma-joined routing headers on modern POST with HTTP 400 and -32020", "[transport][http][server][stateless][F1-N-435]")
{
  mcp_http::StreamableHttpServer server;
  std::size_t handlerCalls = 0;
  server.setRequestHandler(
    [&handlerCalls](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      ++handlerCalls;
      mcp_http::StreamableRequestResult result;
      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      result.response = response;
      return result;
    });

  SECTION("duplicate MCP-Protocol-Version headers including smuggling order")
  {
    const std::string body = makeModernRequestBody(301, "ping");
    mcp_http::ServerRequest modernFirst = makeModernRequest(body, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "ping");
    modernFirst.headers.push_back(mcp_http::Header {"mcp-protocol-version", std::string(mcp::sdk::kProtocolVersion20251125)});
    const mcp::jsonrpc::ErrorResponse err1 = requireErrorResponse(server.handleRequest(modernFirst));
    REQUIRE(err1.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
    REQUIRE(handlerCalls == 0);

    mcp_http::ServerRequest identicalDup = makeModernRequest(body, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "ping");
    identicalDup.headers.push_back(mcp_http::Header {"MCP-Protocol-Version", std::string(mcp::sdk::kProtocolVersion20260728)});
    const mcp::jsonrpc::ErrorResponse err2 = requireErrorResponse(server.handleRequest(identicalDup));
    REQUIRE(err2.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
    REQUIRE(handlerCalls == 0);

    // Smuggling attempt: legacy version first, modern version second, legacy-shaped body.
    const std::string legacyBody = makeRequestBody(302, "ping");
    mcp_http::ServerRequest smuggled = makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", legacyBody);
    smuggled.headers.push_back(mcp_http::Header {"MCP-Protocol-Version", std::string(mcp::sdk::kProtocolVersion20251125)});
    smuggled.headers.push_back(mcp_http::Header {"MCP-Protocol-Version", std::string(mcp::sdk::kProtocolVersion20260728)});
    smuggled.headers.push_back(mcp_http::Header {"Mcp-Method", "ping"});
    const mcp::jsonrpc::ErrorResponse err3 = requireErrorResponse(server.handleRequest(smuggled));
    REQUIRE(err3.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
    REQUIRE(handlerCalls == 0);
  }

  SECTION("comma-joined MCP-Protocol-Version in one header line")
  {
    const std::string body = makeModernRequestBody(303, "ping");
    mcp_http::ServerRequest foldedModern = makeModernRequest(body, "2026-07-28, 2026-07-28", std::nullopt, "ping");
    const mcp::jsonrpc::ErrorResponse err1 = requireErrorResponse(server.handleRequest(foldedModern));
    REQUIRE(err1.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
    REQUIRE(handlerCalls == 0);

    const std::string legacyBody = makeRequestBody(304, "ping");
    mcp_http::ServerRequest foldedMixed = makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", legacyBody);
    foldedMixed.headers.push_back(mcp_http::Header {"MCP-Protocol-Version", "2025-11-25, 2026-07-28"});
    foldedMixed.headers.push_back(mcp_http::Header {"Mcp-Method", "ping"});
    const mcp::jsonrpc::ErrorResponse err2 = requireErrorResponse(server.handleRequest(foldedMixed));
    REQUIRE(err2.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
    REQUIRE(handlerCalls == 0);
  }

  SECTION("duplicate Mcp-Method, Mcp-Name, and Mcp-Param headers")
  {
    const std::string pingBody = makeModernRequestBody(305, "ping");
    mcp_http::ServerRequest dupMethod = makeModernRequest(pingBody, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "ping");
    dupMethod.headers.push_back(mcp_http::Header {"mcp-method", "tools/call"});
    const mcp::jsonrpc::ErrorResponse errMethod = requireErrorResponse(server.handleRequest(dupMethod));
    REQUIRE(errMethod.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
    REQUIRE(handlerCalls == 0);

    mcp::jsonrpc::Request callReq;
    callReq.id = std::int64_t {306};
    callReq.method = "tools/call";
    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    params["name"] = "get_weather";
    mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
    meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
    meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();
    params["_meta"] = std::move(meta);
    callReq.params = std::move(params);
    const std::string callBody = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {callReq});

    mcp_http::ServerRequest dupName = makeModernRequest(callBody, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "tools/call", "get_weather");
    dupName.headers.push_back(mcp_http::Header {"mcp-name", "other_tool"});
    const mcp::jsonrpc::ErrorResponse errName = requireErrorResponse(server.handleRequest(dupName));
    REQUIRE(errName.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
    REQUIRE(handlerCalls == 0);

    mcp_http::ServerRequest dupParam = makeModernRequest(callBody, std::string_view(mcp::sdk::kProtocolVersion20260728), std::nullopt, "tools/call", "get_weather");
    dupParam.headers.push_back(mcp_http::Header {"Mcp-Param-Region", "us-west1"});
    dupParam.headers.push_back(mcp_http::Header {"mcp-param-region", "eu-central1"});
    const mcp::jsonrpc::ErrorResponse errParam = requireErrorResponse(server.handleRequest(dupParam));
    REQUIRE(errParam.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
    REQUIRE(handlerCalls == 0);
  }

  SECTION("GET and DELETE with mixed legacy+modern MCP-Protocol-Version return 405")
  {
    mcp_http::StreamableHttpServerOptions opts;
    opts.allowGetSse = true;
    opts.allowDeleteSession = true;
    mcp_http::StreamableHttpServer mixedServer(opts);
    mixedServer.upsertSession("legacy-session", mcp_http::SessionLookupState::kActive, std::string(mcp::sdk::kProtocolVersion20251125));

    mcp_http::ServerRequest getReq = makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, "legacy-session");
    getReq.headers.push_back(mcp_http::Header {"MCP-Protocol-Version", std::string(mcp::sdk::kProtocolVersion20251125)});
    getReq.headers.push_back(mcp_http::Header {"MCP-Protocol-Version", std::string(mcp::sdk::kProtocolVersion20260728)});
    REQUIRE(mixedServer.handleRequest(getReq).statusCode == 405);

    mcp_http::ServerRequest delReq = makeHeaderedRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, "legacy-session");
    delReq.headers.push_back(mcp_http::Header {"MCP-Protocol-Version", std::string(mcp::sdk::kProtocolVersion20251125)});
    delReq.headers.push_back(mcp_http::Header {"MCP-Protocol-Version", std::string(mcp::sdk::kProtocolVersion20260728)});
    REQUIRE(mixedServer.handleRequest(delReq).statusCode == 405);
  }
}

TEST_CASE("HTTP server rejects duplicate legacy MCP-Protocol-Version on legacy requests", "[transport][http][server][F1-N-436]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.requireSessionId = true;
  mcp_http::StreamableHttpServer server(options);
  server.upsertSession("legacy-session", mcp_http::SessionLookupState::kActive, std::string(mcp::sdk::kProtocolVersion20251125));
  std::size_t handlerCalls = 0;
  server.setRequestHandler(
    [&handlerCalls](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      ++handlerCalls;
      mcp_http::StreamableRequestResult result;
      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      result.response = response;
      return result;
    });

  mcp_http::ServerRequest dupLegacy = makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeRequestBody(310, "ping"), "legacy-session");
  dupLegacy.headers.push_back(mcp_http::Header {"MCP-Protocol-Version", std::string(mcp::sdk::kProtocolVersion20251125)});
  dupLegacy.headers.push_back(mcp_http::Header {"MCP-Protocol-Version", std::string(mcp::sdk::kProtocolVersion20250618)});
  const mcp_http::ServerResponse response = server.handleRequest(dupLegacy);
  REQUIRE(response.statusCode == 400);
  REQUIRE(handlerCalls == 0);
}

TEST_CASE("HTTP server preserves legacy session requests with single MCP-Protocol-Version and MCP-Session-Id", "[transport][http][server][F1-P-437]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.requireSessionId = true;
  mcp_http::StreamableHttpServer server(options);
  server.upsertSession("legacy-session", mcp_http::SessionLookupState::kActive, std::string(mcp::sdk::kProtocolVersion20251125));
  std::size_t handlerCalls = 0;
  server.setRequestHandler(
    [&handlerCalls](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      ++handlerCalls;
      mcp_http::StreamableRequestResult result;
      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      result.response = response;
      return result;
    });

  mcp_http::ServerRequest legacyReq = makeHeaderedRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", makeRequestBody(311, "ping"), "legacy-session");
  mcp_http::setHeader(legacyReq.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(mcp::sdk::kProtocolVersion20251125));
  // Legacy session-only header behaviour stays unchanged.
  legacyReq.headers.push_back(mcp_http::Header {"MCP-Session-Id", "legacy-session"});
  const mcp_http::ServerResponse response = server.handleRequest(legacyReq);
  REQUIRE(response.statusCode == 200);
  REQUIRE(handlerCalls == 1);
}

TEST_CASE("StreamableHttpServer refuses enqueueServerMessage for removed or inactive sessions without recreating pending queues", "[transport][http][server][F1-N-920]")
{
  auto makeStatusNotification = []() -> mcp::jsonrpc::Message
  {
    mcp::jsonrpc::Notification notification;
    notification.method = "notifications/tasks/status";
    notification.params = mcp::jsonrpc::JsonValue::object();
    (*notification.params)["taskId"] = "task-churn";
    (*notification.params)["status"] = "cancelled";
    return mcp::jsonrpc::Message {std::move(notification)};
  };

  SECTION("removeSession prevents pending queue recreation and stale delivery on same-id re-registration or new session")
  {
    mcp_http::StreamableHttpServerOptions options;
    options.http.requireSessionId = true;
    mcp_http::StreamableHttpServer server(options);
    server.upsertSession("session-churn", mcp_http::SessionLookupState::kActive, std::string(mcp::sdk::kProtocolVersion20251125));
    server.removeSession("session-churn");

    REQUIRE_FALSE(server.enqueueServerMessage(makeStatusNotification(), std::string("session-churn")));
    REQUIRE(server.pendingSessionCount() == 0);

    // Re-registering the same session id must not deliver stale messages.
    server.upsertSession("session-churn", mcp_http::SessionLookupState::kActive, std::string(mcp::sdk::kProtocolVersion20251125));
    const mcp_http::ServerResponse reopened = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, "session-churn"));
    REQUIRE(reopened.statusCode == 200);
    REQUIRE(reopened.sse.has_value());
    REQUIRE(reopened.sse->events.size() == 1);
    REQUIRE(reopened.sse->events.front().data.empty());

    // A distinct new session also starts with an empty queue.
    server.upsertSession("session-fresh", mcp_http::SessionLookupState::kActive, std::string(mcp::sdk::kProtocolVersion20251125));
    const mcp_http::ServerResponse freshStream = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kGet, "/mcp", std::nullopt, "session-fresh"));
    REQUIRE(freshStream.statusCode == 200);
    REQUIRE(freshStream.sse.has_value());
    REQUIRE(freshStream.sse->events.size() == 1);
    REQUIRE(freshStream.sse->events.front().data.empty());
  }

  SECTION("DELETE and non-active session states refuse enqueueServerMessage without growing pending map")
  {
    mcp_http::StreamableHttpServerOptions options;
    options.http.requireSessionId = true;
    options.allowDeleteSession = true;
    mcp_http::StreamableHttpServer server(options);
    server.upsertSession("session-del", mcp_http::SessionLookupState::kActive, std::string(mcp::sdk::kProtocolVersion20251125));

    const mcp_http::ServerResponse delResp = server.handleRequest(makeHeaderedRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, "session-del"));
    REQUIRE(delResp.statusCode == 204);

    REQUIRE_FALSE(server.enqueueServerMessage(makeStatusNotification(), std::string("session-del")));
    REQUIRE(server.pendingSessionCount() == 0);

    server.upsertSession("session-del", mcp_http::SessionLookupState::kActive, std::string(mcp::sdk::kProtocolVersion20251125));
    REQUIRE(server.setSessionState("session-del", mcp_http::SessionLookupState::kTerminated));
    REQUIRE_FALSE(server.enqueueServerMessage(makeStatusNotification(), std::string("session-del")));
    REQUIRE(server.pendingSessionCount() == 0);
  }
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)
