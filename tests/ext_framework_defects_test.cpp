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
#include <condition_variable>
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

constexpr std::string_view kNotifyBlockMethod = "test/notify-block";

auto sendStep(const std::weak_ptr<mcp::server::Server> &weakServer, const mcp::jsonrpc::RequestContext &context, int step) -> void
{
  if (const auto strongServer = weakServer.lock())
  {
    mcp::jsonrpc::Notification notification;
    notification.method = std::string(kNotificationMethod);
    notification.params = JsonValue::object();
    (*notification.params)["step"] = step;
    strongServer->sendNotification(context, std::move(notification));
  }
}

/// `test/notify` sends step 1 and answers; `test/notify-block` sends step 2,
/// then answers only once @p gate opens (when given).
auto makeNotifyingServerFactory(const std::shared_ptr<Gate> &gate = nullptr) -> mcp::server::ServerFactory
{
  return [gate]() -> std::shared_ptr<mcp::server::Server>
  {
    auto server = mcp::server::Server::create();
    const std::weak_ptr<mcp::server::Server> weakServer = server;
    server->registerRequestHandler(std::string(kNotifyMethod),
                                   [weakServer](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                   {
                                     sendStep(weakServer, context, 1);
                                     JsonValue result = JsonValue::object();
                                     result["done"] = true;
                                     return readyResponse(makeSuccess(request.id, std::move(result)));
                                   });
    if (gate)
    {
      server->registerRequestHandler(std::string(kNotifyBlockMethod),
                                     [weakServer, gate](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                     {
                                       sendStep(weakServer, context, 2);
                                       gate->markEntered();
                                       const mcp::jsonrpc::RequestId requestId = request.id;
                                       return std::async(std::launch::async,
                                                         [gate, requestId]() -> mcp::jsonrpc::Response
                                                         {
                                                           static_cast<void>(gate->releaseFuture.wait_for(kGateTimeout));
                                                           JsonValue result = JsonValue::object();
                                                           result["done"] = true;
                                                           return makeSuccess(requestId, std::move(result));
                                                         });
                                     });
    }
    registerEchoHandler(*server);
    return server;
  };
}

auto notificationSteps(const std::vector<mcp::jsonrpc::Message> &messages) -> std::vector<int>
{
  std::vector<int> steps;
  for (const auto &message : messages)
  {
    if (isNotification(message, kNotificationMethod))
    {
      steps.push_back(std::get<mcp::jsonrpc::Notification>(message).params.value()["step"].as<int>());
    }
  }
  return steps;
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
  const auto gate = std::make_shared<Gate>();
  mcp::server::StreamableHttpServerRunner runner(makeNotifyingServerFactory(gate), makeRunnerOptions());
  runner.start();
  const std::uint16_t port = runner.localPort();

  // Request A emits step 2 and stays in flight while B and C run.
  auto inFlight = std::async(std::launch::async,
                             [port]() -> mcp_http::ServerResponse
                             {
                               const mcp_http::HttpClientRuntime client = makeHttpClient(port);
                               return client.execute(makeHttpRequest(modernBody(21, kNotifyBlockMethod), kNotifyBlockMethod));
                             });
  REQUIRE(gate->enteredFuture.wait_for(kGateTimeout) == std::future_status::ready);

  const mcp_http::HttpClientRuntime client = makeHttpClient(port);
  const mcp_http::ServerResponse plain = client.execute(makeHttpRequest(modernBody(22, kEchoMethod), kEchoMethod));
  const mcp_http::ServerResponse notifying = client.execute(makeHttpRequest(modernBody(23, kNotifyMethod), kNotifyMethod));
  gate->open();
  const mcp_http::ServerResponse blocked = inFlight.get();

  // B emitted nothing: plain JSON, and A's step 2 did not leak into it.
  REQUIRE(plain.statusCode == 200);
  const std::optional<std::string> contentType = mcp_http::getHeader(plain.headers, mcp_http::kHeaderContentType);
  REQUIRE(contentType.has_value());
  REQUIRE(contentType->find("application/json") != std::string::npos);
  const std::vector<mcp::jsonrpc::Message> messages = responseMessages(plain);
  REQUIRE(messages.size() == 1);
  REQUIRE(countNotifications(messages, kNotificationMethod) == 0);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(messages.front()));

  // C carries only its own step 1; A only its own step 2.
  REQUIRE(notificationSteps(responseMessages(notifying)) == std::vector<int> {1});
  REQUIRE(blocked.statusCode == 200);
  REQUIRE(notificationSteps(responseMessages(blocked)) == std::vector<int> {2});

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
// Review fixes: stream lifetime, message kinds, listen ids
// ---------------------------------------------------------------------------

namespace
{

auto stepNotification(int step) -> mcp::jsonrpc::Notification
{
  mcp::jsonrpc::Notification notification;
  notification.method = std::string(kNotificationMethod);
  notification.params = JsonValue::object();
  (*notification.params)["step"] = step;
  return notification;
}

/// Reads a live response tail into @p bytes (which may start with the
/// response body) until @p predicate holds for the complete events read so
/// far, the stream ends, or a bounded wait passes; returns their messages.
auto readLiveUntil(mcp_http::SseStreamSource &live, std::string &bytes, const std::function<bool(const std::vector<mcp::jsonrpc::Message> &)> &predicate)
  -> std::vector<mcp::jsonrpc::Message>
{
  const auto parseComplete = [&bytes]() -> std::vector<mcp::jsonrpc::Message>
  {
    std::vector<mcp::jsonrpc::Message> messages;
    const std::size_t end = bytes.rfind("\n\n");
    if (end == std::string::npos)
    {
      return messages;
    }
    for (const mcp::http::sse::Event &event : mcp::http::sse::parseEvents(bytes.substr(0, end + 2)))
    {
      if (!event.data.empty())
      {
        messages.push_back(mcp::jsonrpc::parseMessage(event.data));
      }
    }
    return messages;
  };

  std::vector<mcp::jsonrpc::Message> messages = parseComplete();
  const auto deadline = std::chrono::steady_clock::now() + kGateTimeout;
  while (!predicate(messages) && std::chrono::steady_clock::now() < deadline)
  {
    const std::optional<std::string> chunk = live.read(std::chrono::milliseconds(50));
    if (!chunk.has_value())
    {
      break;
    }
    bytes += *chunk;
    messages = parseComplete();
  }
  return messages;
}

}  // namespace

TEST_CASE("D1: a finished stateless SSE stream is freed once its response is built", "[ext][ext_framework][F1-N-005]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.limits.maxMessageSizeBytes = 4096;
  mcp_http::StreamableHttpServer transport(options);
  mcp_http::StreamableHttpServer *const transportPtr = &transport;
  transport.setRequestHandler(
    [transportPtr](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      static_cast<void>(transportPtr->enqueueServerMessageToStream(context.streamId.value_or(std::string()), mcp::jsonrpc::Message {stepNotification(1)}));
      JsonValue result = JsonValue::object();
      result["payload"] = request.method == "test/oversized" ? std::string(5000, 'x') : std::string("done");
      mcp_http::StreamableRequestResult handled;
      handled.response = makeSuccess(request.id, std::move(result));
      return handled;
    });

  for (std::int64_t id = 1; id <= 5; ++id)
  {
    const mcp_http::ServerResponse response = transport.handleRequest(makeHttpRequest(modernBody(id, kNotifyMethod), kNotifyMethod));
    REQUIRE(response.statusCode == 200);
    REQUIRE(countNotifications(responseMessages(response), kNotificationMethod) == 1);
  }
  REQUIRE(transport.streamCount() == 0);

  // A response too large for the stream is refused; its stream is freed too.
  const mcp_http::ServerResponse oversized = transport.handleRequest(makeHttpRequest(modernBody(6, "test/oversized"), "test/oversized"));
  REQUIRE(oversized.statusCode == 400);
  REQUIRE(transport.streamCount() == 0);
}

TEST_CASE("2026-07-28: no JSON-RPC request travels from server to client on a response stream", "[ext][ext_framework][F1-N-007]")
{
  // Server API: a stateless context never sends a request.
  auto server = mcp::server::Server::create();
  const auto sent = std::make_shared<std::atomic<int>>(0);
  server->setOutboundMessageSender([sent](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void { ++*sent; });
  mcp::jsonrpc::RequestContext modern;
  modern.protocolVersion = std::string(kModernVersion);
  modern.streamId = "s1";
  mcp::jsonrpc::Request ping;
  ping.id = std::int64_t {99};
  ping.method = "ping";
  std::future<mcp::jsonrpc::Response> answer = server->sendRequest(modern, ping);
  REQUIRE(answer.wait_for(kGateTimeout) == std::future_status::ready);
  REQUIRE(errorCodeOf(answer.get()) == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidRequest));
  REQUIRE(sent->load() == 0);

  // Transport: a pending response stream takes notifications only, a live
  // one never takes a request.
  mcp_http::StreamableHttpServer transport;
  mcp_http::StreamableHttpServer *const transportPtr = &transport;
  const auto refused = std::make_shared<std::vector<bool>>();
  transport.setRequestHandler(
    [transportPtr, refused](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult handled;
      if (request.method == "test/listen")
      {
        handled.useSse = true;
        handled.terminateSseAfterResponse = false;
        handled.streamId = "listen-1";
        handled.preResponseMessages.emplace_back(stepNotification(0));
        return handled;
      }

      mcp::jsonrpc::Request serverRequest;
      serverRequest.id = std::int64_t {500};
      serverRequest.method = "sampling/createMessage";
      serverRequest.params = JsonValue::object();
      const std::string streamId = context.streamId.value_or(std::string());
      refused->push_back(!transportPtr->enqueueServerMessageToStream(streamId, mcp::jsonrpc::Message {serverRequest}));
      const mcp::jsonrpc::SuccessResponse strayResponse = std::get<mcp::jsonrpc::SuccessResponse>(makeSuccess(std::int64_t {500}, JsonValue::object()));
      refused->push_back(!transportPtr->enqueueServerMessageToStream(streamId, mcp::jsonrpc::Message {strayResponse}));
      refused->push_back(!transportPtr->enqueueServerMessageToStream(streamId, mcp::jsonrpc::Message {stepNotification(1)}));
      handled.response = makeSuccess(request.id, JsonValue::object());
      return handled;
    });

  const mcp_http::ServerResponse response = transport.handleRequest(makeHttpRequest(modernBody(1, kNotifyMethod), kNotifyMethod));
  REQUIRE(*refused == std::vector<bool> {true, true, false});
  const std::vector<mcp::jsonrpc::Message> messages = responseMessages(response);
  REQUIRE(messages.size() == 2);
  REQUIRE(isNotification(messages[0], kNotificationMethod));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(messages[1]).id == mcp::jsonrpc::RequestId {std::int64_t {1}});

  const mcp_http::ServerResponse listen = transport.handleRequest(makeHttpRequest(modernBody(2, "test/listen"), "test/listen"));
  REQUIRE(listen.sse.has_value());
  REQUIRE(listen.sse->live != nullptr);
  mcp::jsonrpc::Request pushed;
  pushed.id = std::int64_t {501};
  pushed.method = "roots/list";
  REQUIRE_FALSE(transport.enqueueServerMessageToStream("listen-1", mcp::jsonrpc::Message {pushed}));
  REQUIRE(transport.enqueueServerMessageToStream("listen-1", mcp::jsonrpc::Message {stepNotification(2)}));
  REQUIRE(transport.terminateStream("listen-1"));
  std::string tailBytes;
  const std::vector<mcp::jsonrpc::Message> tail = readLiveUntil(*listen.sse->live, tailBytes, [](const std::vector<mcp::jsonrpc::Message> &) -> bool { return false; });
  REQUIRE(tail.size() == 1);
  REQUIRE(isNotification(tail.front(), kNotificationMethod));
}

TEST_CASE("Subscriptions: two stateless callers hold subscriptions/listen with the same request id at once", "[ext][ext_framework][F1-P-007]")
{
  struct Captured
  {
    std::mutex mutex;
    std::shared_ptr<mcp::server::Server> server;
  };
  const auto captured = std::make_shared<Captured>();
  mcp::server::StreamableHttpServerRunner runner(
    [captured]() -> std::shared_ptr<mcp::server::Server>
    {
      mcp::lifecycle::session::ToolsCapability tools;
      tools.listChanged = true;
      mcp::server::ServerConfiguration configuration;
      configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, tools, std::nullopt, std::nullopt);
      auto server = mcp::server::Server::create(std::move(configuration));
      const std::scoped_lock lock(captured->mutex);
      captured->server = server;
      return server;
    },
    makeRunnerOptions());
  runner.start();

  mcp::jsonrpc::Request listen = makeModernRequest(1, "subscriptions/listen");
  (*listen.params)["notifications"] = JsonValue::object();
  (*listen.params)["notifications"]["toolsListChanged"] = true;
  const std::string body = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {listen});

  const auto hasNotification = [](std::string_view method)
  { return [method](const std::vector<mcp::jsonrpc::Message> &messages) -> bool { return countNotifications(messages, method) > 0; }; };
  std::vector<mcp_http::ServerResponse> streams;
  std::vector<std::string> streamBytes;
  for (int caller = 0; caller < 2; ++caller)
  {
    const mcp_http::HttpClientRuntime client = makeHttpClient(runner.localPort());
    mcp_http::ServerRequest request = makeHttpRequest(body, "subscriptions/listen");
    request.streamResponse = true;
    streams.push_back(client.execute(request));
    REQUIRE(streams.back().statusCode == 200);
    REQUIRE(streams.back().sse.has_value());
    REQUIRE(streams.back().sse->live != nullptr);
    // The acknowledgment is in the body or arrives on the live tail.
    streamBytes.push_back(streams.back().body);
    const std::vector<mcp::jsonrpc::Message> opened = readLiveUntil(*streams.back().sse->live, streamBytes.back(), hasNotification("notifications/subscriptions/acknowledged"));
    REQUIRE(countNotifications(opened, "notifications/subscriptions/acknowledged") == 1);
  }

  std::shared_ptr<mcp::server::Server> server;
  {
    const std::scoped_lock lock(captured->mutex);
    server = captured->server;
  }
  REQUIRE(server != nullptr);
  // Activation follows stream creation on a worker: fan out until both
  // subscriptions are reached (bounded).
  const auto deadline = std::chrono::steady_clock::now() + kGateTimeout;
  while (server->subscriptionRegistry()->notifyToolsListChanged() < 2 && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  for (std::size_t index = 0; index < streams.size(); ++index)
  {
    const std::vector<mcp::jsonrpc::Message> received = readLiveUntil(*streams[index].sse->live, streamBytes[index], hasNotification("notifications/tools/list_changed"));
    REQUIRE(countNotifications(received, "notifications/tools/list_changed") > 0);
    for (const mcp::jsonrpc::Message &message : received)
    {
      REQUIRE(std::get<mcp::jsonrpc::Notification>(message).params.value()["_meta"][std::string(mcp::sdk::kMetaSubscriptionIdKey)].as<std::int64_t>() == 1);
    }
    streams[index].sse->live->close();
  }

  runner.stop();
}

// ---------------------------------------------------------------------------
// Subscription cancellation on Streamable HTTP: closing the listen stream
// ---------------------------------------------------------------------------

namespace
{

/// The stateless server a runner built, captured from its factory.
struct CapturedServer
{
  std::mutex mutex;
  std::shared_ptr<mcp::server::Server> server;

  [[nodiscard]] auto get() -> std::shared_ptr<mcp::server::Server>
  {
    const std::scoped_lock lock(mutex);
    return server;
  }
};

/// Servers that honor `toolsListChanged` subscriptions; the last one built is captured.
auto listChangedFactory(const std::shared_ptr<CapturedServer> &captured) -> mcp::server::ServerFactory
{
  return [captured]() -> std::shared_ptr<mcp::server::Server>
  {
    mcp::lifecycle::session::ToolsCapability tools;
    tools.listChanged = true;
    mcp::server::ServerConfiguration configuration;
    configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, tools, std::nullopt, std::nullopt);
    auto server = mcp::server::Server::create(std::move(configuration));
    const std::scoped_lock lock(captured->mutex);
    captured->server = server;
    return server;
  };
}

/// Polls @p condition until it holds or a bounded wait passes.
auto eventually(const std::function<bool()> &condition) -> bool
{
  const auto deadline = std::chrono::steady_clock::now() + kGateTimeout;
  while (!condition())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return true;
}

}  // namespace

TEST_CASE("Subscriptions: ClientSubscription::cancel() over Streamable HTTP closes the stream and the server ends the subscription", "[ext][ext_framework][F1-P-008]")
{
  const auto captured = std::make_shared<CapturedServer>();
  mcp::server::StreamableHttpServerRunner runner(listChangedFactory(captured), makeRunnerOptions());
  runner.start();

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  mcp_http::HttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  client->connectHttp(options);
  client->start();

  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  mcp::lifecycle::session::RequestOptions listenOptions;
  listenOptions.timeout = std::chrono::milliseconds(5000);
  // More rounds than the client has async workers (4): a listen whose stream
  // stayed open after cancel() would keep its worker, and a later listen
  // could not start.
  for (int round = 0; round < 5; ++round)
  {
    INFO("round " << round);
    const std::shared_ptr<mcp::client::ClientSubscription> subscription =
      client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {}, listenOptions);
    REQUIRE(subscription->isActive());
    const std::shared_ptr<mcp::server::Server> server = captured->get();
    REQUIRE(server != nullptr);
    REQUIRE(server->subscriptionRegistry()->activeCount() == 1);

    subscription->cancel();
    REQUIRE_FALSE(subscription->isActive());
    REQUIRE(eventually([&server, &runner]() -> bool { return server->subscriptionRegistry()->activeCount() == 0 && runner.streamCount() == 0; }));
    // Ended by cancel(), not by a failure.
    REQUIRE_FALSE(subscription->error().has_value());
  }

  client->stop();
  runner.stop();
}

TEST_CASE("Subscriptions: destroying the client ends an open listen stream before the destructor returns", "[ext][ext_framework][F1-P-110]")
{
  const auto captured = std::make_shared<CapturedServer>();
  mcp::server::StreamableHttpServerRunner runner(listChangedFactory(captured), makeRunnerOptions());
  runner.start();

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  mcp_http::HttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  client->connectHttp(options);
  client->start();

  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  mcp::lifecycle::session::RequestOptions listenOptions;
  listenOptions.timeout = std::chrono::milliseconds(5000);
  const std::shared_ptr<mcp::client::ClientSubscription> subscription =
    client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {}, listenOptions);
  REQUIRE(subscription->isActive());

  // The end of the stream is recorded by a worker the destructor joins: once
  // the client is gone, nothing of it is still running or still to come.
  client.reset();
  REQUIRE_FALSE(subscription->isActive());

  const std::shared_ptr<mcp::server::Server> server = captured->get();
  REQUIRE(server != nullptr);
  REQUIRE(eventually([&server, &runner]() -> bool { return server->subscriptionRegistry()->activeCount() == 0 && runner.streamCount() == 0; }));
  runner.stop();
}

TEST_CASE("Subscriptions: listen() on a stopped client fails at once instead of waiting for an acknowledgment", "[ext][ext_framework][F1-N-110]")
{
  const auto captured = std::make_shared<CapturedServer>();
  mcp::server::StreamableHttpServerRunner runner(listChangedFactory(captured), makeRunnerOptions());
  runner.start();

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  mcp_http::HttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  client->connectHttp(options);
  client->start();
  client->stop();

  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  mcp::lifecycle::session::RequestOptions listenOptions;
  listenOptions.timeout = std::chrono::milliseconds(5000);
  std::string failure;
  try
  {
    static_cast<void>(client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {}, listenOptions));
  }
  catch (const std::exception &error)
  {
    failure = error.what();
  }

  // The request was never sent, and the caller hears that rather than the
  // acknowledgment timeout.
  REQUIRE(failure.find("client is stopping") != std::string::npos);
  const std::shared_ptr<mcp::server::Server> server = captured->get();
  REQUIRE((server == nullptr || server->subscriptionRegistry()->activeCount() == 0));
  runner.stop();
}

TEST_CASE("Subscriptions: a peer that drops its listen connections leaves no stream or subscription behind", "[ext][ext_framework][F1-N-008]")
{
  const auto captured = std::make_shared<CapturedServer>();
  mcp::server::StreamableHttpServerRunner runner(listChangedFactory(captured), makeRunnerOptions());
  runner.start();

  mcp::jsonrpc::Request listen = makeModernRequest(1, "subscriptions/listen");
  (*listen.params)["notifications"] = JsonValue::object();
  (*listen.params)["notifications"]["toolsListChanged"] = true;
  const std::string body = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {listen});
  const auto acknowledged = [](const std::vector<mcp::jsonrpc::Message> &messages) -> bool { return countNotifications(messages, "notifications/subscriptions/acknowledged") > 0; };

  for (int round = 0; round < 3; ++round)
  {
    INFO("round " << round);
    const mcp_http::HttpClientRuntime client = makeHttpClient(runner.localPort());
    mcp_http::ServerRequest request = makeHttpRequest(body, "subscriptions/listen");
    request.streamResponse = true;
    const mcp_http::ServerResponse stream = client.execute(request);
    REQUIRE(stream.statusCode == 200);
    REQUIRE(stream.sse.has_value());
    REQUIRE(stream.sse->live != nullptr);
    std::string bytes = stream.body;
    REQUIRE(countNotifications(readLiveUntil(*stream.sse->live, bytes, acknowledged), "notifications/subscriptions/acknowledged") == 1);

    // The peer goes away without a word: no notifications/cancelled, no delivery.
    stream.sse->live->close();
    const std::shared_ptr<mcp::server::Server> server = captured->get();
    REQUIRE(server != nullptr);
    REQUIRE(eventually([&server, &runner]() -> bool { return server->subscriptionRegistry()->activeCount() == 0 && runner.streamCount() == 0; }));
  }

  // Nothing is left to deliver to.
  REQUIRE(captured->get()->subscriptionRegistry()->notifyToolsListChanged() == 0);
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
// ---------------------------------------------------------------------------
// Blocking 2 regressions: stop() / ~Client() with open subscriptions on every
// transport and concurrency without asyncWorkPool_ starvation
// ---------------------------------------------------------------------------

#ifndef MCP_TEST_MATRIX_STDIO_SERVER_PATH
#  error "MCP_TEST_MATRIX_STDIO_SERVER_PATH must be defined by CMake."
#endif

namespace
{

/// In-process transport for subscription lifecycle tests. Acknowledges every
/// `subscriptions/listen` request and keeps the listen response open
/// indefinitely (optionally ignoring `notifications/cancelled`), while answering
/// `server/discover`, `tools/list`, and `tools/call` immediately.
class InProcessListenTransport final : public mcp::transport::Transport
{
public:
  explicit InProcessListenTransport(std::weak_ptr<mcp::client::Client> client)
    : client_(std::move(client))
  {
  }

  auto attach(std::weak_ptr<mcp::Session> session) -> void override { static_cast<void>(session); }

  auto start() -> void override { running_.store(true); }

  auto stop() noexcept -> void override { running_.store(false); }

  auto isRunning() const noexcept -> bool override { return running_.load(); }

  auto send(mcp::jsonrpc::Message message) -> void override
  {
    if (!running_.load())
    {
      throw std::runtime_error("InProcessListenTransport is stopped");
    }

    {
      const std::scoped_lock lock(mutex_);
      if (std::holds_alternative<mcp::jsonrpc::Request>(message))
      {
        const auto &req = std::get<mcp::jsonrpc::Request>(message);
        sentRequestMethods_.push_back(req.method);
      }
      else if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
      {
        const auto &notif = std::get<mcp::jsonrpc::Notification>(message);
        sentNotifications_.push_back(notif);
      }
    }

    const std::shared_ptr<mcp::client::Client> client = client_.lock();
    if (!client || !std::holds_alternative<mcp::jsonrpc::Request>(message))
    {
      return;
    }

    const auto &request = std::get<mcp::jsonrpc::Request>(message);
    if (request.method == "server/discover")
    {
      JsonValue result = JsonValue::object();
      result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
      result["supportedVersions"] = JsonValue::array({std::string(kModernVersion)});
      JsonValue capabilities = JsonValue::object();
      capabilities["tools"] = JsonValue::object();
      capabilities["tools"]["listChanged"] = true;
      result["capabilities"] = std::move(capabilities);
      static_cast<void>(client->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(request.id, std::move(result))));
      return;
    }

    if (request.method == "subscriptions/listen")
    {
      mcp::jsonrpc::Notification ack;
      ack.method = std::string(mcp::server::kSubscriptionsAcknowledgedNotificationMethod);
      JsonValue ackParams = JsonValue::object();
      JsonValue meta = JsonValue::object();
      if (std::holds_alternative<std::int64_t>(request.id))
      {
        meta[std::string(mcp::sdk::kMetaSubscriptionIdKey)] = std::get<std::int64_t>(request.id);
      }
      else
      {
        meta[std::string(mcp::sdk::kMetaSubscriptionIdKey)] = std::get<std::string>(request.id);
      }
      ackParams["_meta"] = std::move(meta);
      ackParams["notifications"] = JsonValue::object();
      ackParams["notifications"]["toolsListChanged"] = true;
      ack.params = std::move(ackParams);
      client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {std::move(ack)});
      // Intentionally do NOT send a final response for subscriptions/listen:
      // the stream stays open even if notifications/cancelled arrives.
      return;
    }

    if (request.method == "tools/list")
    {
      JsonValue result = JsonValue::object();
      result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
      result["tools"] = JsonValue::array();
      result["ttlMs"] = std::int64_t {0};
      result["cacheScope"] = "private";
      static_cast<void>(client->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(request.id, std::move(result))));
      return;
    }
  }

  [[nodiscard]] auto countSentRequests(std::string_view method) const -> std::size_t
  {
    const std::scoped_lock lock(mutex_);
    std::size_t count = 0;
    for (const std::string &sent : sentRequestMethods_)
    {
      if (sent == method)
      {
        ++count;
      }
    }
    return count;
  }

  [[nodiscard]] auto sawCancelledFor(const mcp::jsonrpc::RequestId &requestId) const -> bool
  {
    const std::scoped_lock lock(mutex_);
    for (const mcp::jsonrpc::Notification &notif : sentNotifications_)
    {
      if (notif.method != mcp::util::cancellation::kCancelledNotificationMethod || !notif.params.has_value() || !notif.params->is_object() || !notif.params->contains("requestId"))
      {
        continue;
      }

      const JsonValue &idVal = (*notif.params)["requestId"];
      if (std::holds_alternative<std::int64_t>(requestId) && idVal.is_int64() && idVal.as<std::int64_t>() == std::get<std::int64_t>(requestId))
      {
        return true;
      }
      if (std::holds_alternative<std::string>(requestId) && idVal.is_string() && idVal.as<std::string>() == std::get<std::string>(requestId))
      {
        return true;
      }
    }
    return false;
  }

private:
  std::weak_ptr<mcp::client::Client> client_;
  std::atomic<bool> running_ {false};
  mutable std::mutex mutex_;
  std::vector<std::string> sentRequestMethods_;
  std::vector<mcp::jsonrpc::Notification> sentNotifications_;
};

auto listChangedAndEchoFactory(const std::shared_ptr<CapturedServer> &captured) -> mcp::server::ServerFactory
{
  return [captured]() -> std::shared_ptr<mcp::server::Server>
  {
    mcp::lifecycle::session::ToolsCapability tools;
    tools.listChanged = true;
    mcp::server::ServerConfiguration configuration;
    configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, tools, std::nullopt, std::nullopt);
    auto server = mcp::server::Server::create(std::move(configuration));
    mcp::server::ToolDefinition echoTool;
    echoTool.name = "echo";
    echoTool.description = "Echo test tool";
    echoTool.inputSchema = JsonValue::object();
    echoTool.inputSchema["type"] = "object";
    echoTool.inputSchema["properties"] = JsonValue::object();
    server->registerTool(std::move(echoTool), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult::text("echoed-http"); });
    const std::scoped_lock lock(captured->mutex);
    captured->server = server;
    return server;
  };
}

}  // namespace

TEST_CASE("Subscriptions: stop() and ~Client() return promptly with an open listen stream on an in-process transport", "[ext][ext_framework][F1-P-370]")
{
  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;

  // Case 1: explicit Client::stop() with an open listen stream on a peer that
  // never answers notifications/cancelled.
  {
    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<InProcessListenTransport>(client);
    client->attachTransport(transport);
    client->start();

    const std::shared_ptr<mcp::client::ClientSubscription> subscription =
      client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {});
    REQUIRE(subscription->isActive());

    client->stop();
    REQUIRE_FALSE(subscription->isActive());
    REQUIRE(transport->sawCancelledFor(subscription->subscriptionId()));
  }

  // Case 2: ~Client() directly with an open listen stream on a silent peer.
  {
    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<InProcessListenTransport>(client);
    client->attachTransport(transport);
    client->start();

    const std::shared_ptr<mcp::client::ClientSubscription> subscription =
      client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {});
    REQUIRE(subscription->isActive());

    const mcp::jsonrpc::RequestId listenId = subscription->subscriptionId();
    client.reset();
    REQUIRE_FALSE(subscription->isActive());
    REQUIRE(transport->sawCancelledFor(listenId));
  }
}

TEST_CASE("Subscriptions: listen() on a stopped in-process client fails at once without sending a listen request", "[ext][ext_framework][F1-N-370]")
{
  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  auto transport = std::make_shared<InProcessListenTransport>(client);
  client->attachTransport(transport);
  client->start();
  client->stop();

  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  mcp::lifecycle::session::RequestOptions listenOptions;
  listenOptions.timeout = std::chrono::milliseconds(5000);

  std::string failure;
  try
  {
    static_cast<void>(client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {}, listenOptions));
    FAIL("listen() on a stopped client must throw");
  }
  catch (const std::exception &error)
  {
    failure = error.what();
  }

  REQUIRE(failure.find("client is stopping") != std::string::npos);
  REQUIRE(transport->countSentRequests("subscriptions/listen") == 0U);
}

TEST_CASE("Subscriptions: stop() and ~Client() return promptly with an open listen stream on subprocess stdio", "[ext][ext_framework][F1-P-371]")
{
  mcp::transport::StdioClientOptions stdioOptions;
  stdioOptions.executablePath = std::string(MCP_TEST_MATRIX_STDIO_SERVER_PATH);
  stdioOptions.arguments = {"--server-revision", std::string(kModernVersion)};

  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;

  // Case 1: explicit Client::stop() with an open subprocess stdio listen stream.
  {
    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    client->connectStdio(stdioOptions);
    client->start();
    REQUIRE(client->activeProtocolMode() == mcp::client::ClientProtocolMode::kStateless);

    const std::shared_ptr<mcp::client::ClientSubscription> subscription =
      client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {});
    REQUIRE(subscription->isActive());

    client->stop();
    REQUIRE_FALSE(subscription->isActive());
  }

  // Case 2: ~Client() directly with an open subprocess stdio listen stream.
  {
    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    client->connectStdio(stdioOptions);
    client->start();
    REQUIRE(client->activeProtocolMode() == mcp::client::ClientProtocolMode::kStateless);

    const std::shared_ptr<mcp::client::ClientSubscription> subscription =
      client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {});
    REQUIRE(subscription->isActive());

    client.reset();
    REQUIRE_FALSE(subscription->isActive());
  }
}

TEST_CASE("Subscriptions: 8 concurrent open Streamable HTTP listen streams do not starve listTools or callTool", "[ext][ext_framework][F1-P-372]")
{
  constexpr std::size_t kStreamCount = 8U;

  const auto captured = std::make_shared<CapturedServer>();
  mcp::server::StreamableHttpServerRunner runner(listChangedAndEchoFactory(captured), makeRunnerOptions());
  runner.start();

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  mcp_http::HttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  client->connectHttp(options);
  client->start();

  struct DeliveryState
  {
    std::mutex mutex;
    std::condition_variable cv;
    std::size_t totalReceived = 0;
    std::vector<std::size_t> perStream;

    explicit DeliveryState(std::size_t count)
      : perStream(count, 0U)
    {
    }
  };
  const auto delivery = std::make_shared<DeliveryState>(kStreamCount);

  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  std::vector<std::shared_ptr<mcp::client::ClientSubscription>> subscriptions;
  subscriptions.reserve(kStreamCount);
  for (std::size_t index = 0; index < kStreamCount; ++index)
  {
    subscriptions.push_back(client->listen(filter,
                                           [delivery, index](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notification) -> void
                                           {
                                             if (notification.method != mcp::server::kToolsListChangedNotificationMethod)
                                             {
                                               return;
                                             }
                                             {
                                               const std::scoped_lock lock(delivery->mutex);
                                               ++delivery->perStream[index];
                                               ++delivery->totalReceived;
                                             }
                                             delivery->cv.notify_all();
                                           }));
    REQUIRE(subscriptions.back()->isActive());
  }

  const std::shared_ptr<mcp::server::Server> server = captured->get();
  REQUIRE(server != nullptr);
  REQUIRE(server->subscriptionRegistry()->activeCount() == kStreamCount);

  // With 8 live streams open (> kClientAsyncWorkerCount = 4), ordinary modern
  // requests must still complete without starving on the request worker pool.
  const auto listed = client->listTools();
  REQUIRE(listed.tools.size() == 1U);
  REQUIRE(listed.tools.front().name == "echo");

  const auto called = client->callTool("echo");
  REQUIRE(called.content.size() == 1U);
  REQUIRE(called.content[0]["text"].as<std::string>() == "echoed-http");

  // All 8 open streams remain live and receive server fan-out notifications.
  server->notifyToolsListChanged();
  {
    std::unique_lock<std::mutex> lock(delivery->mutex);
    REQUIRE(delivery->cv.wait_for(lock, kGateTimeout, [&delivery]() -> bool { return delivery->totalReceived >= kStreamCount; }));
    for (std::size_t index = 0; index < kStreamCount; ++index)
    {
      REQUIRE(delivery->perStream[index] == 1U);
    }
  }

  client->stop();
  for (const auto &subscription : subscriptions)
  {
    REQUIRE_FALSE(subscription->isActive());
  }
  REQUIRE(eventually([&server, &runner]() -> bool { return server->subscriptionRegistry()->activeCount() == 0 && runner.streamCount() == 0; }));
  runner.stop();
}

TEST_CASE("Subscriptions: 8 concurrent open subprocess stdio listen streams do not starve listTools or callTool", "[ext][ext_framework][F1-P-373]")
{
  constexpr std::size_t kStreamCount = 8U;

  mcp::transport::StdioClientOptions stdioOptions;
  stdioOptions.executablePath = std::string(MCP_TEST_MATRIX_STDIO_SERVER_PATH);
  stdioOptions.arguments = {"--server-revision", std::string(kModernVersion)};

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  client->connectStdio(stdioOptions);
  client->start();
  REQUIRE(client->activeProtocolMode() == mcp::client::ClientProtocolMode::kStateless);

  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  std::vector<std::shared_ptr<mcp::client::ClientSubscription>> subscriptions;
  subscriptions.reserve(kStreamCount);
  for (std::size_t index = 0; index < kStreamCount; ++index)
  {
    subscriptions.push_back(client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {}));
    REQUIRE(subscriptions.back()->isActive());
  }

  const auto listed = client->listTools();
  REQUIRE(listed.tools.size() == 1U);
  REQUIRE(listed.tools.front().name == "echo");

  const auto called = client->callTool("echo");
  REQUIRE(called.content.size() == 1U);
  REQUIRE(called.content[0]["text"].as<std::string>() == "echoed");

  // Cancelling half of the subscriptions cleans them up cleanly with no error.
  for (std::size_t index = 0; index < kStreamCount / 2U; ++index)
  {
    subscriptions[index]->cancel();
    REQUIRE_FALSE(subscriptions[index]->isActive());
    REQUIRE_FALSE(subscriptions[index]->error().has_value());
  }

  // Ordinary requests keep working with the remaining subscriptions open.
  const auto listedAgain = client->listTools();
  REQUIRE(listedAgain.tools.size() == 1U);

  client->stop();
  for (const auto &subscription : subscriptions)
  {
    REQUIRE_FALSE(subscription->isActive());
  }
}
