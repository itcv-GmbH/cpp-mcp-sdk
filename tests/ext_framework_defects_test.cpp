// F1-10: regression tests for the suspected defects D2, D3 and D4 of the
// extensions plan (section 6.1, item 4).
//
// D2: the router kept every seen request id forever and keyed all stateless
//     requests to one shared sender, so reusing an id on the shared stateless
//     server was answered with -32600.
// D3: RequestContext::streamId was consumed by the HTTP runner but never
//     assigned, so server notifications emitted while a stateless HTTP
//     request was handled never reached that request's response stream.
// D4: suspicion that the client's result validation rejects results that
//     carry extension fields (refuted: the tests below keep the evidence).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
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
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/http/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/transport/transport.hpp>

namespace
{

namespace mcp_http = mcp::transport::http;
using mcp::jsonrpc::JsonValue;

constexpr std::string_view kModernVersion = mcp::sdk::kProtocolVersion20260728;
constexpr std::string_view kNotifyMethod = "test/notify";
constexpr std::string_view kEchoMethod = "test/echo";
constexpr std::string_view kBlockMethod = "test/block";
constexpr std::string_view kNotificationMethod = "notifications/test/progress-note";
constexpr auto kGateTimeout = std::chrono::seconds(10);

auto makeModernParams() -> JsonValue
{
  JsonValue params = JsonValue::object();
  JsonValue meta = JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(kModernVersion);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = JsonValue::object();
  params["_meta"] = std::move(meta);
  return params;
}

auto makeModernRequest(std::int64_t id, std::string_view method) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::string(method);
  request.params = makeModernParams();
  return request;
}

auto makeSuccess(const mcp::jsonrpc::RequestId &id, JsonValue result) -> mcp::jsonrpc::Response
{
  mcp::jsonrpc::SuccessResponse response;
  response.id = id;
  response.result = std::move(result);
  return mcp::jsonrpc::Response {std::move(response)};
}

auto readyResponse(mcp::jsonrpc::Response response) -> std::future<mcp::jsonrpc::Response>
{
  std::promise<mcp::jsonrpc::Response> promise;
  promise.set_value(std::move(response));
  return promise.get_future();
}

auto errorCodeOf(const mcp::jsonrpc::Response &response) -> std::optional<std::int32_t>
{
  if (!std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response))
  {
    return std::nullopt;
  }

  return std::get<mcp::jsonrpc::ErrorResponse>(response).error.code;
}

/// Gate shared between a test and handlers that may still run on detached
/// workers: the state lives in a shared_ptr copied into every callback.
struct Gate
{
  std::promise<void> entered;
  std::shared_future<void> enteredFuture = entered.get_future().share();
  std::promise<void> release;
  std::shared_future<void> releaseFuture = release.get_future().share();
  std::once_flag enteredOnce;
  std::once_flag releaseOnce;

  auto markEntered() -> void
  {
    std::call_once(enteredOnce, [this]() -> void { entered.set_value(); });
  }

  auto open() -> void
  {
    std::call_once(releaseOnce, [this]() -> void { release.set_value(); });
  }
};

/// Registers `test/block`: the handler signals entry, then completes only
/// once the gate opens (bounded, so a failing test cannot hang).
auto registerBlockingHandler(mcp::server::Server &server, const std::shared_ptr<Gate> &gate) -> void
{
  server.registerRequestHandler(std::string(kBlockMethod),
                                [gate](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                {
                                  gate->markEntered();
                                  const mcp::jsonrpc::RequestId requestId = request.id;
                                  return std::async(std::launch::async,
                                                    [gate, requestId]() -> mcp::jsonrpc::Response
                                                    {
                                                      static_cast<void>(gate->releaseFuture.wait_for(kGateTimeout));
                                                      JsonValue result = JsonValue::object();
                                                      result["blocked"] = true;
                                                      return makeSuccess(requestId, std::move(result));
                                                    });
                                });
}

auto registerEchoHandler(mcp::server::Server &server) -> void
{
  server.registerRequestHandler(std::string(kEchoMethod),
                                [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                {
                                  JsonValue result = JsonValue::object();
                                  result["echo"] = true;
                                  return readyResponse(makeSuccess(request.id, std::move(result)));
                                });
}

auto makeHttpRequest(std::string body, std::optional<std::string_view> method = std::nullopt) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kPost;
  request.path = "/mcp";
  request.body = std::move(body);
  mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
  mcp_http::setHeader(request.headers, mcp_http::kHeaderAccept, "application/json, text/event-stream");
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(kModernVersion));
  if (method.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpMethod, std::string(*method));
  }
  return request;
}

auto modernBody(std::int64_t id, std::string_view method) -> std::string
{
  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {makeModernRequest(id, method)});
}

auto makeRunnerOptions() -> mcp::server::StreamableHttpServerRunnerOptions
{
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.endpoint.port = 0;
  return options;
}

auto makeHttpClient(std::uint16_t port) -> mcp_http::HttpClientRuntime
{
  mcp_http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(port) + "/mcp";
  return mcp_http::HttpClientRuntime(std::move(clientOptions));
}

/// Decodes every JSON-RPC message of an HTTP response (JSON body or SSE).
auto responseMessages(const mcp_http::ServerResponse &response) -> std::vector<mcp::jsonrpc::Message>
{
  std::vector<mcp::jsonrpc::Message> messages;
  const std::optional<std::string> contentType = mcp_http::getHeader(response.headers, mcp_http::kHeaderContentType);
  if (contentType.has_value() && contentType->find("text/event-stream") != std::string::npos)
  {
    for (const mcp::http::sse::Event &event : mcp::http::sse::parseEvents(response.body))
    {
      if (!event.data.empty())
      {
        messages.push_back(mcp::jsonrpc::parseMessage(event.data));
      }
    }
    return messages;
  }

  if (!response.body.empty())
  {
    messages.push_back(mcp::jsonrpc::parseMessage(response.body));
  }
  return messages;
}

auto isNotification(const mcp::jsonrpc::Message &message, std::string_view method) -> bool
{
  return std::holds_alternative<mcp::jsonrpc::Notification>(message) && std::get<mcp::jsonrpc::Notification>(message).method == method;
}

auto countNotifications(const std::vector<mcp::jsonrpc::Message> &messages, std::string_view method) -> std::size_t
{
  std::size_t count = 0;
  for (const auto &message : messages)
  {
    if (isNotification(message, method))
    {
      ++count;
    }
  }
  return count;
}

}  // namespace

// ---------------------------------------------------------------------------
// D2: request-id reuse on the shared stateless server
// ---------------------------------------------------------------------------

TEST_CASE("D2: a stateless request id can be reused once the earlier request completed", "[ext][ext_framework][F1-P-001]")
{
  auto server = mcp::server::Server::create();
  registerEchoHandler(*server);

  const mcp::jsonrpc::Response first = server->handleRequest(mcp::jsonrpc::RequestContext {}, makeModernRequest(1, kEchoMethod)).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(first));

  // 2026-07-28 basic/index: an id must only differ from the ids the sender
  // has issued and not yet received a response for.
  const mcp::jsonrpc::Response second = server->handleRequest(mcp::jsonrpc::RequestContext {}, makeModernRequest(1, kEchoMethod)).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(second));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(second).result["echo"].as<bool>());
}

TEST_CASE("D2: two HTTP clients may use the same request id concurrently on the stateless server", "[ext][ext_framework][F1-P-002]")
{
  const auto gate = std::make_shared<Gate>();
  mcp::server::StreamableHttpServerRunner runner(
    [gate]() -> std::shared_ptr<mcp::server::Server>
    {
      auto server = mcp::server::Server::create();
      registerBlockingHandler(*server, gate);
      registerEchoHandler(*server);
      return server;
    },
    makeRunnerOptions());
  runner.start();
  const std::uint16_t port = runner.localPort();

  // Client A: request id 7 stays in flight until the gate opens.
  auto clientA = std::async(std::launch::async,
                            [port]() -> mcp_http::ServerResponse
                            {
                              const mcp_http::HttpClientRuntime client = makeHttpClient(port);
                              return client.execute(makeHttpRequest(modernBody(7, kBlockMethod), kBlockMethod));
                            });
  REQUIRE(gate->enteredFuture.wait_for(kGateTimeout) == std::future_status::ready);

  // Client B: a different client reuses id 7 while A's request is in flight.
  const mcp_http::HttpClientRuntime clientB = makeHttpClient(port);
  const mcp_http::ServerResponse responseB = clientB.execute(makeHttpRequest(modernBody(7, kEchoMethod), kEchoMethod));
  gate->open();
  const mcp_http::ServerResponse responseA = clientA.get();

  REQUIRE(responseB.statusCode == 200);
  const std::vector<mcp::jsonrpc::Message> messagesB = responseMessages(responseB);
  REQUIRE(messagesB.size() == 1);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(messagesB.front()));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(messagesB.front()).result["echo"].as<bool>());

  REQUIRE(responseA.statusCode == 200);
  const std::vector<mcp::jsonrpc::Message> messagesA = responseMessages(responseA);
  REQUIRE(messagesA.size() == 1);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(messagesA.front()));

  // A later client starting again at the same id is also served.
  const mcp_http::HttpClientRuntime clientC = makeHttpClient(port);
  const mcp_http::ServerResponse responseC = clientC.execute(makeHttpRequest(modernBody(7, kEchoMethod), kEchoMethod));
  REQUIRE(responseC.statusCode == 200);

  runner.stop();
}

TEST_CASE("D2: an in-flight duplicate id from the same sender is still rejected", "[ext][ext_framework][F1-N-001]")
{
  auto server = mcp::server::Server::create();
  const auto gate = std::make_shared<Gate>();
  registerBlockingHandler(*server, gate);

  std::future<mcp::jsonrpc::Response> first = server->handleRequest(mcp::jsonrpc::RequestContext {}, makeModernRequest(5, kBlockMethod));
  REQUIRE(gate->enteredFuture.wait_for(kGateTimeout) == std::future_status::ready);

  const mcp::jsonrpc::Response duplicate = server->handleRequest(mcp::jsonrpc::RequestContext {}, makeModernRequest(5, kBlockMethod)).get();
  gate->open();

  REQUIRE(errorCodeOf(duplicate) == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidRequest));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(first.get()));
}

TEST_CASE("D2: a legacy session still rejects any previously used request id", "[ext][ext_framework][F1-N-002]")
{
  auto server = mcp::server::Server::create();
  registerEchoHandler(*server);

  mcp::jsonrpc::Request initialize;
  initialize.id = 1;
  initialize.method = "initialize";
  initialize.params = JsonValue::object();
  (*initialize.params)["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  (*initialize.params)["capabilities"] = JsonValue::object();
  (*initialize.params)["clientInfo"] = JsonValue::object();
  (*initialize.params)["clientInfo"]["name"] = "legacy";
  (*initialize.params)["clientInfo"]["version"] = "1.0.0";
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(server->handleRequest(mcp::jsonrpc::RequestContext {}, initialize).get()));
  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server->handleNotification(mcp::jsonrpc::RequestContext {}, initialized);

  mcp::jsonrpc::Request echo;
  echo.id = 2;
  echo.method = std::string(kEchoMethod);
  echo.params = JsonValue::object();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(server->handleRequest(mcp::jsonrpc::RequestContext {}, echo).get()));

  // Legacy revisions: an id MUST NOT have been previously used in the session.
  const mcp::jsonrpc::Response reused = server->handleRequest(mcp::jsonrpc::RequestContext {}, echo).get();
  REQUIRE(errorCodeOf(reused) == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidRequest));
}

// ---------------------------------------------------------------------------
// D3: notifications emitted while a stateless HTTP request is handled
// ---------------------------------------------------------------------------

namespace
{

auto makeNotifyingServerFactory() -> mcp::server::ServerFactory
{
  return []() -> std::shared_ptr<mcp::server::Server>
  {
    auto server = mcp::server::Server::create();
    const std::weak_ptr<mcp::server::Server> weakServer = server;
    server->registerRequestHandler(std::string(kNotifyMethod),
                                   [weakServer](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                   {
                                     if (const auto strongServer = weakServer.lock())
                                     {
                                       mcp::jsonrpc::Notification notification;
                                       notification.method = std::string(kNotificationMethod);
                                       notification.params = JsonValue::object();
                                       (*notification.params)["step"] = 1;
                                       strongServer->sendNotification(context, std::move(notification));
                                     }

                                     JsonValue result = JsonValue::object();
                                     result["done"] = true;
                                     return readyResponse(makeSuccess(request.id, std::move(result)));
                                   });
    registerEchoHandler(*server);
    return server;
  };
}

}  // namespace

TEST_CASE("D3: a notification emitted during a stateless HTTP request reaches that request's response stream", "[ext][ext_framework][F1-P-003]")
{
  mcp::server::StreamableHttpServerRunner runner(makeNotifyingServerFactory(), makeRunnerOptions());
  runner.start();
  const mcp_http::HttpClientRuntime client = makeHttpClient(runner.localPort());

  const mcp_http::ServerResponse response = client.execute(makeHttpRequest(modernBody(11, kNotifyMethod), kNotifyMethod));
  REQUIRE(response.statusCode == 200);
  const std::optional<std::string> contentType = mcp_http::getHeader(response.headers, mcp_http::kHeaderContentType);
  REQUIRE(contentType.has_value());
  REQUIRE(contentType->find("text/event-stream") != std::string::npos);

  const std::vector<mcp::jsonrpc::Message> messages = responseMessages(response);
  REQUIRE(messages.size() == 2);
  // The notification precedes the response on the request-scoped stream.
  REQUIRE(isNotification(messages[0], kNotificationMethod));
  REQUIRE(std::get<mcp::jsonrpc::Notification>(messages[0]).params.value()["step"].as<int>() == 1);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(messages[1]));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(messages[1]).id == mcp::jsonrpc::RequestId {std::int64_t {11}});

  runner.stop();
}

TEST_CASE("D3: a request that emits nothing keeps a plain JSON response and receives no other request's notification", "[ext][ext_framework][F1-N-003]")
{
  mcp::server::StreamableHttpServerRunner runner(makeNotifyingServerFactory(), makeRunnerOptions());
  runner.start();
  const mcp_http::HttpClientRuntime client = makeHttpClient(runner.localPort());

  const mcp_http::ServerResponse notifying = client.execute(makeHttpRequest(modernBody(21, kNotifyMethod), kNotifyMethod));
  REQUIRE(notifying.statusCode == 200);
  REQUIRE(countNotifications(responseMessages(notifying), kNotificationMethod) == 1);

  const mcp_http::ServerResponse plain = client.execute(makeHttpRequest(modernBody(22, kEchoMethod), kEchoMethod));
  REQUIRE(plain.statusCode == 200);
  const std::optional<std::string> contentType = mcp_http::getHeader(plain.headers, mcp_http::kHeaderContentType);
  REQUIRE(contentType.has_value());
  REQUIRE(contentType->find("application/json") != std::string::npos);
  const std::vector<mcp::jsonrpc::Message> messages = responseMessages(plain);
  REQUIRE(messages.size() == 1);
  REQUIRE(countNotifications(messages, kNotificationMethod) == 0);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(messages.front()));

  runner.stop();
}

TEST_CASE("D3: a stateless C++ client receives the notification its own tool call triggered", "[ext][ext_framework][F1-P-006]")
{
  mcp::server::StreamableHttpServerRunner runner(
    []() -> std::shared_ptr<mcp::server::Server>
    {
      mcp::server::ServerConfiguration configuration;
      configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
        std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
      auto server = mcp::server::Server::create(std::move(configuration));
      const std::weak_ptr<mcp::server::Server> weakServer = server;
      mcp::server::ToolDefinition tool;
      tool.name = "notify";
      tool.inputSchema = JsonValue::object();
      tool.inputSchema["type"] = "object";
      server->registerTool(tool,
                           [weakServer](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                           {
                             if (const auto strongServer = weakServer.lock())
                             {
                               mcp::jsonrpc::Notification notification;
                               notification.method = std::string(kNotificationMethod);
                               notification.params = JsonValue::object();
                               (*notification.params)["step"] = 7;
                               strongServer->sendNotification(context.requestContext, std::move(notification));
                             }
                             return mcp::server::CallToolResult::text("done");
                           });
      return server;
    },
    makeRunnerOptions());
  runner.start();

  struct Received
  {
    std::promise<int> step;
    std::once_flag once;
  };
  const auto received = std::make_shared<Received>();
  std::future<int> stepFuture = received->step.get_future();

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  client->registerNotificationHandler(std::string(kNotificationMethod),
                                      [received](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notification) -> void
                                      {
                                        const int step = notification.params.has_value() ? (*notification.params)["step"].as<int>() : -1;
                                        std::call_once(received->once, [&received, step]() -> void { received->step.set_value(step); });
                                      });
  mcp_http::HttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  client->connectHttp(options);
  client->start();

  const mcp::server::CallToolResult result = client->callTool("notify");
  REQUIRE(result.content[0]["text"].as<std::string>() == "done");
  REQUIRE(stepFuture.wait_for(kGateTimeout) == std::future_status::ready);
  REQUIRE(stepFuture.get() == 7);

  client->stop();
  runner.stop();
}

// ---------------------------------------------------------------------------
// D4: client result validation and extension fields (refuted)
// ---------------------------------------------------------------------------

namespace
{

constexpr std::string_view kExtensionKey = "com.example/widget";

/// In-memory transport that answers each request through a responder.
class ScriptedTransport final : public mcp::transport::Transport
{
public:
  using Responder = std::function<std::optional<mcp::jsonrpc::Response>(const mcp::jsonrpc::Request &)>;

  ScriptedTransport(std::weak_ptr<mcp::client::Client> client, Responder responder)
    : client_(std::move(client))
    , responder_(std::move(responder))
  {
  }

  auto attach(std::weak_ptr<mcp::lifecycle::Session> /*session*/) -> void override {}

  auto start() -> void override { running_.store(true); }

  auto stop() -> void override { running_.store(false); }

  auto isRunning() const noexcept -> bool override { return running_.load(); }

  auto send(mcp::jsonrpc::Message message) -> void override
  {
    if (!std::holds_alternative<mcp::jsonrpc::Request>(message))
    {
      return;
    }

    const auto response = responder_(std::get<mcp::jsonrpc::Request>(message));
    const auto client = client_.lock();
    if (!response.has_value() || !client)
    {
      return;
    }

    std::visit([&client](const auto &typed) -> void { client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {typed}); }, *response);
  }

private:
  std::weak_ptr<mcp::client::Client> client_;
  Responder responder_;
  std::atomic<bool> running_ {false};
};

auto extensionMeta() -> JsonValue
{
  JsonValue meta = JsonValue::object();
  meta[std::string(kExtensionKey)] = JsonValue::object();
  meta[std::string(kExtensionKey)]["resourceUri"] = "ui://widget/one";
  return meta;
}

/// Results that carry extension fields at every level the core schema
/// leaves open: top-level result members, result `_meta`, tool definitions,
/// content blocks and resource contents.
auto extensionBearingResult(const std::string &method, bool modern) -> JsonValue
{
  JsonValue result = JsonValue::object();
  result[std::string(kExtensionKey)] = JsonValue::object();
  result[std::string(kExtensionKey)]["extra"] = 1;
  result["_meta"] = extensionMeta();
  if (modern)
  {
    result["resultType"] = "complete";
  }

  if (method == "tools/list")
  {
    JsonValue tool = JsonValue::object();
    tool["name"] = "widget";
    tool["inputSchema"] = JsonValue::object();
    tool["inputSchema"]["type"] = "object";
    tool["_meta"] = extensionMeta();
    tool[std::string(kExtensionKey)] = "tool-level";
    result["tools"] = JsonValue::array();
    result["tools"].push_back(std::move(tool));
  }
  else if (method == "tools/call")
  {
    JsonValue block = JsonValue::object();
    block["type"] = "text";
    block["text"] = "hello";
    block[std::string(kExtensionKey)] = "block-level";
    result["content"] = JsonValue::array();
    result["content"].push_back(std::move(block));
  }
  else if (method == "resources/read")
  {
    JsonValue content = JsonValue::object();
    content["uri"] = "ui://widget/one";
    content["mimeType"] = "text/html;profile=mcp-app";
    content["text"] = "<p>widget</p>";
    content["_meta"] = extensionMeta();
    content[std::string(kExtensionKey)] = "content-level";
    result["contents"] = JsonValue::array();
    result["contents"].push_back(std::move(content));
  }
  else if (method == "prompts/get")
  {
    JsonValue message = JsonValue::object();
    message["role"] = "user";
    message["content"] = JsonValue::object();
    message["content"]["type"] = "text";
    message["content"]["text"] = "hi";
    message[std::string(kExtensionKey)] = "message-level";
    result["messages"] = JsonValue::array();
    result["messages"].push_back(std::move(message));
  }

  if (modern && (method == "tools/list" || method == "resources/read"))
  {
    result["ttlMs"] = std::int64_t {0};
    result["cacheScope"] = "private";
  }

  return result;
}

auto makeCapabilitiesJson() -> JsonValue
{
  JsonValue capabilities = JsonValue::object();
  capabilities["tools"] = JsonValue::object();
  capabilities["resources"] = JsonValue::object();
  capabilities["prompts"] = JsonValue::object();
  return capabilities;
}

auto makeClient(bool modern, bool malformedToolContent = false) -> std::shared_ptr<mcp::client::Client>
{
  auto client = mcp::client::Client::create();
  if (modern)
  {
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  }

  auto transport = std::make_shared<ScriptedTransport>(client,
                                                       [modern, malformedToolContent](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
                                                       {
                                                         if (request.method == "server/discover")
                                                         {
                                                           JsonValue result = JsonValue::object();
                                                           result["resultType"] = "complete";
                                                           result["supportedVersions"] = JsonValue::array();
                                                           result["supportedVersions"].push_back(std::string(kModernVersion));
                                                           result["capabilities"] = makeCapabilitiesJson();
                                                           return makeSuccess(request.id, std::move(result));
                                                         }

                                                         if (request.method == "initialize")
                                                         {
                                                           JsonValue result = JsonValue::object();
                                                           result["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
                                                           result["capabilities"] = makeCapabilitiesJson();
                                                           result["serverInfo"] = JsonValue::object();
                                                           result["serverInfo"]["name"] = "d4";
                                                           result["serverInfo"]["version"] = "1.0.0";
                                                           return makeSuccess(request.id, std::move(result));
                                                         }

                                                         JsonValue result = extensionBearingResult(request.method, modern);
                                                         if (malformedToolContent && request.method == "tools/call")
                                                         {
                                                           // Core field with the wrong type: validation must still refuse it.
                                                           result["content"] = "not-an-array";
                                                         }
                                                         return makeSuccess(request.id, std::move(result));
                                                       });
  client->attachTransport(transport);
  client->start();
  if (!modern)
  {
    static_cast<void>(client->initialize().get());
  }
  return client;
}

auto assertExtensionFieldsAccepted(mcp::client::Client &client) -> void
{
  const auto tools = client.listTools();
  REQUIRE(tools.tools.size() == 1);
  REQUIRE(tools.tools.front().metadata.has_value());
  REQUIRE(tools.tools.front().metadata->contains(kExtensionKey));

  const auto called = client.callTool("widget");
  REQUIRE(called.content.size() == 1);
  REQUIRE(called.content[0]["text"].as<std::string>() == "hello");
  REQUIRE(called.metadata.has_value());
  REQUIRE(called.metadata->contains(kExtensionKey));

  const auto read = client.readResource("ui://widget/one");
  REQUIRE(read.contents.size() == 1);
  REQUIRE(read.contents.front().metadata.has_value());
  REQUIRE(read.contents.front().metadata->contains(kExtensionKey));

  const auto prompt = client.getPrompt("greeting");
  REQUIRE(prompt.messages.size() == 1);
  REQUIRE(prompt.metadata.has_value());
  REQUIRE(prompt.metadata->contains(kExtensionKey));
}

}  // namespace

TEST_CASE("D4 refuted: a modern client accepts results that carry extension fields", "[ext][ext_framework][F1-P-004]")
{
  auto client = makeClient(/*modern=*/true);
  assertExtensionFieldsAccepted(*client);
  client->stop();
}

TEST_CASE("D4 refuted: a legacy client accepts results that carry extension fields", "[ext][ext_framework][F1-P-005]")
{
  auto client = makeClient(/*modern=*/false);
  assertExtensionFieldsAccepted(*client);
  client->stop();
}

TEST_CASE("D4: result validation still rejects a malformed core field next to extension fields", "[ext][ext_framework][F1-N-004]")
{
  for (const bool modern : {true, false})
  {
    auto client = makeClient(modern, /*malformedToolContent=*/true);
    REQUIRE_THROWS_AS(client->callTool("widget"), std::runtime_error);
    client->stop();
  }
}
