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
#include <cstdlib>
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
#include <mcp/auth/access_token_provider.hpp>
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
    if (request.method == "initialize")
    {
      JsonValue result = JsonValue::object();
      result["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
      result["capabilities"] = JsonValue::object();
      result["serverInfo"] = JsonValue::object();
      result["serverInfo"]["name"] = "in-process-test";
      result["serverInfo"]["version"] = "1.0.0";
      static_cast<void>(client->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(request.id, std::move(result))));
      return;
    }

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
    // A client-owned worker that is still inside the transport's send() can hold
    // the last reference for a moment; the client is then destroyed by the
    // reaper, shortly after reset() returns.
    client.reset();
    REQUIRE(eventually([&subscription]() -> bool { return !subscription->isActive(); }));
    REQUIRE(eventually([&transport, &listenId]() -> bool { return transport->sawCancelledFor(listenId); }));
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
    REQUIRE(eventually([&subscription]() -> bool { return !subscription->isActive(); }));
  }
}

TEST_CASE("Subscriptions: 8 concurrent open Streamable HTTP listen streams do not starve listTools or callTool", "[ext][ext_framework][F1-P-372]")
{
  static constexpr std::size_t kStreamCount = 8U;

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
  static constexpr std::size_t kStreamCount = 8U;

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

namespace
{

class ScopedThreadJoin
{
public:
  explicit ScopedThreadJoin(std::thread &worker) noexcept
    : worker_(worker)
  {
  }

  ~ScopedThreadJoin() noexcept
  {
    if (worker_.joinable())
    {
      worker_.join();
    }
  }

  ScopedThreadJoin(const ScopedThreadJoin &) = delete;
  auto operator=(const ScopedThreadJoin &) -> ScopedThreadJoin & = delete;
  ScopedThreadJoin(ScopedThreadJoin &&) = delete;
  auto operator=(ScopedThreadJoin &&) -> ScopedThreadJoin & = delete;

private:
  std::thread &worker_;
};

class GatedListenTransport final : public mcp::transport::Transport
{
public:
  struct GateState
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool gateListenSend = false;
    bool listenSendEntered = false;
    bool releaseListenSend = false;
    bool supportStreamClose = false;
    std::size_t closeRequestStreamCalls = 0;
    std::size_t listenRequestsSent = 0;
    std::size_t cancelledNotificationsSent = 0;
    std::vector<std::string> wireEvents;
    std::optional<mcp::jsonrpc::RequestId> lastListenId;
  };

  GatedListenTransport(std::weak_ptr<mcp::client::Client> client, std::shared_ptr<GateState> state)
    : client_(std::move(client))
    , state_(std::move(state))
  {
  }

  auto attach(std::weak_ptr<mcp::Session>) -> void override {}
  auto start() -> void override { running_.store(true); }
  auto stop() noexcept -> void override
  {
    running_.store(false);
    {
      const std::scoped_lock lock(state_->mutex);
      state_->releaseListenSend = true;
    }
    state_->cv.notify_all();
  }
  auto isRunning() const noexcept -> bool override { return running_.load(); }

  auto closeRequestStream(const mcp::jsonrpc::RequestId &requestId) noexcept -> bool override
  {
    static_cast<void>(requestId);
    const std::scoped_lock lock(state_->mutex);
    ++state_->closeRequestStreamCalls;
    return state_->supportStreamClose;
  }

  auto send(mcp::jsonrpc::Message message) -> void override
  {
    if (!running_.load())
    {
      throw std::runtime_error("GatedListenTransport is stopped");
    }

    if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
    {
      const auto &notif = std::get<mcp::jsonrpc::Notification>(message);
      if (notif.method == mcp::util::cancellation::kCancelledNotificationMethod)
      {
        {
          const std::scoped_lock lock(state_->mutex);
          ++state_->cancelledNotificationsSent;
          state_->wireEvents.emplace_back("cancelled");
        }
        state_->cv.notify_all();
      }
      return;
    }

    if (!std::holds_alternative<mcp::jsonrpc::Request>(message))
    {
      return;
    }

    const auto &request = std::get<mcp::jsonrpc::Request>(message);
    const std::shared_ptr<mcp::client::Client> client = client_.lock();
    if (!client)
    {
      return;
    }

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
      {
        std::unique_lock<std::mutex> lock(state_->mutex);
        state_->lastListenId = request.id;
        if (state_->gateListenSend)
        {
          state_->listenSendEntered = true;
          state_->cv.notify_all();
          static_cast<void>(state_->cv.wait_for(lock, kGateTimeout, [this]() -> bool { return state_->releaseListenSend; }));
        }
        ++state_->listenRequestsSent;
        state_->wireEvents.emplace_back("listen");
      }
      state_->cv.notify_all();

      if (!state_->gateListenSend)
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
      }
      return;
    }
  }

private:
  std::weak_ptr<mcp::client::Client> client_;
  std::shared_ptr<GateState> state_;
  std::atomic<bool> running_ {false};
};

}  // namespace

TEST_CASE("Lifecycle: stop() and ~Client() wait for stdio readerLoop_ during unexpected subprocess disconnect", "[ext][ext_framework][F1-P-610]")
{
  struct DisconnectRaceState
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool readerInDisconnect = false;
    bool releaseReader = false;
    std::atomic<bool> stopFinished {false};
    std::atomic<bool> clientDestroyFinished {false};
    std::atomic<bool> readerFinishedBeforeStop {false};
  };
  const auto state = std::make_shared<DisconnectRaceState>();

  struct BlockingHandlerDtor
  {
    std::shared_ptr<DisconnectRaceState> state;
    std::atomic<bool> armed {false};

    ~BlockingHandlerDtor() noexcept
    {
      if (!armed.load())
      {
        return;
      }
      std::unique_lock<std::mutex> lock(state->mutex);
      state->readerInDisconnect = true;
      state->cv.notify_all();
      static_cast<void>(state->cv.wait_for(lock, kGateTimeout, [this]() -> bool { return state->releaseReader; }));
      state->readerFinishedBeforeStop.store(!state->stopFinished.load());
    }
  };

  mcp::transport::StdioClientOptions stdioOptions;
  stdioOptions.executablePath = std::string(MCP_TEST_MATRIX_STDIO_SERVER_PATH);
  stdioOptions.arguments = {"--server-revision", std::string(kModernVersion), "--enable-exit-notification"};

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  client->connectStdio(stdioOptions);
  client->start();

  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  const auto subscription = client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {});
  REQUIRE(subscription->isActive());

  auto disconnectGuard = std::make_shared<BlockingHandlerDtor>();
  disconnectGuard->state = state;
  disconnectGuard->armed.store(true);
  client->registerSubscriptionHandler("disconnect-probe-handler",
                                      [disconnectGuard = std::move(disconnectGuard)](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                      { static_cast<void>(disconnectGuard); });

  // Trigger unexpected subprocess exit so readerLoop_ calls notifyUnexpectedDisconnect().
  client->sendNotification("test/exit_now", JsonValue::object());

  {
    std::unique_lock<std::mutex> lock(state->mutex);
    REQUIRE(state->cv.wait_for(lock, kGateTimeout, [&state]() -> bool { return state->readerInDisconnect; }));
  }

  std::thread destroyThread(
    [client = std::move(client), state]() mutable -> void
    {
      client->stop();
      {
        const std::scoped_lock lock(state->mutex);
        state->stopFinished.store(true);
      }
      state->cv.notify_all();
      client.reset();
      {
        const std::scoped_lock lock(state->mutex);
        state->clientDestroyFinished.store(true);
      }
      state->cv.notify_all();
    });
  ScopedThreadJoin destroyJoin(destroyThread);

  // While readerLoop_ is still inside handleTransportDisconnected(), stop()
  // itself MUST remain blocked waiting for SubprocessStdioClientTransport::stop()
  // to join readerLoop_.
  bool stoppedWhileReaderRunning = false;
  {
    std::unique_lock<std::mutex> lock(state->mutex);
    stoppedWhileReaderRunning = state->cv.wait_for(lock, std::chrono::milliseconds(200), [&state]() -> bool { return state->stopFinished.load(); });
    state->releaseReader = true;
  }
  state->cv.notify_all();

  {
    std::unique_lock<std::mutex> lock(state->mutex);
    REQUIRE(state->cv.wait_for(lock, kGateTimeout, [&state]() -> bool { return state->clientDestroyFinished.load(); }));
  }

  REQUIRE_FALSE(stoppedWhileReaderRunning);
  REQUIRE(state->readerFinishedBeforeStop.load());
}

TEST_CASE("Lifecycle: user callbacks are never destroyed while Client::mutex_ is held", "[ext][ext_framework][F1-P-612]")
{
  struct MutexProbeState
  {
    std::mutex mutex;
    std::condition_variable cv;
    mcp::client::Client *target = nullptr;
    bool stopHelper = false;
    bool probeDone = false;
    int probesPassed = 0;
    int probesAttempted = 0;
  };
  const auto probeState = std::make_shared<MutexProbeState>();

  std::thread helper(
    [probeState]() -> void
    {
      std::unique_lock<std::mutex> lock(probeState->mutex);
      while (!probeState->stopHelper)
      {
        probeState->cv.wait(lock, [&probeState]() -> bool { return probeState->stopHelper || probeState->target != nullptr; });
        if (probeState->stopHelper)
        {
          break;
        }
        mcp::client::Client *client = probeState->target;
        probeState->target = nullptr;
        lock.unlock();
        // Locks both Client::mutex_ and Router::mutex_; blocks if the destroying thread still holds either.
        static_cast<void>(client->activeProtocolMode());
        client->registerNotificationHandler("probe/helper-noop", [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {});
        lock.lock();
        probeState->probeDone = true;
        ++probeState->probesPassed;
        probeState->cv.notify_all();
      }
    });
  ScopedThreadJoin helperJoin(helper);

  struct StopHelperGuard
  {
    std::shared_ptr<MutexProbeState> state;
    ~StopHelperGuard() noexcept
    {
      {
        const std::scoped_lock lock(state->mutex);
        state->stopHelper = true;
      }
      state->cv.notify_all();
    }
  } stopHelperGuard {probeState};

  struct MutexFreeDestructor
  {
    std::shared_ptr<MutexProbeState> state;
    mcp::client::Client *client = nullptr;

    ~MutexFreeDestructor() noexcept
    {
      if (client == nullptr || state == nullptr)
      {
        return;
      }
      std::unique_lock<std::mutex> lock(state->mutex);
      ++state->probesAttempted;
      state->probeDone = false;
      state->target = client;
      state->cv.notify_all();
      static_cast<void>(state->cv.wait_for(lock, std::chrono::seconds(5), [this]() -> bool { return state->probeDone; }));
    }
  };

  auto makeProbeHandler = [&probeState](mcp::client::Client *rawClient) -> mcp::jsonrpc::NotificationHandler
  {
    auto probe = std::make_shared<MutexFreeDestructor>();
    probe->state = probeState;
    probe->client = rawClient;
    return [probe = std::move(probe)](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { static_cast<void>(probe); };
  };

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  auto transport = std::make_shared<InProcessListenTransport>(client);
  client->attachTransport(transport);
  client->start();

  // 1. Overwriting an existing subscription handler in registerSubscriptionHandler().
  client->registerSubscriptionHandler("h1", makeProbeHandler(client.get()));
  client->registerSubscriptionHandler("h1", [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {});

  // 2. Removing a subscription handler in unregisterSubscriptionHandler().
  client->registerSubscriptionHandler("h2", makeProbeHandler(client.get()));
  client->unregisterSubscriptionHandler("h2");

  // 3. Replacing and clearing RootsProvider, Sampling, Form/URL Elicitation, MRTR, and Router NotificationHandler.
  auto makeProbe = [&probeState](mcp::client::Client *rawClient) -> std::shared_ptr<MutexFreeDestructor>
  {
    auto probe = std::make_shared<MutexFreeDestructor>();
    probe->state = probeState;
    probe->client = rawClient;
    return probe;
  };

  client->setRootsProvider(
    [probe = makeProbe(client.get())](const mcp::client::RootsListContext &) -> std::vector<mcp::client::RootEntry>
    {
      static_cast<void>(probe);
      return {};
    });
  client->clearRootsProvider();

  client->setSamplingCreateMessageHandler(
    [probe = makeProbe(client.get())](const mcp::client::SamplingCreateMessageContext &, const JsonValue &) -> std::optional<JsonValue>
    {
      static_cast<void>(probe);
      return std::nullopt;
    });
  client->clearSamplingCreateMessageHandler();

  client->setFormElicitationHandler(
    [probe = makeProbe(client.get())](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &) -> mcp::client::FormElicitationResult
    {
      static_cast<void>(probe);
      return mcp::client::FormElicitationResult {mcp::client::ElicitationAction::kCancel, std::nullopt};
    });
  client->clearFormElicitationHandler();

  client->setUrlElicitationHandler(
    [probe = makeProbe(client.get())](const mcp::client::ElicitationCreateContext &, const mcp::client::UrlElicitationRequest &) -> mcp::client::UrlElicitationResult
    {
      static_cast<void>(probe);
      return mcp::client::UrlElicitationResult {mcp::client::ElicitationAction::kCancel};
    });
  client->clearUrlElicitationHandler();

  client->setUrlElicitationCompletionHandler([probe = makeProbe(client.get())](const mcp::client::ElicitationCreateContext &, std::string_view) -> void
                                             { static_cast<void>(probe); });
  client->clearUrlElicitationCompletionHandler();

  client->setMrtrInputFetcher(
    [probe = makeProbe(client.get())](const mcp::mrtr::InputRequiredResult &) -> std::optional<mcp::mrtr::InputResponses>
    {
      static_cast<void>(probe);
      return std::nullopt;
    });
  client->setMrtrInputFetcher({});

  client->registerNotificationHandler("probe/replaced", makeProbeHandler(client.get()));
  client->registerNotificationHandler("probe/replaced", [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {});

  // 4. Draining subscription handlers in Client::stop().
  client->registerSubscriptionHandler("h3", makeProbeHandler(client.get()));
  client->stop();

  {
    const std::scoped_lock lock(probeState->mutex);
    REQUIRE(probeState->probesAttempted == 10);
    REQUIRE(probeState->probesPassed == 10);
  }
}

TEST_CASE("Subscriptions: cancelSubscription does not call closeRequestStream or send cancel for inactive ids", "[ext][ext_framework][F1-N-614]")
{
  const auto state = std::make_shared<GatedListenTransport::GateState>();
  state->supportStreamClose = true;

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  auto transport = std::make_shared<GatedListenTransport>(client, state);
  client->attachTransport(transport);
  client->start();

  // Never-opened subscription id must NOT reach transport->closeRequestStream().
  client->cancelSubscription(mcp::jsonrpc::RequestId {std::int64_t {99999}});

  // Open a subscription, end it gracefully via server response, then cancel it.
  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  const auto subscription = client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {});
  REQUIRE(subscription->isActive());

  const mcp::jsonrpc::RequestId listenId = subscription->subscriptionId();
  JsonValue closeResult = JsonValue::object();
  closeResult["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
  REQUIRE(client->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(listenId, std::move(closeResult))));
  // handleResponse() resolves the listen future; the subscription worker
  // records the end of the stream a moment later.
  REQUIRE(eventually([&subscription]() -> bool { return !subscription->isActive(); }));

  client->cancelSubscription(listenId);

  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->closeRequestStreamCalls == 0U);
    REQUIRE(state->cancelledNotificationsSent == 0U);
  }

  client->stop();
}

TEST_CASE("Subscriptions: cancelSubscription racing SubscriptionWorker send still cancels stream on non-HTTP transport", "[ext][ext_framework][F1-P-615]")
{
  const auto state = std::make_shared<GatedListenTransport::GateState>();
  state->gateListenSend = true;
  state->supportStreamClose = false;

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  auto transport = std::make_shared<GatedListenTransport>(client, state);
  client->attachTransport(transport);
  client->start();

  JsonValue params = JsonValue::object();
  params["notifications"] = JsonValue::object();
  params["notifications"]["toolsListChanged"] = true;
  auto [listenId, listenFuture] = client->dispatchSubscriptionListen(std::move(params));

  {
    std::unique_lock<std::mutex> lock(state->mutex);
    REQUIRE(state->cv.wait_for(lock, kGateTimeout, [&state]() -> bool { return state->listenSendEntered; }));
  }

  // Cancel while SubscriptionWorker is inside send() before subscriptions/listen finishes.
  client->cancelSubscription(listenId);
  REQUIRE(listenFuture.wait_for(kGateTimeout) == std::future_status::ready);

  // Now release the blocked send(): a follow-up notifications/cancelled MUST
  // follow subscriptions/listen so the server cannot keep an orphaned stream.
  {
    const std::scoped_lock lock(state->mutex);
    state->releaseListenSend = true;
  }
  state->cv.notify_all();

  {
    std::unique_lock<std::mutex> lock(state->mutex);
    REQUIRE(state->cv.wait_for(lock,
                               kGateTimeout,
                               [&state]() -> bool
                               {
                                 auto listenIt = std::find(state->wireEvents.begin(), state->wireEvents.end(), "listen");
                                 if (listenIt == state->wireEvents.end())
                                 {
                                   return false;
                                 }
                                 return std::find(listenIt + 1, state->wireEvents.end(), "cancelled") != state->wireEvents.end();
                               }));
  }

  client->stop();
}

TEST_CASE("Subscriptions: timed-out listen never leaves an uncancelled stream or touches destroyed asyncWorkPool", "[ext][ext_framework][F1-N-613]")
{
  // Part 1: pre-send timeout with gated non-HTTP send must emit cancel after listen.
  {
    const auto state = std::make_shared<GatedListenTransport::GateState>();
    state->gateListenSend = true;
    state->supportStreamClose = false;

    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<GatedListenTransport>(client, state);
    client->attachTransport(transport);
    client->start();

    JsonValue params = JsonValue::object();
    params["notifications"] = JsonValue::object();
    params["notifications"]["toolsListChanged"] = true;
    mcp::lifecycle::session::RequestOptions listenOptions;
    listenOptions.timeout = std::chrono::milliseconds(50);
    listenOptions.cancelOnTimeout = true;
    auto [listenId, listenFuture] = client->dispatchSubscriptionListen(std::move(params), listenOptions);
    static_cast<void>(listenId);

    {
      std::unique_lock<std::mutex> lock(state->mutex);
      REQUIRE(state->cv.wait_for(lock, kGateTimeout, [&state]() -> bool { return state->listenSendEntered; }));
    }

    REQUIRE(listenFuture.wait_for(kGateTimeout) == std::future_status::ready);
    const auto timedOutResponse = listenFuture.get();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(timedOutResponse));

    {
      const std::scoped_lock lock(state->mutex);
      state->releaseListenSend = true;
    }
    state->cv.notify_all();

    {
      std::unique_lock<std::mutex> lock(state->mutex);
      REQUIRE(state->cv.wait_for(lock,
                                 kGateTimeout,
                                 [&state]() -> bool
                                 {
                                   auto listenIt = std::find(state->wireEvents.begin(), state->wireEvents.end(), "listen");
                                   if (listenIt == state->wireEvents.end())
                                   {
                                     return false;
                                   }
                                   return std::find(listenIt + 1, state->wireEvents.end(), "cancelled") != state->wireEvents.end();
                                 }));
    }
    client->stop();
  }

  // Part 2: HTTP pre-send timeout with gated AccessTokenProvider sends zero HTTP listen requests.
  {
    struct GatedTokenProvider final : public mcp::auth::AccessTokenProvider
    {
      std::mutex mutex;
      std::condition_variable cv;
      bool gateNext = false;
      bool entered = false;
      bool release = false;

      [[nodiscard]] auto accessToken() -> std::optional<std::string> override
      {
        std::unique_lock<std::mutex> lock(mutex);
        if (gateNext)
        {
          gateNext = false;
          entered = true;
          cv.notify_all();
          static_cast<void>(cv.wait_for(lock, kGateTimeout, [this]() -> bool { return release; }));
        }
        return std::string("tok-gated");
      }
      auto handleUnauthorized(const mcp::auth::AccessTokenRejection &) -> void override {}
      [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override { return std::string("ctx-gated"); }
    };

    auto provider = std::make_shared<GatedTokenProvider>();
    const auto listenHttpCalls = std::make_shared<std::atomic<int>>(0);

    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    mcp_http::StreamableHttpClientOptions httpOptions;
    httpOptions.endpointUrl = "https://mcp.example.com/mcp";
    httpOptions.enableGetListen = false;
    httpOptions.accessTokenProvider = provider;
    client->connectHttp(std::move(httpOptions),
                        [listenHttpCalls](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                        {
                          const JsonValue body = JsonValue::parse(request.body);
                          const std::string method = body["method"].as<std::string>();
                          if (method == "server/discover")
                          {
                            JsonValue res = JsonValue::object();
                            res["jsonrpc"] = "2.0";
                            res["id"] = body["id"];
                            res["result"] = JsonValue::object();
                            res["result"]["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
                            res["result"]["supportedVersions"] = JsonValue::array({std::string(kModernVersion)});
                            res["result"]["capabilities"] = JsonValue::object();
                            mcp_http::ServerResponse response;
                            response.statusCode = 200;
                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                            response.body = res.to_string();
                            return response;
                          }
                          if (method == "subscriptions/listen")
                          {
                            ++(*listenHttpCalls);
                          }
                          mcp_http::ServerResponse response;
                          response.statusCode = 500;
                          return response;
                        });
    client->start();

    {
      const std::scoped_lock lock(provider->mutex);
      provider->gateNext = true;
    }

    JsonValue params = JsonValue::object();
    params["notifications"] = JsonValue::object();
    params["notifications"]["toolsListChanged"] = true;
    mcp::lifecycle::session::RequestOptions listenOptions;
    listenOptions.timeout = std::chrono::milliseconds(50);
    listenOptions.cancelOnTimeout = true;
    auto [listenId, listenFuture] = client->dispatchSubscriptionListen(std::move(params), listenOptions);
    static_cast<void>(listenId);

    {
      std::unique_lock<std::mutex> lock(provider->mutex);
      REQUIRE(provider->cv.wait_for(lock, kGateTimeout, [&provider]() -> bool { return provider->entered; }));
    }

    REQUIRE(listenFuture.wait_for(kGateTimeout) == std::future_status::ready);
    const auto timedOutResponse = listenFuture.get();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(timedOutResponse));

    {
      const std::scoped_lock lock(provider->mutex);
      provider->release = true;
    }
    provider->cv.notify_all();

    client->stop();
    REQUIRE(listenHttpCalls->load() == 0);
  }
}

TEST_CASE("Subscriptions: concurrent listen streams are capped and reject excess without sending", "[ext][ext_framework][F1-N-616]")
{
  constexpr std::size_t kDefaultCap = mcp::client::Client::kDefaultMaxConcurrentSubscriptions;
  auto client = mcp::client::Client::create();
  REQUIRE(client->maxConcurrentSubscriptions() == kDefaultCap);
  REQUIRE_THROWS_AS(client->setMaxConcurrentSubscriptions(0U), std::invalid_argument);
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  auto transport = std::make_shared<InProcessListenTransport>(client);
  client->attachTransport(transport);
  client->start();

  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  std::vector<std::shared_ptr<mcp::client::ClientSubscription>> subscriptions;
  subscriptions.reserve(kDefaultCap);
  for (std::size_t index = 0; index < kDefaultCap; ++index)
  {
    subscriptions.push_back(client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {}));
    REQUIRE(subscriptions.back()->isActive());
  }
  REQUIRE(transport->countSentRequests("subscriptions/listen") == kDefaultCap);

  // One past the cap must fail with a clear error without sending another request.
  REQUIRE_THROWS_AS(client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {}), std::runtime_error);
  REQUIRE(transport->countSentRequests("subscriptions/listen") == kDefaultCap);

  // Cancelling one frees a slot for a new subscription.
  subscriptions.back()->cancel();
  subscriptions.pop_back();
  const auto replacement = client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {});
  REQUIRE(replacement->isActive());
  REQUIRE(transport->countSentRequests("subscriptions/listen") == kDefaultCap + 1U);

  client->stop();
}

TEST_CASE("Subscriptions: setMaxConcurrentSubscriptions enforces custom cap and releases slots on cancel", "[ext][ext_framework][F1-P-616]")
{
  auto client = mcp::client::Client::create();
  client->setMaxConcurrentSubscriptions(3U);
  REQUIRE(client->maxConcurrentSubscriptions() == 3U);
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  auto transport = std::make_shared<InProcessListenTransport>(client);
  client->attachTransport(transport);
  client->start();

  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  std::vector<std::shared_ptr<mcp::client::ClientSubscription>> subscriptions;
  for (std::size_t index = 0; index < 3U; ++index)
  {
    subscriptions.push_back(client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {}));
    REQUIRE(subscriptions.back()->isActive());
  }
  REQUIRE_THROWS_AS(client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {}), std::runtime_error);
  REQUIRE(transport->countSentRequests("subscriptions/listen") == 3U);

  subscriptions.front()->cancel();
  subscriptions.erase(subscriptions.begin());
  const auto fourth = client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {});
  REQUIRE(fourth->isActive());
  REQUIRE(transport->countSentRequests("subscriptions/listen") == 4U);

  client->stop();
}

TEST_CASE("Subscriptions: racing short listen timeouts with Client::stop() and destruction never touches destroyed asyncWorkPool", "[ext][ext_framework][F1-P-613]")
{
  for (int iteration = 0; iteration < 25; ++iteration)
  {
    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<InProcessListenTransport>(client);
    client->attachTransport(transport);
    client->start();

    std::vector<std::future<mcp::jsonrpc::Response>> futures;
    futures.reserve(4U);
    for (int subIndex = 0; subIndex < 4; ++subIndex)
    {
      JsonValue params = JsonValue::object();
      params["notifications"] = JsonValue::object();
      params["notifications"]["toolsListChanged"] = true;
      mcp::lifecycle::session::RequestOptions listenOptions;
      listenOptions.timeout = std::chrono::milliseconds(1 + (subIndex * 4));
      listenOptions.cancelOnTimeout = true;
      auto [listenId, listenFuture] = client->dispatchSubscriptionListen(std::move(params), listenOptions);
      static_cast<void>(listenId);
      futures.push_back(std::move(listenFuture));
    }

    std::this_thread::sleep_for(std::chrono::milliseconds((iteration % 5) * 2));
    client->stop();
    client.reset();

    for (auto &future : futures)
    {
      REQUIRE(future.wait_for(kGateTimeout) == std::future_status::ready);
    }
  }
}

TEST_CASE("Lifecycle: dropping last shared_ptr<Client> on any client-owned thread finishes deterministically via waitForDeferredDeletions", "[ext][ext_framework][F1-P-611]")
{
  const std::thread::id mainThreadId = std::this_thread::get_id();

  struct SentinelState
  {
    std::mutex mutex;
    std::atomic<bool> destroyed {false};
    std::thread::id destroyThreadId;
  };

  class DestroySentinel
  {
  public:
    DestroySentinel(std::shared_ptr<SentinelState> state, bool reenterWait)
      : state_(std::move(state))
      , reenterWait_(reenterWait)
    {
    }

    ~DestroySentinel() noexcept
    {
      if (reenterWait_)
      {
        try
        {
          mcp::client::Client::waitForDeferredDeletions();
        }
        catch (...)
        {
        }
      }
      {
        const std::scoped_lock lock(state_->mutex);
        state_->destroyThreadId = std::this_thread::get_id();
      }
      state_->destroyed.store(true);
    }

    DestroySentinel(const DestroySentinel &) = delete;
    auto operator=(const DestroySentinel &) -> DestroySentinel & = delete;
    DestroySentinel(DestroySentinel &&) = delete;
    auto operator=(DestroySentinel &&) -> DestroySentinel & = delete;

  private:
    std::shared_ptr<SentinelState> state_;
    bool reenterWait_ = false;
  };

  auto attachSentinel = [](const std::shared_ptr<mcp::client::Client> &client, bool reenterWait = false) -> std::shared_ptr<SentinelState>
  {
    auto state = std::make_shared<SentinelState>();
    auto sentinel = std::make_shared<DestroySentinel>(state, reenterWait);
    client->registerNotificationHandler("lifecycle/destroy-sentinel",
                                        [sentinel = std::move(sentinel)](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                        { static_cast<void>(sentinel); });
    return state;
  };

  struct DropGate
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool mainDropped = false;
    bool workerDropped = false;
    std::thread::id dropThreadId;
  };

  class DropOnDtor
  {
  public:
    DropOnDtor(std::shared_ptr<std::shared_ptr<mcp::client::Client>> slot, std::shared_ptr<DropGate> gate)
      : slot_(std::move(slot))
      , gate_(std::move(gate))
    {
    }

    ~DropOnDtor() noexcept
    {
      {
        std::unique_lock<std::mutex> lock(gate_->mutex);
        static_cast<void>(gate_->cv.wait_for(lock, kGateTimeout, [this]() -> bool { return gate_->mainDropped; }));
      }
      const std::thread::id dropperThread = std::this_thread::get_id();
      slot_->reset();
      {
        const std::scoped_lock lock(gate_->mutex);
        gate_->dropThreadId = dropperThread;
        gate_->workerDropped = true;
      }
      gate_->cv.notify_all();
    }

    DropOnDtor(const DropOnDtor &) = delete;
    auto operator=(const DropOnDtor &) -> DropOnDtor & = delete;
    DropOnDtor(DropOnDtor &&) = delete;
    auto operator=(DropOnDtor &&) -> DropOnDtor & = delete;

  private:
    std::shared_ptr<std::shared_ptr<mcp::client::Client>> slot_;
    std::shared_ptr<DropGate> gate_;
  };

  SECTION("1. callbackDispatchPool_ (sendRequestAsync callback) + re-entrant waitForDeferredDeletions")
  {
    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<InProcessListenTransport>(client);
    client->attachTransport(transport);
    client->start();
    const auto sentinel = attachSentinel(client, true);

    const auto gate = std::make_shared<DropGate>();
    const auto clientSlot = std::make_shared<std::shared_ptr<mcp::client::Client>>(client);

    client->sendRequestAsync("tools/list",
                             JsonValue::object(),
                             [clientSlot, gate](const mcp::jsonrpc::Response &) -> void
                             {
                               {
                                 std::unique_lock<std::mutex> lock(gate->mutex);
                                 static_cast<void>(gate->cv.wait_for(lock, kGateTimeout, [&gate]() -> bool { return gate->mainDropped; }));
                               }
                               const std::thread::id dropperThread = std::this_thread::get_id();
                               clientSlot->reset();
                               {
                                 const std::scoped_lock lock(gate->mutex);
                                 gate->dropThreadId = dropperThread;
                                 gate->workerDropped = true;
                               }
                               gate->cv.notify_all();
                             });

    client.reset();
    REQUIRE_FALSE(sentinel->destroyed.load());
    {
      const std::scoped_lock lock(gate->mutex);
      gate->mainDropped = true;
    }
    gate->cv.notify_all();

    {
      std::unique_lock<std::mutex> lock(gate->mutex);
      REQUIRE(gate->cv.wait_for(lock, kGateTimeout, [&gate]() -> bool { return gate->workerDropped; }));
      REQUIRE(gate->dropThreadId != mainThreadId);
    }
    mcp::client::Client::waitForDeferredDeletions();
    REQUIRE(sentinel->destroyed.load());
    {
      const std::scoped_lock lock(sentinel->mutex);
      REQUIRE(sentinel->destroyThreadId != mainThreadId);
    }
  }

  SECTION("2. asyncWorkPool_ (listen timeout callback)")
  {
    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<InProcessListenTransport>(client);
    client->attachTransport(transport);
    client->start();
    const auto sentinel = attachSentinel(client);

    const auto gate = std::make_shared<DropGate>();
    const auto clientSlot = std::make_shared<std::shared_ptr<mcp::client::Client>>(client);
    auto dropper = std::make_shared<DropOnDtor>(clientSlot, gate);

    JsonValue params = JsonValue::object();
    params["notifications"] = JsonValue::object();
    params["notifications"]["toolsListChanged"] = true;
    mcp::lifecycle::session::RequestOptions listenOptions;
    listenOptions.timeout = std::chrono::milliseconds(40);
    listenOptions.cancelOnTimeout = true;
    auto [listenId, listenFuture] = client->dispatchSubscriptionListen(
      std::move(params),
      listenOptions,
      [dropper = std::move(dropper)](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { static_cast<void>(dropper); });
    static_cast<void>(listenId);

    client.reset();
    REQUIRE_FALSE(sentinel->destroyed.load());
    {
      const std::scoped_lock lock(gate->mutex);
      gate->mainDropped = true;
    }
    gate->cv.notify_all();

    REQUIRE(listenFuture.wait_for(kGateTimeout) == std::future_status::ready);
    {
      std::unique_lock<std::mutex> lock(gate->mutex);
      REQUIRE(gate->cv.wait_for(lock, kGateTimeout, [&gate]() -> bool { return gate->workerDropped; }));
      REQUIRE(gate->dropThreadId != mainThreadId);
    }
    mcp::client::Client::waitForDeferredDeletions();
    REQUIRE(sentinel->destroyed.load());
    {
      const std::scoped_lock lock(sentinel->mutex);
      REQUIRE(sentinel->destroyThreadId != mainThreadId);
    }
  }

  SECTION("3. SubscriptionWorker thread")
  {
    const auto gate = std::make_shared<DropGate>();
    const auto workerEntered = std::make_shared<std::atomic<bool>>(false);

    class SubWorkerDropTransport final : public mcp::transport::Transport
    {
    public:
      SubWorkerDropTransport(std::weak_ptr<mcp::client::Client> client, std::shared_ptr<DropGate> gate, std::shared_ptr<std::atomic<bool>> workerEntered)
        : client_(std::move(client))
        , gate_(std::move(gate))
        , workerEntered_(std::move(workerEntered))
      {
      }

      auto attach(std::weak_ptr<mcp::Session>) -> void override {}
      auto start() -> void override { running_.store(true); }
      auto stop() noexcept -> void override
      {
        running_.store(false);
        {
          const std::scoped_lock lock(gate_->mutex);
          gate_->mainDropped = true;
        }
        gate_->cv.notify_all();
      }
      auto isRunning() const noexcept -> bool override { return running_.load(); }
      auto send(mcp::jsonrpc::Message message) -> void override
      {
        if (!std::holds_alternative<mcp::jsonrpc::Request>(message))
        {
          return;
        }
        const auto &request = std::get<mcp::jsonrpc::Request>(message);
        if (request.method == "server/discover")
        {
          if (const auto client = client_.lock())
          {
            JsonValue res = JsonValue::object();
            res["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
            res["supportedVersions"] = JsonValue::array({std::string(kModernVersion)});
            res["capabilities"] = JsonValue::object();
            res["capabilities"]["tools"] = JsonValue::object();
            res["capabilities"]["tools"]["listChanged"] = true;
            static_cast<void>(client->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(request.id, std::move(res))));
          }
          return;
        }
        if (request.method == "subscriptions/listen")
        {
          auto makeSubMeta = [&request]() -> JsonValue
          {
            JsonValue meta = JsonValue::object();
            if (std::holds_alternative<std::int64_t>(request.id))
            {
              meta[std::string(mcp::sdk::kMetaSubscriptionIdKey)] = std::get<std::int64_t>(request.id);
            }
            else
            {
              meta[std::string(mcp::sdk::kMetaSubscriptionIdKey)] = std::get<std::string>(request.id);
            }
            return meta;
          };
          {
            const std::scoped_lock lock(gate_->mutex);
            workerEntered_->store(true);
          }
          gate_->cv.notify_all();

          {
            std::unique_lock<std::mutex> lock(gate_->mutex);
            static_cast<void>(gate_->cv.wait_for(lock, kGateTimeout, [this]() -> bool { return gate_->mainDropped; }));
          }
          {
            if (const auto client = client_.lock())
            {
              mcp::jsonrpc::Notification event;
              event.method = "notifications/tools/list_changed";
              event.params = JsonValue::object();
              (*event.params)["_meta"] = makeSubMeta();
              client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {std::move(event)});
            }
          }
          // Local `client` shared_ptr has now dropped on SubscriptionWorker,
          // enqueueing deferred deletion before we notify main.
          {
            const std::scoped_lock lock(gate_->mutex);
            gate_->dropThreadId = std::this_thread::get_id();
            gate_->workerDropped = true;
          }
          gate_->cv.notify_all();
        }
      }

    private:
      std::weak_ptr<mcp::client::Client> client_;
      std::shared_ptr<DropGate> gate_;
      std::shared_ptr<std::atomic<bool>> workerEntered_;
      std::atomic<bool> running_ {false};
    };

    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<SubWorkerDropTransport>(client, gate, workerEntered);
    client->attachTransport(transport);
    client->start();
    const auto sentinel = attachSentinel(client);

    const auto clientSlot = std::make_shared<std::shared_ptr<mcp::client::Client>>(client);
    JsonValue params = JsonValue::object();
    params["notifications"] = JsonValue::object();
    params["notifications"]["toolsListChanged"] = true;
    auto [listenId, listenFuture] = client->dispatchSubscriptionListen(
      std::move(params), {}, [clientSlot](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { clientSlot->reset(); });
    static_cast<void>(listenId);
    static_cast<void>(listenFuture);

    {
      std::unique_lock<std::mutex> lock(gate->mutex);
      REQUIRE(gate->cv.wait_for(lock, kGateTimeout, [&workerEntered]() -> bool { return workerEntered->load(); }));
    }

    transport.reset();
    client.reset();
    REQUIRE_FALSE(sentinel->destroyed.load());
    {
      const std::scoped_lock lock(gate->mutex);
      gate->mainDropped = true;
    }
    gate->cv.notify_all();

    {
      std::unique_lock<std::mutex> lock(gate->mutex);
      REQUIRE(gate->cv.wait_for(lock, kGateTimeout, [&gate]() -> bool { return gate->workerDropped; }));
      REQUIRE(gate->dropThreadId != mainThreadId);
    }
    mcp::client::Client::waitForDeferredDeletions();
    REQUIRE(sentinel->destroyed.load());
    {
      const std::scoped_lock lock(sentinel->mutex);
      REQUIRE(sentinel->destroyThreadId != mainThreadId);
    }
  }

  SECTION("4. Subprocess stdio readerLoop_")
  {
    const auto gate = std::make_shared<DropGate>();

    mcp::transport::StdioClientOptions stdioOptions;
    stdioOptions.executablePath = std::string(MCP_TEST_MATRIX_STDIO_SERVER_PATH);
    stdioOptions.arguments = {"--server-revision", std::string(kModernVersion), "--enable-exit-notification"};

    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    client->connectStdio(stdioOptions);
    client->start();
    const auto sentinel = attachSentinel(client);

    const auto clientSlot = std::make_shared<std::shared_ptr<mcp::client::Client>>(client);
    auto dropper = std::make_shared<DropOnDtor>(clientSlot, gate);
    client->registerSubscriptionHandler(
      "reader-drop-handler", [dropper = std::move(dropper)](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { static_cast<void>(dropper); });

    client->sendNotification("test/exit_now", JsonValue::object());
    client.reset();
    REQUIRE_FALSE(sentinel->destroyed.load());
    {
      const std::scoped_lock lock(gate->mutex);
      gate->mainDropped = true;
    }
    gate->cv.notify_all();

    {
      std::unique_lock<std::mutex> lock(gate->mutex);
      REQUIRE(gate->cv.wait_for(lock, kGateTimeout, [&gate]() -> bool { return gate->workerDropped; }));
      REQUIRE(gate->dropThreadId != mainThreadId);
    }
    mcp::client::Client::waitForDeferredDeletions();
    REQUIRE(sentinel->destroyed.load());
    {
      const std::scoped_lock lock(sentinel->mutex);
      REQUIRE(sentinel->destroyThreadId != mainThreadId);
    }
  }

  SECTION("5. Router::timeoutPool_")
  {
    const auto gate = std::make_shared<DropGate>();

    class TimeoutDropTransport final : public mcp::transport::Transport
    {
    public:
      TimeoutDropTransport(std::weak_ptr<mcp::client::Client> client, std::shared_ptr<std::shared_ptr<mcp::client::Client>> slot, std::shared_ptr<DropGate> gate)
        : client_(std::move(client))
        , slot_(std::move(slot))
        , gate_(std::move(gate))
      {
      }

      auto attach(std::weak_ptr<mcp::Session>) -> void override {}
      auto start() -> void override { running_.store(true); }
      auto stop() noexcept -> void override { running_.store(false); }
      auto isRunning() const noexcept -> bool override { return running_.load(); }
      auto send(mcp::jsonrpc::Message message) -> void override
      {
        if (std::holds_alternative<mcp::jsonrpc::Request>(message))
        {
          const auto &request = std::get<mcp::jsonrpc::Request>(message);
          if (request.method == "initialize")
          {
            if (const auto client = client_.lock())
            {
              JsonValue res = JsonValue::object();
              res["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
              res["capabilities"] = JsonValue::object();
              res["serverInfo"] = JsonValue::object();
              res["serverInfo"]["name"] = "timeout-drop-test";
              res["serverInfo"]["version"] = "1.0.0";
              static_cast<void>(client->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(request.id, std::move(res))));
            }
          }
          return;
        }
        if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
        {
          const auto &notif = std::get<mcp::jsonrpc::Notification>(message);
          if (notif.method == mcp::util::cancellation::kCancelledNotificationMethod)
          {
            {
              std::unique_lock<std::mutex> lock(gate_->mutex);
              static_cast<void>(gate_->cv.wait_for(lock, kGateTimeout, [this]() -> bool { return gate_->mainDropped; }));
            }
            const std::thread::id dropperThread = std::this_thread::get_id();
            slot_->reset();
            {
              const std::scoped_lock lock(gate_->mutex);
              gate_->dropThreadId = dropperThread;
              gate_->workerDropped = true;
            }
            gate_->cv.notify_all();
          }
        }
      }

    private:
      std::weak_ptr<mcp::client::Client> client_;
      std::shared_ptr<std::shared_ptr<mcp::client::Client>> slot_;
      std::shared_ptr<DropGate> gate_;
      std::atomic<bool> running_ {false};
    };

    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kLegacy);
    const auto clientSlot = std::make_shared<std::shared_ptr<mcp::client::Client>>(client);
    auto transport = std::make_shared<TimeoutDropTransport>(client, clientSlot, gate);
    client->attachTransport(transport);
    client->start();
    const auto sentinel = attachSentinel(client);

    const auto initResponse = client->initialize().get();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initResponse));

    mcp::lifecycle::session::RequestOptions pingOptions;
    pingOptions.timeout = std::chrono::milliseconds(40);
    pingOptions.cancelOnTimeout = true;
    auto pingFuture = client->sendRequest("ping", JsonValue::object(), pingOptions);

    transport.reset();
    client.reset();
    REQUIRE_FALSE(sentinel->destroyed.load());
    {
      const std::scoped_lock lock(gate->mutex);
      gate->mainDropped = true;
    }
    gate->cv.notify_all();

    REQUIRE(pingFuture.wait_for(kGateTimeout) == std::future_status::ready);
    {
      std::unique_lock<std::mutex> lock(gate->mutex);
      REQUIRE(gate->cv.wait_for(lock, kGateTimeout, [&gate]() -> bool { return gate->workerDropped; }));
      REQUIRE(gate->dropThreadId != mainThreadId);
    }
    mcp::client::Client::waitForDeferredDeletions();
    REQUIRE(sentinel->destroyed.load());
    {
      const std::scoped_lock lock(sentinel->mutex);
      REQUIRE(sentinel->destroyThreadId != mainThreadId);
    }
  }

  SECTION("6. StreamableHttpClientTransport GET listen inboundLoop_")
  {
    const auto gate = std::make_shared<DropGate>();
    const auto getCount = std::make_shared<std::atomic<int>>(0);

    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kLegacy);
    const auto sentinel = attachSentinel(client);
    const auto clientSlot = std::make_shared<std::shared_ptr<mcp::client::Client>>(client);

    client->registerNotificationHandler("notifications/test/http_drop",
                                        [clientSlot, gate](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                        {
                                          const std::thread::id dropperThread = std::this_thread::get_id();
                                          clientSlot->reset();
                                          {
                                            const std::scoped_lock lock(gate->mutex);
                                            gate->dropThreadId = dropperThread;
                                            gate->workerDropped = true;
                                          }
                                          gate->cv.notify_all();
                                        });

    mcp_http::StreamableHttpClientOptions httpOptions;
    httpOptions.endpointUrl = "https://mcp.example.com/mcp";
    httpOptions.enableGetListen = true;
    httpOptions.defaultRetryMilliseconds = 0U;
    httpOptions.serializeExecutorCalls = false;
    client->connectHttp(std::move(httpOptions),
                        [gate, getCount](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                        {
                          if (request.method == mcp_http::ServerRequestMethod::kDelete)
                          {
                            mcp_http::ServerResponse deleted;
                            deleted.statusCode = 200;
                            return deleted;
                          }
                          if (request.method == mcp_http::ServerRequestMethod::kGet)
                          {
                            if (getCount->fetch_add(1) > 0)
                            {
                              mcp_http::ServerResponse notFound;
                              notFound.statusCode = 404;
                              return notFound;
                            }
                            {
                              std::unique_lock<std::mutex> lock(gate->mutex);
                              static_cast<void>(gate->cv.wait_for(lock, kGateTimeout, [&gate]() -> bool { return gate->mainDropped; }));
                            }
                            JsonValue notif = JsonValue::object();
                            notif["jsonrpc"] = "2.0";
                            notif["method"] = "notifications/test/http_drop";
                            notif["params"] = JsonValue::object();
                            mcp_http::ServerResponse sse;
                            sse.statusCode = 200;
                            mcp_http::setHeader(sse.headers, mcp_http::kHeaderContentType, "text/event-stream");
                            sse.body = "retry: 1\ndata: " + notif.to_string() + "\n\n";
                            return sse;
                          }
                          const JsonValue body = JsonValue::parse(request.body);
                          const std::string method = body["method"].as<std::string>();
                          if (method == "initialize")
                          {
                            JsonValue env = JsonValue::object();
                            env["jsonrpc"] = "2.0";
                            env["id"] = body["id"];
                            env["result"] = JsonValue::object();
                            env["result"]["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
                            env["result"]["capabilities"] = JsonValue::object();
                            env["result"]["serverInfo"] = JsonValue::object();
                            env["result"]["serverInfo"]["name"] = "http-inbound-drop";
                            env["result"]["serverInfo"]["version"] = "1.0.0";
                            mcp_http::ServerResponse response;
                            response.statusCode = 200;
                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                            mcp_http::setHeader(response.headers, mcp_http::kHeaderMcpSessionId, "sess-drop-1");
                            response.body = env.to_string();
                            return response;
                          }
                          mcp_http::ServerResponse accepted;
                          accepted.statusCode = 202;
                          return accepted;
                        });
    client->start();

    const auto initResponse = client->initialize().get();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initResponse));

    client.reset();
    REQUIRE_FALSE(sentinel->destroyed.load());
    {
      const std::scoped_lock lock(gate->mutex);
      gate->mainDropped = true;
    }
    gate->cv.notify_all();

    {
      std::unique_lock<std::mutex> lock(gate->mutex);
      REQUIRE(gate->cv.wait_for(lock, kGateTimeout, [&gate]() -> bool { return gate->workerDropped; }));
      REQUIRE(gate->dropThreadId != mainThreadId);
    }
    mcp::client::Client::waitForDeferredDeletions();
    REQUIRE(sentinel->destroyed.load());
    {
      const std::scoped_lock lock(sentinel->mutex);
      REQUIRE(sentinel->destroyThreadId != mainThreadId);
    }
  }
}

TEST_CASE("Lifecycle: Router::abortInFlightRequest and abortAllInFlightRequests resolve pending futures cleanly", "[ext][ext_framework][F1-P-617]")
{
  mcp::jsonrpc::Router router;
  router.setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message) -> void {});

  mcp::jsonrpc::Request req1;
  req1.id = std::int64_t {101};
  req1.method = "ping";
  auto fut1 = router.sendRequest(mcp::jsonrpc::RequestContext {}, req1);

  mcp::jsonrpc::Request req2;
  req2.id = std::int64_t {102};
  req2.method = "ping";
  auto fut2 = router.sendRequest(mcp::jsonrpc::RequestContext {}, req2);

  mcp::jsonrpc::Request req3;
  req3.id = std::int64_t {103};
  req3.method = "ping";
  auto fut3 = router.sendRequest(mcp::jsonrpc::RequestContext {}, req3);

  REQUIRE(router.abortInFlightRequest(req1.id, "single-abort"));
  REQUIRE_FALSE(router.abortInFlightRequest(req1.id, "already-aborted"));
  REQUIRE(fut1.wait_for(kGateTimeout) == std::future_status::ready);
  const auto resp1 = fut1.get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(resp1));
  REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(resp1).error.message == "single-abort");

  REQUIRE(router.abortAllInFlightRequests("bulk-abort") == 2U);
  REQUIRE(router.abortAllInFlightRequests("none-left") == 0U);
  REQUIRE(fut2.wait_for(kGateTimeout) == std::future_status::ready);
  REQUIRE(fut3.wait_for(kGateTimeout) == std::future_status::ready);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(fut2.get()));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(fut3.get()));
}

TEST_CASE("Lifecycle: legacy-mode timeout, early send rejection, and stop() clean up per-request state without leaking or hanging", "[ext][ext_framework][F1-N-617]")
{
  class LegacyFaultTransport final : public mcp::transport::Transport
  {
  public:
    explicit LegacyFaultTransport(std::weak_ptr<mcp::client::Client> client)
      : client_(std::move(client))
    {
    }

    auto attach(std::weak_ptr<mcp::Session>) -> void override {}
    auto start() -> void override { running_.store(true); }
    auto stop() noexcept -> void override { running_.store(false); }
    auto isRunning() const noexcept -> bool override { return running_.load(); }
    auto setFailNextSend(bool fail) -> void { failNextSend_.store(fail); }

    auto send(mcp::jsonrpc::Message message) -> void override
    {
      if (!std::holds_alternative<mcp::jsonrpc::Request>(message))
      {
        return;
      }
      const auto &request = std::get<mcp::jsonrpc::Request>(message);
      const auto client = client_.lock();
      if (!client)
      {
        return;
      }
      if (request.method == "initialize")
      {
        JsonValue res = JsonValue::object();
        res["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
        res["capabilities"] = JsonValue::object();
        res["serverInfo"] = JsonValue::object();
        res["serverInfo"]["name"] = "legacy-fault-test";
        res["serverInfo"]["version"] = "1.0.0";
        static_cast<void>(client->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(request.id, std::move(res))));
        return;
      }
      if (failNextSend_.exchange(false))
      {
        throw std::runtime_error("simulated early transport rejection");
      }
      if (request.method == "tools/list")
      {
        JsonValue res = JsonValue::object();
        res["tools"] = JsonValue::array();
        static_cast<void>(client->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(request.id, std::move(res))));
      }
      // Other methods (e.g. "ping") intentionally never answer to exercise timeout & stop() abort.
    }

  private:
    std::weak_ptr<mcp::client::Client> client_;
    std::atomic<bool> running_ {false};
    std::atomic<bool> failNextSend_ {false};
  };

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kLegacy);
  auto transport = std::make_shared<LegacyFaultTransport>(client);
  client->attachTransport(transport);
  client->start();

  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(client->initialize().get()));

  // 1. Repeated early send rejections in legacy mode must clean up per-request state.
  for (int i = 0; i < 8; ++i)
  {
    transport->setFailNextSend(true);
    const auto failed = client->sendRequest("tools/list", JsonValue::object()).get();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(failed));
  }

  // 2. Repeated legacy timeouts must settle cleanly and not block subsequent requests.
  for (int i = 0; i < 4; ++i)
  {
    mcp::lifecycle::session::RequestOptions opts;
    opts.timeout = std::chrono::milliseconds(25);
    opts.cancelOnTimeout = false;
    const auto timedOut = client->sendRequest("ping", JsonValue::object(), opts).get();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(timedOut));
  }

  // Subsequent request still succeeds cleanly.
  const auto ok = client->sendRequest("tools/list", JsonValue::object()).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(ok));

  // 3. Long-timeout pending legacy requests are aborted immediately by Client::stop().
  mcp::lifecycle::session::RequestOptions longOpts;
  longOpts.timeout = std::chrono::seconds(60);
  longOpts.cancelOnTimeout = false;
  auto pending = client->sendRequest("ping", JsonValue::object(), longOpts);

  const auto stopStart = std::chrono::steady_clock::now();
  client->stop();
  REQUIRE(pending.wait_for(kGateTimeout) == std::future_status::ready);
  const auto elapsed = std::chrono::steady_clock::now() - stopStart;
  REQUIRE(elapsed < std::chrono::seconds(5));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(pending.get()));
}

namespace
{

struct PreMainDestroyState
{
  std::mutex mutex;
  std::condition_variable cv;
  bool mainDropped = false;
  std::atomic<bool> destroyed {false};
};

class PreMainDestroySentinel
{
public:
  explicit PreMainDestroySentinel(std::shared_ptr<PreMainDestroyState> state)
    : state_(std::move(state))
  {
  }

  ~PreMainDestroySentinel() noexcept
  {
    if (state_)
    {
      {
        const std::scoped_lock lock(state_->mutex);
        state_->destroyed.store(true);
      }
      state_->cv.notify_all();
    }
  }

  PreMainDestroySentinel(const PreMainDestroySentinel &) = delete;
  auto operator=(const PreMainDestroySentinel &) -> PreMainDestroySentinel & = delete;
  PreMainDestroySentinel(PreMainDestroySentinel &&) = delete;
  auto operator=(PreMainDestroySentinel &&) -> PreMainDestroySentinel & = delete;

private:
  std::shared_ptr<PreMainDestroyState> state_;
};

// Constructed before main() so static destruction runs AFTER any function-local
// static initialized inside Client::create() during a test.
struct PreMainStaticClientHolder
{
  std::shared_ptr<mcp::client::Client> client;
  std::weak_ptr<mcp::Session> weakSession;
  std::shared_ptr<PreMainDestroyState> state;

  ~PreMainStaticClientHolder() noexcept
  {
    if (!client || !state)
    {
      return;
    }

    client.reset();
    {
      const std::scoped_lock lock(state->mutex);
      state->mainDropped = true;
    }
    state->cv.notify_all();

    bool finished = false;
    {
      std::unique_lock<std::mutex> lock(state->mutex);
      finished = state->cv.wait_for(lock, std::chrono::seconds(5), [this]() -> bool { return state->destroyed.load(); });
    }
    if (!finished)
    {
      std::_Exit(97);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!weakSession.expired() && std::chrono::steady_clock::now() < deadline)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
};

PreMainStaticClientHolder gPreMainStaticClientHolder;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

auto makeLegacyInitHttpResponse(const JsonValue &id, std::string sessionId) -> mcp_http::ServerResponse
{
  JsonValue env = JsonValue::object();
  env["jsonrpc"] = "2.0";
  env["id"] = id;
  env["result"] = JsonValue::object();
  env["result"]["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  env["result"]["capabilities"] = JsonValue::object();
  env["result"]["serverInfo"] = JsonValue::object();
  env["result"]["serverInfo"]["name"] = "test-http-server";
  env["result"]["serverInfo"]["version"] = "1.0.0";

  mcp_http::ServerResponse response;
  response.statusCode = 200;
  mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
  mcp_http::setHeader(response.headers, mcp_http::kHeaderMcpSessionId, std::move(sessionId));
  response.body = env.to_string();
  return response;
}

}  // namespace

TEST_CASE("Lifecycle: waitForDeferredDeletions throws logic_error on every client- and router-owned thread", "[ext][ext_framework][F1-N-890]")
{
  struct ProbeOutcome
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool threwLogicError = false;
  };

  auto probeWait = [](const std::shared_ptr<ProbeOutcome> &outcome) -> void
  {
    bool threw = false;
    try
    {
      mcp::client::Client::waitForDeferredDeletions();
    }
    catch (const std::logic_error &)
    {
      threw = true;
    }
    catch (...)
    {
      threw = false;
    }
    {
      const std::scoped_lock lock(outcome->mutex);
      outcome->threwLogicError = threw;
      outcome->done = true;
    }
    outcome->cv.notify_all();
  };

  SECTION("1. sendRequestAsync callback (handler executor)")
  {
    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<InProcessListenTransport>(client);
    client->attachTransport(transport);
    client->start();

    const auto outcome = std::make_shared<ProbeOutcome>();
    client->sendRequestAsync("tools/list", JsonValue::object(), [outcome, probeWait](const mcp::jsonrpc::Response &) -> void { probeWait(outcome); });

    {
      std::unique_lock<std::mutex> lock(outcome->mutex);
      REQUIRE(outcome->cv.wait_for(lock, kGateTimeout, [&outcome]() -> bool { return outcome->done; }));
      // A response callback runs on the runtime's handler executor, which no client owns:
      // waitForDeferredDeletions() does not throw there.
      REQUIRE_FALSE(outcome->threwLogicError);
    }
    client->stop();
  }

  SECTION("2. task-augmented sampling handler (handler executor)")
  {
    auto client = mcp::client::Client::create();
    auto transport = std::make_shared<InProcessListenTransport>(client);
    client->attachTransport(transport);

    mcp::lifecycle::session::SamplingCapability samplingCap;
    mcp::lifecycle::session::TasksCapability tasksCap;
    tasksCap.samplingCreateMessage = true;
    mcp::client::ClientInitializeConfiguration initConfig;
    initConfig.capabilities = mcp::lifecycle::session::ClientCapabilities(std::nullopt, samplingCap, std::nullopt, tasksCap, std::nullopt);
    client->setInitializeConfiguration(std::move(initConfig));
    client->start();

    const auto outcome = std::make_shared<ProbeOutcome>();
    client->setSamplingCreateMessageHandler(
      [outcome, probeWait](const mcp::client::SamplingCreateMessageContext &, const JsonValue &) -> std::optional<JsonValue>
      {
        probeWait(outcome);
        return std::nullopt;
      });

    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(client->initialize().get()));
    mcp::jsonrpc::Request samplingReq;
    samplingReq.id = std::int64_t {77};
    samplingReq.method = "sampling/createMessage";
    samplingReq.params = JsonValue::parse(R"({"messages":[{"role":"user","content":{"type":"text","text":"hi"}}],"maxTokens":16,"task":{}})");
    const auto taskResp = client->handleRequest(mcp::jsonrpc::RequestContext {}, samplingReq).get();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(taskResp));

    {
      std::unique_lock<std::mutex> lock(outcome->mutex);
      REQUIRE(outcome->cv.wait_for(lock, kGateTimeout, [&outcome]() -> bool { return outcome->done; }));
      // The work of a task-augmented request runs on the runtime's handler executor (plan decision
      // D4), which no client owns: waitForDeferredDeletions() does not throw there.
      REQUIRE_FALSE(outcome->threwLogicError);
    }
    client->stop();
  }

  SECTION("3. SubscriptionWorker thread")
  {
    const auto outcome = std::make_shared<ProbeOutcome>();

    class SubProbeTransport final : public mcp::transport::Transport
    {
    public:
      SubProbeTransport(std::weak_ptr<mcp::client::Client> client, std::shared_ptr<ProbeOutcome> outcome, std::function<void(const std::shared_ptr<ProbeOutcome> &)> probe)
        : client_(std::move(client))
        , outcome_(std::move(outcome))
        , probe_(std::move(probe))
      {
      }
      auto attach(std::weak_ptr<mcp::Session>) -> void override {}
      auto start() -> void override { running_.store(true); }
      auto stop() noexcept -> void override { running_.store(false); }
      auto isRunning() const noexcept -> bool override { return running_.load(); }
      auto send(mcp::jsonrpc::Message message) -> void override
      {
        if (!std::holds_alternative<mcp::jsonrpc::Request>(message))
        {
          return;
        }
        const auto &req = std::get<mcp::jsonrpc::Request>(message);
        if (req.method == "server/discover")
        {
          if (const auto c = client_.lock())
          {
            JsonValue res = JsonValue::object();
            res["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
            res["supportedVersions"] = JsonValue::array({std::string(kModernVersion)});
            res["capabilities"] = JsonValue::object();
            static_cast<void>(c->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(req.id, std::move(res))));
          }
          return;
        }
        if (req.method == "subscriptions/listen")
        {
          probe_(outcome_);
          throw std::runtime_error("done");
        }
      }

    private:
      std::weak_ptr<mcp::client::Client> client_;
      std::shared_ptr<ProbeOutcome> outcome_;
      std::function<void(const std::shared_ptr<ProbeOutcome> &)> probe_;
      std::atomic<bool> running_ {false};
    };

    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<SubProbeTransport>(client, outcome, probeWait);
    client->attachTransport(transport);
    client->start();

    JsonValue params = JsonValue::object();
    params["notifications"] = JsonValue::object();
    auto [listenId, listenFuture] = client->dispatchSubscriptionListen(std::move(params));
    static_cast<void>(listenId);

    {
      std::unique_lock<std::mutex> lock(outcome->mutex);
      REQUIRE(outcome->cv.wait_for(lock, kGateTimeout, [&outcome]() -> bool { return outcome->done; }));
      REQUIRE(outcome->threwLogicError);
    }
    REQUIRE(listenFuture.wait_for(kGateTimeout) == std::future_status::ready);
    client->stop();
  }

  SECTION("4. stdio notification handler (handler executor)")
  {
    const auto outcome = std::make_shared<ProbeOutcome>();

    mcp::transport::StdioClientOptions stdioOptions;
    stdioOptions.executablePath = std::string(MCP_TEST_MATRIX_STDIO_SERVER_PATH);
    stdioOptions.arguments = {"--server-revision", std::string(kModernVersion), "--notify-before-discover"};

    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    client->registerNotificationHandler("test/before_discover",
                                        [outcome, probeWait](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { probeWait(outcome); });
    client->connectStdio(stdioOptions);
    client->start();

    {
      std::unique_lock<std::mutex> lock(outcome->mutex);
      REQUIRE(outcome->cv.wait_for(lock, kGateTimeout, [&outcome]() -> bool { return outcome->done; }));
      // Notification handlers left the stdio reader thread for the handler executor (plan decision D4).
      REQUIRE_FALSE(outcome->threwLogicError);
    }
    client->stop();
  }

  SECTION("5. HTTP GET listen notification handler (handler executor)")
  {
    const auto outcome = std::make_shared<ProbeOutcome>();
    const auto sentNotif = std::make_shared<std::atomic<bool>>(false);

    auto client = mcp::client::Client::create();
    client->registerNotificationHandler("test/http_wait_probe",
                                        [outcome, probeWait](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { probeWait(outcome); });

    mcp_http::StreamableHttpClientOptions httpOptions;
    httpOptions.endpointUrl = "https://mcp.example.com/mcp";
    httpOptions.enableGetListen = true;
    httpOptions.defaultRetryMilliseconds = 1;
    client->connectHttp(std::move(httpOptions),
                        [sentNotif](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                        {
                          if (request.method == mcp_http::ServerRequestMethod::kDelete)
                          {
                            mcp_http::ServerResponse del;
                            del.statusCode = 200;
                            return del;
                          }
                          if (request.method == mcp_http::ServerRequestMethod::kGet)
                          {
                            if (!sentNotif->exchange(true))
                            {
                              mcp_http::ServerResponse sse;
                              sse.statusCode = 200;
                              mcp_http::setHeader(sse.headers, mcp_http::kHeaderContentType, "text/event-stream");
                              sse.body = "data: {\"jsonrpc\":\"2.0\",\"method\":\"test/http_wait_probe\",\"params\":{}}\n\n";
                              return sse;
                            }
                            mcp_http::ServerResponse gone;
                            gone.statusCode = 404;
                            return gone;
                          }
                          const JsonValue body = JsonValue::parse(request.body);
                          if (body["method"].as<std::string>() == "initialize")
                          {
                            return makeLegacyInitHttpResponse(body["id"], "sess-wait-probe");
                          }
                          mcp_http::ServerResponse ok;
                          ok.statusCode = 202;
                          return ok;
                        });
    client->start();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(client->initialize().get()));

    {
      std::unique_lock<std::mutex> lock(outcome->mutex);
      REQUIRE(outcome->cv.wait_for(lock, kGateTimeout, [&outcome]() -> bool { return outcome->done; }));
      // Notification handlers left the listen loop thread for the handler executor (plan decision D4).
      REQUIRE_FALSE(outcome->threwLogicError);
    }
    client->stop();
  }

  SECTION("6. Router timeoutPool_ worker thread")
  {
    const auto outcome = std::make_shared<ProbeOutcome>();

    class FailCancelTransport final : public mcp::transport::Transport
    {
    public:
      explicit FailCancelTransport(std::weak_ptr<mcp::client::Client> client)
        : client_(std::move(client))
      {
      }
      auto attach(std::weak_ptr<mcp::Session>) -> void override {}
      auto start() -> void override { running_.store(true); }
      auto stop() noexcept -> void override { running_.store(false); }
      auto isRunning() const noexcept -> bool override { return running_.load(); }
      auto send(mcp::jsonrpc::Message message) -> void override
      {
        if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
        {
          throw std::runtime_error("cancel send failed");
        }
        const auto &req = std::get<mcp::jsonrpc::Request>(message);
        if (req.method == "server/discover")
        {
          if (const auto c = client_.lock())
          {
            JsonValue res = JsonValue::object();
            res["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
            res["supportedVersions"] = JsonValue::array({std::string(kModernVersion)});
            res["capabilities"] = JsonValue::object();
            static_cast<void>(c->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(req.id, std::move(res))));
          }
        }
      }

    private:
      std::weak_ptr<mcp::client::Client> client_;
      std::atomic<bool> running_ {false};
    };

    mcp::lifecycle::session::SessionOptions opts;
    opts.errorReporter = [outcome, probeWait](const mcp::sdk::ErrorEvent &event) -> void
    {
      if (event.component() == "Router::handleRequestTimeout")
      {
        probeWait(outcome);
      }
    };
    auto client = mcp::client::Client::create(std::move(opts));
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<FailCancelTransport>(client);
    client->attachTransport(transport);
    client->start();

    mcp::lifecycle::session::RequestOptions reqOpts;
    reqOpts.timeout = std::chrono::milliseconds(25);
    reqOpts.cancelOnTimeout = true;
    auto fut = client->sendRequest("ping", JsonValue::object(), reqOpts);
    REQUIRE(fut.wait_for(kGateTimeout) == std::future_status::ready);

    {
      std::unique_lock<std::mutex> lock(outcome->mutex);
      REQUIRE(outcome->cv.wait_for(lock, kGateTimeout, [&outcome]() -> bool { return outcome->done; }));
      // RTR removed Router's dedicated timeoutPool_ and thread-identity role (D7):
      // timeouts run on the shared Runtime, so waitForDeferredDeletions() succeeds without throwing.
      REQUIRE_FALSE(outcome->threwLogicError);
    }
    client->stop();
  }
}

TEST_CASE("Lifecycle: Client::stop joins Router timeout worker so no timeout handler runs after stop returns", "[ext][ext_framework][F1-P-891]")
{
  struct TimeoutRaceState
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool timeoutEntered = false;
    bool releaseTimeout = false;
    std::atomic<bool> stopFinished {false};
    std::atomic<bool> timeoutFinishedBeforeStop {false};
  };
  const auto state = std::make_shared<TimeoutRaceState>();

  class TimeoutCancelFailTransport final : public mcp::transport::Transport
  {
  public:
    explicit TimeoutCancelFailTransport(std::weak_ptr<mcp::client::Client> client)
      : client_(std::move(client))
    {
    }
    auto attach(std::weak_ptr<mcp::Session>) -> void override {}
    auto start() -> void override { running_.store(true); }
    auto stop() noexcept -> void override { running_.store(false); }
    auto isRunning() const noexcept -> bool override { return running_.load(); }
    auto send(mcp::jsonrpc::Message message) -> void override
    {
      if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
      {
        throw std::runtime_error("cancel send failed for timeout join test");
      }
      const auto &req = std::get<mcp::jsonrpc::Request>(message);
      if (req.method == "server/discover")
      {
        if (const auto c = client_.lock())
        {
          JsonValue res = JsonValue::object();
          res["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
          res["supportedVersions"] = JsonValue::array({std::string(kModernVersion)});
          res["capabilities"] = JsonValue::object();
          static_cast<void>(c->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(req.id, std::move(res))));
        }
      }
    }

  private:
    std::weak_ptr<mcp::client::Client> client_;
    std::atomic<bool> running_ {false};
  };

  mcp::lifecycle::session::SessionOptions opts;
  opts.errorReporter = [state](const mcp::sdk::ErrorEvent &event) -> void
  {
    if (event.component() != "Router::handleRequestTimeout")
    {
      return;
    }
    std::unique_lock<std::mutex> lock(state->mutex);
    state->timeoutEntered = true;
    state->cv.notify_all();
    static_cast<void>(state->cv.wait_for(lock, kGateTimeout, [&state]() -> bool { return state->releaseTimeout; }));
    state->timeoutFinishedBeforeStop.store(!state->stopFinished.load());
  };

  auto client = mcp::client::Client::create(std::move(opts));
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  auto transport = std::make_shared<TimeoutCancelFailTransport>(client);
  client->attachTransport(transport);
  client->start();

  mcp::lifecycle::session::RequestOptions reqOpts;
  reqOpts.timeout = std::chrono::milliseconds(25);
  reqOpts.cancelOnTimeout = true;
  auto pending = client->sendRequest("ping", JsonValue::object(), reqOpts);

  {
    std::unique_lock<std::mutex> lock(state->mutex);
    REQUIRE(state->cv.wait_for(lock, kGateTimeout, [&state]() -> bool { return state->timeoutEntered; }));
  }
  REQUIRE(pending.wait_for(kGateTimeout) == std::future_status::ready);

  std::thread stopThread(
    [client = std::move(client), state]() mutable -> void
    {
      client->stop();
      {
        const std::scoped_lock lock(state->mutex);
        state->stopFinished.store(true);
      }
      state->cv.notify_all();
      client.reset();
    });
  ScopedThreadJoin joinStop(stopThread);

  bool stoppedWhileTimeoutRunning = false;
  {
    std::unique_lock<std::mutex> lock(state->mutex);
    stoppedWhileTimeoutRunning = state->cv.wait_for(lock, std::chrono::milliseconds(150), [&state]() -> bool { return state->stopFinished.load(); });
    state->releaseTimeout = true;
  }
  state->cv.notify_all();

  stopThread.join();
  REQUIRE_FALSE(stoppedWhileTimeoutRunning);
  REQUIRE(state->timeoutFinishedBeforeStop.load());
}

TEST_CASE("Lifecycle: Client::stop releases stopMutex_ before destroying user functors and completes shutdown from callback worker", "[ext][ext_framework][F1-P-892]")
{
  SECTION("1. User functor destructor destroyed during stop() can re-enter Client::stop() without deadlocking stopMutex_")
  {
    struct StopMutexProbeState
    {
      std::mutex mutex;
      std::condition_variable cv;
      std::weak_ptr<mcp::client::Client> weakClient;
      std::atomic<bool> armed {false};
      std::atomic<bool> dtorRan {false};
      std::atomic<bool> helperStopped {false};
      std::atomic<bool> directStopped {false};
      std::thread deferredJoinThread;
    };
    const auto probeState = std::make_shared<StopMutexProbeState>();

    class ReentrantStopDtor
    {
    public:
      explicit ReentrantStopDtor(std::shared_ptr<StopMutexProbeState> state)
        : state_(std::move(state))
      {
      }

      ~ReentrantStopDtor() noexcept
      {
        if (!state_ || !state_->armed.load())
        {
          return;
        }
        state_->dtorRan.store(true);
        const auto client = state_->weakClient.lock();
        if (!client)
        {
          return;
        }
        const auto doneFlag = std::make_shared<std::atomic<bool>>(false);
        std::thread helper(
          [client, doneFlag, state = state_]() -> void
          {
            client->stop();
            doneFlag->store(true);
            state->cv.notify_all();
          });
        bool helperOk = false;
        {
          std::unique_lock<std::mutex> lock(state_->mutex);
          helperOk = state_->cv.wait_for(lock, std::chrono::seconds(2), [&doneFlag]() -> bool { return doneFlag->load(); });
        }
        state_->helperStopped.store(helperOk);
        if (helperOk)
        {
          helper.join();
          client->stop();
          state_->directStopped.store(true);
        }
        else
        {
          // Outer stop() still holds stopMutex_; hand helper to the test thread
          // so it is deterministically joined after outer stop() releases lock.
          state_->deferredJoinThread = std::move(helper);
        }
      }

      ReentrantStopDtor(const ReentrantStopDtor &) = delete;
      auto operator=(const ReentrantStopDtor &) -> ReentrantStopDtor & = delete;
      ReentrantStopDtor(ReentrantStopDtor &&) = delete;
      auto operator=(ReentrantStopDtor &&) -> ReentrantStopDtor & = delete;

    private:
      std::shared_ptr<StopMutexProbeState> state_;
    };

    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<InProcessListenTransport>(client);
    client->attachTransport(transport);
    client->start();

    probeState->weakClient = client;
    auto guard = std::make_shared<ReentrantStopDtor>(probeState);
    client->registerSubscriptionHandler("stop-mutex-probe",
                                        [guard = std::move(guard)](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { static_cast<void>(guard); });
    probeState->armed.store(true);
    client->stop();
    if (probeState->deferredJoinThread.joinable())
    {
      probeState->deferredJoinThread.join();
    }

    REQUIRE(probeState->dtorRan.load());
    REQUIRE(probeState->helperStopped.load());
    REQUIRE(probeState->directStopped.load());
  }

  SECTION("2. Callback worker stop() completes full HTTP shutdown including session DELETE")
  {
    struct HttpCallbackStopState
    {
      std::mutex mutex;
      std::condition_variable cv;
      std::atomic<int> deleteCount {0};
      bool callbackDone = false;
      bool stopSucceeded = false;
    };
    const auto state = std::make_shared<HttpCallbackStopState>();

    auto client = mcp::client::Client::create();
    mcp_http::StreamableHttpClientOptions httpOptions;
    httpOptions.endpointUrl = "https://mcp.example.com/mcp";
    httpOptions.enableGetListen = true;
    httpOptions.defaultRetryMilliseconds = 5;
    client->connectHttp(std::move(httpOptions),
                        [state](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                        {
                          if (request.method == mcp_http::ServerRequestMethod::kDelete)
                          {
                            state->deleteCount.fetch_add(1);
                            mcp_http::ServerResponse del;
                            del.statusCode = 200;
                            return del;
                          }
                          if (request.method == mcp_http::ServerRequestMethod::kGet)
                          {
                            mcp_http::ServerResponse sse;
                            sse.statusCode = 405;
                            return sse;
                          }
                          const JsonValue body = JsonValue::parse(request.body);
                          const std::string method = body["method"].as<std::string>();
                          if (method == "initialize")
                          {
                            return makeLegacyInitHttpResponse(body["id"], "sess-cb-stop");
                          }
                          if (method == "ping")
                          {
                            JsonValue env = JsonValue::object();
                            env["jsonrpc"] = "2.0";
                            env["id"] = body["id"];
                            env["result"] = JsonValue::object();
                            mcp_http::ServerResponse ok;
                            ok.statusCode = 200;
                            mcp_http::setHeader(ok.headers, mcp_http::kHeaderContentType, "application/json");
                            ok.body = env.to_string();
                            return ok;
                          }
                          mcp_http::ServerResponse accepted;
                          accepted.statusCode = 202;
                          return accepted;
                        });
    client->start();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(client->initialize().get()));

    std::weak_ptr<mcp::client::Client> weakClient = client;
    client->sendRequestAsync("ping",
                             JsonValue::object(),
                             [weakClient, state](const mcp::jsonrpc::Response &) -> void
                             {
                               bool ok = false;
                               if (const auto c = weakClient.lock())
                               {
                                 try
                                 {
                                   c->stop();
                                   ok = true;
                                 }
                                 catch (...)
                                 {
                                   ok = false;
                                 }
                               }
                               {
                                 const std::scoped_lock lock(state->mutex);
                                 state->stopSucceeded = ok;
                                 state->callbackDone = true;
                               }
                               state->cv.notify_all();
                             });

    {
      std::unique_lock<std::mutex> lock(state->mutex);
      REQUIRE(state->cv.wait_for(lock, kGateTimeout, [&state]() -> bool { return state->callbackDone; }));
      REQUIRE(state->stopSucceeded);
    }
    REQUIRE(state->deleteCount.load() >= 1);
    client->stop();
  }
}

TEST_CASE("Lifecycle: Client::stop throws logic_error without half-stopping transport from non-callback owned threads", "[ext][ext_framework][F1-N-892]")
{
  struct StopRefusalOutcome
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool threwLogicError = false;
  };

  auto expectStopLogicError = [](const std::shared_ptr<mcp::client::Client> &client, const std::shared_ptr<StopRefusalOutcome> &outcome) -> void
  {
    bool threw = false;
    try
    {
      client->stop();
    }
    catch (const std::logic_error &)
    {
      threw = true;
    }
    catch (...)
    {
      threw = false;
    }
    {
      const std::scoped_lock lock(outcome->mutex);
      outcome->threwLogicError = threw;
      outcome->done = true;
    }
    outcome->cv.notify_all();
  };

  SECTION("1. HTTP GET listen notification handler: stop() returns and ends the session")
  {
    const auto outcome = std::make_shared<StopRefusalOutcome>();
    const auto sentNotif = std::make_shared<std::atomic<bool>>(false);
    const auto deleteCount = std::make_shared<std::atomic<int>>(0);

    auto client = mcp::client::Client::create();
    std::weak_ptr<mcp::client::Client> weakClient = client;
    client->registerNotificationHandler("test/stop_from_http_inbound",
                                        [weakClient, outcome, expectStopLogicError](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                        {
                                          if (const auto c = weakClient.lock())
                                          {
                                            expectStopLogicError(c, outcome);
                                          }
                                        });

    mcp_http::StreamableHttpClientOptions httpOptions;
    httpOptions.endpointUrl = "https://mcp.example.com/mcp";
    httpOptions.enableGetListen = true;
    httpOptions.defaultRetryMilliseconds = 1;
    client->connectHttp(std::move(httpOptions),
                        [sentNotif, deleteCount](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                        {
                          if (request.method == mcp_http::ServerRequestMethod::kDelete)
                          {
                            deleteCount->fetch_add(1);
                            mcp_http::ServerResponse del;
                            del.statusCode = 200;
                            return del;
                          }
                          if (request.method == mcp_http::ServerRequestMethod::kGet)
                          {
                            if (!sentNotif->exchange(true))
                            {
                              mcp_http::ServerResponse sse;
                              sse.statusCode = 200;
                              mcp_http::setHeader(sse.headers, mcp_http::kHeaderContentType, "text/event-stream");
                              sse.body = "data: {\"jsonrpc\":\"2.0\",\"method\":\"test/stop_from_http_inbound\",\"params\":{}}\n\n";
                              return sse;
                            }
                            mcp_http::ServerResponse notAllowed;
                            notAllowed.statusCode = 405;
                            return notAllowed;
                          }
                          const JsonValue body = JsonValue::parse(request.body);
                          const std::string method = body["method"].as<std::string>();
                          if (method == "initialize")
                          {
                            return makeLegacyInitHttpResponse(body["id"], "sess-inbound-refuse");
                          }
                          if (method == "ping")
                          {
                            JsonValue env = JsonValue::object();
                            env["jsonrpc"] = "2.0";
                            env["id"] = body["id"];
                            env["result"] = JsonValue::object();
                            mcp_http::ServerResponse ok;
                            ok.statusCode = 200;
                            mcp_http::setHeader(ok.headers, mcp_http::kHeaderContentType, "application/json");
                            ok.body = env.to_string();
                            return ok;
                          }
                          mcp_http::ServerResponse accepted;
                          accepted.statusCode = 202;
                          return accepted;
                        });
    client->start();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(client->initialize().get()));

    {
      std::unique_lock<std::mutex> lock(outcome->mutex);
      REQUIRE(outcome->cv.wait_for(lock, kGateTimeout, [&outcome]() -> bool { return outcome->done; }));
      // The handler runs on the handler executor (plan decision D4), where Client::stop() is legal.
      REQUIRE_FALSE(outcome->threwLogicError);
    }
    // The stop was a complete one: the session DELETE was sent before stop() returned.
    REQUIRE(deleteCount->load() >= 1);

    client->stop();
  }

  SECTION("2. stdio notification handler: stop() returns and stops the transport")
  {
    const auto outcome = std::make_shared<StopRefusalOutcome>();

    mcp::transport::StdioClientOptions stdioOptions;
    stdioOptions.executablePath = std::string(MCP_TEST_MATRIX_STDIO_SERVER_PATH);
    stdioOptions.arguments = {"--server-revision", std::string(kModernVersion), "--notify-before-discover"};

    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    std::weak_ptr<mcp::client::Client> weakClient = client;
    client->registerNotificationHandler("test/before_discover",
                                        [weakClient, outcome, expectStopLogicError](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                        {
                                          if (const auto c = weakClient.lock())
                                          {
                                            expectStopLogicError(c, outcome);
                                          }
                                        });
    client->connectStdio(stdioOptions);
    // The notification arrives while start() probes the server, so the handler's stop() may end
    // that probe. Whatever start() makes of it, stop() itself must return without throwing.
    try
    {
      client->start();
    }
    catch (const std::exception &)  // NOLINT(bugprone-empty-catch)
    {
    }

    {
      std::unique_lock<std::mutex> lock(outcome->mutex);
      REQUIRE(outcome->cv.wait_for(lock, kGateTimeout, [&outcome]() -> bool { return outcome->done; }));
      // The handler runs on the handler executor (plan decision D4), where Client::stop() is legal.
      REQUIRE_FALSE(outcome->threwLogicError);
    }
    // The transport is stopped: a call fails instead of reaching the server.
    REQUIRE_THROWS(client->callTool("echo"));
    client->stop();
  }

  SECTION("3. kSubscriptionWorker (HTTP listen handler) throws logic_error and keeps subscription active")
  {
    const auto captured = std::make_shared<CapturedServer>();
    mcp::server::StreamableHttpServerRunner runner(listChangedAndEchoFactory(captured), makeRunnerOptions());
    runner.start();

    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    mcp_http::HttpClientOptions options;
    options.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
    client->connectHttp(options);
    client->start();

    const auto outcome = std::make_shared<StopRefusalOutcome>();
    std::weak_ptr<mcp::client::Client> weakClient = client;
    mcp::server::SubscriptionFilter filter;
    filter.toolsListChanged = true;
    const auto sub = client->listen(filter,
                                    [weakClient, outcome, expectStopLogicError](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notif) -> void
                                    {
                                      if (notif.method != mcp::server::kToolsListChangedNotificationMethod)
                                      {
                                        return;
                                      }
                                      if (const auto c = weakClient.lock())
                                      {
                                        expectStopLogicError(c, outcome);
                                      }
                                    });
    REQUIRE(sub->isActive());

    const auto server = captured->get();
    REQUIRE(server != nullptr);
    server->notifyToolsListChanged();

    {
      std::unique_lock<std::mutex> lock(outcome->mutex);
      REQUIRE(outcome->cv.wait_for(lock, kGateTimeout, [&outcome]() -> bool { return outcome->done; }));
      REQUIRE(outcome->threwLogicError);
    }
    REQUIRE(sub->isActive());
    REQUIRE(client->listTools().tools.size() == 1U);
    client->stop();
    runner.stop();
  }

  SECTION("4. task-augmented sampling handler: stop() returns and stops the transport")
  {
    auto client = mcp::client::Client::create();
    auto transport = std::make_shared<InProcessListenTransport>(client);
    client->attachTransport(transport);

    mcp::lifecycle::session::SamplingCapability samplingCap;
    mcp::lifecycle::session::TasksCapability tasksCap;
    tasksCap.samplingCreateMessage = true;
    mcp::client::ClientInitializeConfiguration initConfig;
    initConfig.capabilities = mcp::lifecycle::session::ClientCapabilities(std::nullopt, samplingCap, std::nullopt, tasksCap, std::nullopt);
    client->setInitializeConfiguration(std::move(initConfig));
    client->start();

    const auto outcome = std::make_shared<StopRefusalOutcome>();
    std::weak_ptr<mcp::client::Client> weakClient = client;
    client->setSamplingCreateMessageHandler(
      [weakClient, outcome, expectStopLogicError](const mcp::client::SamplingCreateMessageContext &, const JsonValue &) -> std::optional<JsonValue>
      {
        if (const auto c = weakClient.lock())
        {
          expectStopLogicError(c, outcome);
        }
        return std::nullopt;
      });

    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(client->initialize().get()));

    mcp::jsonrpc::Request samplingReq;
    samplingReq.id = std::int64_t {88};
    samplingReq.method = "sampling/createMessage";
    samplingReq.params = JsonValue::parse(R"({"messages":[{"role":"user","content":{"type":"text","text":"hi"}}],"maxTokens":16,"task":{}})");
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(client->handleRequest(mcp::jsonrpc::RequestContext {}, samplingReq).get()));

    {
      std::unique_lock<std::mutex> lock(outcome->mutex);
      REQUIRE(outcome->cv.wait_for(lock, kGateTimeout, [&outcome]() -> bool { return outcome->done; }));
      // The work of a task-augmented request runs on the handler executor (plan decision D4),
      // where Client::stop() is legal.
      REQUIRE_FALSE(outcome->threwLogicError);
    }
    REQUIRE_FALSE(transport->isRunning());
    client->stop();
  }

  SECTION("5. Router timeoutPool_ worker throws logic_error and leaves transport running")
  {
    const auto outcome = std::make_shared<StopRefusalOutcome>();
    const auto clientSlot = std::make_shared<std::weak_ptr<mcp::client::Client>>();

    class FailCancelOnlyTransport final : public mcp::transport::Transport
    {
    public:
      explicit FailCancelOnlyTransport(std::weak_ptr<mcp::client::Client> client)
        : client_(std::move(client))
      {
      }
      auto attach(std::weak_ptr<mcp::Session>) -> void override {}
      auto start() -> void override { running_.store(true); }
      auto stop() noexcept -> void override { running_.store(false); }
      auto isRunning() const noexcept -> bool override { return running_.load(); }
      auto send(mcp::jsonrpc::Message message) -> void override
      {
        if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
        {
          throw std::runtime_error("cancel send failed");
        }
        const auto &req = std::get<mcp::jsonrpc::Request>(message);
        if (req.method == "server/discover")
        {
          if (const auto c = client_.lock())
          {
            JsonValue res = JsonValue::object();
            res["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
            res["supportedVersions"] = JsonValue::array({std::string(kModernVersion)});
            res["capabilities"] = JsonValue::object();
            static_cast<void>(c->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(req.id, std::move(res))));
          }
        }
      }

    private:
      std::weak_ptr<mcp::client::Client> client_;
      std::atomic<bool> running_ {false};
    };

    mcp::lifecycle::session::SessionOptions opts;
    opts.errorReporter = [clientSlot, outcome, expectStopLogicError](const mcp::sdk::ErrorEvent &event) -> void
    {
      if (event.component() != "Router::handleRequestTimeout")
      {
        return;
      }
      if (const auto c = clientSlot->lock())
      {
        expectStopLogicError(c, outcome);
      }
    };
    auto client = mcp::client::Client::create(std::move(opts));
    *clientSlot = client;
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<FailCancelOnlyTransport>(client);
    client->attachTransport(transport);
    client->start();

    mcp::lifecycle::session::RequestOptions reqOpts;
    reqOpts.timeout = std::chrono::milliseconds(25);
    reqOpts.cancelOnTimeout = true;
    auto fut = client->sendRequest("ping", JsonValue::object(), reqOpts);
    REQUIRE(fut.wait_for(kGateTimeout) == std::future_status::ready);

    {
      std::unique_lock<std::mutex> lock(outcome->mutex);
      REQUIRE(outcome->cv.wait_for(lock, kGateTimeout, [&outcome]() -> bool { return outcome->done; }));
      // RTR removed Router's dedicated timeoutPool_ and thread-identity refusal (D7 / CM-07):
      // Client::stop() from the router timeout path succeeds without throwing and stops the transport.
      REQUIRE_FALSE(outcome->threwLogicError);
    }
    REQUIRE_FALSE(transport->isRunning());
    client->stop();
  }
}

TEST_CASE("stateless client: stdio notification handler calling sendNotification during start probe does not stall or fall back to legacy", "[ext][ext_framework][F1-P-894]")
{
  struct StdioProbeState
  {
    std::atomic<bool> handlerInvoked {false};
    std::atomic<bool> sendSucceeded {false};
  };
  const auto state = std::make_shared<StdioProbeState>();

  mcp::transport::StdioClientOptions stdioOptions;
  stdioOptions.executablePath = std::string(MCP_TEST_MATRIX_STDIO_SERVER_PATH);
  stdioOptions.arguments = {"--server-revision", std::string(kModernVersion), "--notify-before-discover"};

  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  std::weak_ptr<mcp::client::Client> weakClient = client;
  client->registerNotificationHandler("test/before_discover",
                                      [weakClient, state](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                      {
                                        state->handlerInvoked.store(true);
                                        if (const auto c = weakClient.lock())
                                        {
                                          c->sendNotification("notifications/ack", JsonValue::object());
                                          state->sendSucceeded.store(true);
                                        }
                                      });
  client->connectStdio(stdioOptions);
  client->start();

  // The handler runs on the handler executor, so it may still be running when start() returns.
  REQUIRE(eventually([&state]() -> bool { return state->sendSucceeded.load(); }));
  REQUIRE(state->handlerInvoked.load());
  REQUIRE(client->activeProtocolMode() == mcp::client::ClientProtocolMode::kStateless);

  const auto called = client->callTool("echo");
  REQUIRE(called.content.size() == 1U);
  REQUIRE(called.content[0]["text"].as<std::string>() == "echoed");
  client->stop();
}

TEST_CASE("Subscriptions: HTTP and gated-worker cancel immediately free cap slot for replacement listen", "[ext][ext_framework][F1-P-895]")
{
  SECTION("1. Live Streamable HTTP cancel() at cap immediately allows replacement listen()")
  {
    const auto captured = std::make_shared<CapturedServer>();
    mcp::server::StreamableHttpServerRunner runner(listChangedAndEchoFactory(captured), makeRunnerOptions());
    runner.start();

    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    client->setMaxConcurrentSubscriptions(2U);
    mcp_http::HttpClientOptions options;
    options.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
    client->connectHttp(options);
    client->start();

    const auto cancelledHits = std::make_shared<std::atomic<int>>(0);
    const auto keptHits = std::make_shared<std::atomic<int>>(0);
    const auto replacedHits = std::make_shared<std::atomic<int>>(0);

    mcp::server::SubscriptionFilter filter;
    filter.toolsListChanged = true;
    auto sub1 = client->listen(filter,
                               [cancelledHits](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notif) -> void
                               {
                                 if (notif.method == mcp::server::kToolsListChangedNotificationMethod)
                                 {
                                   cancelledHits->fetch_add(1);
                                 }
                               });
    auto sub2 = client->listen(filter,
                               [keptHits](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notif) -> void
                               {
                                 if (notif.method == mcp::server::kToolsListChangedNotificationMethod)
                                 {
                                   keptHits->fetch_add(1);
                                 }
                               });
    REQUIRE(sub1->isActive());
    REQUIRE(sub2->isActive());
    REQUIRE_THROWS_AS(client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {}), std::runtime_error);

    // Immediate replacement after cancel() at cap (repeatedly) must succeed.
    std::shared_ptr<mcp::client::ClientSubscription> replacement;
    sub1->cancel();
    for (int round = 0; round < 3; ++round)
    {
      replacement = client->listen(filter,
                                   [replacedHits](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notif) -> void
                                   {
                                     if (notif.method == mcp::server::kToolsListChangedNotificationMethod)
                                     {
                                       replacedHits->fetch_add(1);
                                     }
                                   });
      REQUIRE(replacement->isActive());
      if (round < 2)
      {
        replacement->cancel();
      }
    }

    const auto server = captured->get();
    REQUIRE(server != nullptr);
    server->notifyToolsListChanged();
    REQUIRE(eventually([&keptHits, &replacedHits]() -> bool { return keptHits->load() >= 1 && replacedHits->load() >= 1; }));
    REQUIRE(cancelledHits->load() == 0);

    client->stop();
    runner.stop();
  }

  SECTION("2. Cancel while SubscriptionWorker is still blocked unwinding immediately frees cap slot")
  {
    const auto state = std::make_shared<GatedListenTransport::GateState>();
    state->gateListenSend = true;
    state->supportStreamClose = true;

    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    client->setMaxConcurrentSubscriptions(1U);
    auto transport = std::make_shared<GatedListenTransport>(client, state);
    client->attachTransport(transport);
    client->start();

    JsonValue params = JsonValue::object();
    params["notifications"] = JsonValue::object();
    params["notifications"]["toolsListChanged"] = true;
    auto [listenId, listenFuture] = client->dispatchSubscriptionListen(std::move(params));

    {
      std::unique_lock<std::mutex> lock(state->mutex);
      REQUIRE(state->cv.wait_for(lock, kGateTimeout, [&state]() -> bool { return state->listenSendEntered; }));
    }

    // Worker 1 is still blocked inside send() (done == false guaranteed).
    client->cancelSubscription(listenId);
    REQUIRE(listenFuture.wait_for(kGateTimeout) == std::future_status::ready);

    {
      const std::scoped_lock lock(state->mutex);
      state->gateListenSend = false;
    }

    mcp::server::SubscriptionFilter filter;
    filter.toolsListChanged = true;
    const auto replacement = client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {});
    REQUIRE(replacement->isActive());

    {
      const std::scoped_lock lock(state->mutex);
      state->releaseListenSend = true;
    }
    state->cv.notify_all();
    client->stop();
  }
}

TEST_CASE("Lifecycle: pre-main static Client holder survives static destruction after reaper exit guard", "[ext][ext_framework][F1-P-893]")
{
  // First verify standard deferred deletion completes before arming the
  // pre-main static holder (this also initializes DeferredClientReaper's static
  // exit guard AFTER gPreMainStaticClientHolder was constructed).
  auto firstClient = mcp::client::Client::create();
  firstClient->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  auto firstTransport = std::make_shared<InProcessListenTransport>(firstClient);
  firstClient->attachTransport(firstTransport);
  firstClient->start();
  firstClient->stop();
  firstClient.reset();
  mcp::client::Client::waitForDeferredDeletions();

  // Arm the pre-main static holder with a Client whose callback worker will
  // drop the last shared_ptr<Client> inside ~PreMainStaticClientHolder(), AFTER
  // DeferredClientReaper's static exit guard has already run.
  auto staticClient = mcp::client::Client::create();
  staticClient->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  auto staticTransport = std::make_shared<InProcessListenTransport>(staticClient);
  staticClient->attachTransport(staticTransport);
  staticClient->start();

  const auto state = std::make_shared<PreMainDestroyState>();
  auto sentinel = std::make_shared<PreMainDestroySentinel>(state);
  staticClient->registerNotificationHandler("lifecycle/pre-main-sentinel",
                                            [sentinel = std::move(sentinel)](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                            { static_cast<void>(sentinel); });

  const auto workerSlot = std::make_shared<std::shared_ptr<mcp::client::Client>>(staticClient);
  const auto callbackEntered = std::make_shared<std::atomic<bool>>(false);
  staticClient->sendRequestAsync("tools/list",
                                 JsonValue::object(),
                                 [workerSlot, state, callbackEntered](const mcp::jsonrpc::Response &) -> void
                                 {
                                   {
                                     std::unique_lock<std::mutex> lock(state->mutex);
                                     callbackEntered->store(true);
                                     state->cv.notify_all();
                                     static_cast<void>(state->cv.wait_for(lock, std::chrono::seconds(30), [&state]() -> bool { return state->mainDropped; }));
                                   }
                                   workerSlot->reset();
                                 });
  {
    std::unique_lock<std::mutex> lock(state->mutex);
    REQUIRE(state->cv.wait_for(lock, kGateTimeout, [&callbackEntered]() -> bool { return callbackEntered->load(); }));
  }

  gPreMainStaticClientHolder.weakSession = staticClient->session();
  gPreMainStaticClientHolder.state = state;
  gPreMainStaticClientHolder.client = std::move(staticClient);
  REQUIRE(gPreMainStaticClientHolder.client != nullptr);
  REQUIRE_FALSE(state->destroyed.load());
}

TEST_CASE("Lifecycle: stop from a response callback and stop from another thread stop the transport once", "[ext][ext_framework][F1-N-971]")
{
  struct StopGateState
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool gateFirstStop = true;
    bool firstStopEntered = false;
    bool releaseFirstStop = false;
    bool callbackEntered = false;
    bool releaseCallbackToStop = false;
    bool callbackStopReturned = false;
    bool callbackStopSucceeded = false;
    bool callbackSawTransportStopped = false;
    bool callbackBodyDone = false;
    bool externalThreadStarted = false;
    bool externalSawCallbackBodyDone = false;
    std::atomic<int> transportStopCalls {0};
    std::atomic<int> closeStreamsCalls {0};
    std::atomic<int> activeTransportStopCalls {0};
    std::atomic<int> maxConcurrentTransportStopCalls {0};
  };

  class GatedConcurrentStopTransport final : public mcp::transport::Transport
  {
  public:
    GatedConcurrentStopTransport(std::weak_ptr<mcp::client::Client> client, std::shared_ptr<StopGateState> state)
      : client_(std::move(client))
      , state_(std::move(state))
    {
    }

    auto attach(std::weak_ptr<mcp::Session> session) -> void override { static_cast<void>(session); }

    auto start() -> void override { running_.store(true); }

    auto closeStreams() noexcept -> void override { state_->closeStreamsCalls.fetch_add(1); }

    auto stop() noexcept -> void override
    {
      const int callIndex = state_->transportStopCalls.fetch_add(1) + 1;
      const int activeNow = state_->activeTransportStopCalls.fetch_add(1) + 1;
      int observedMax = state_->maxConcurrentTransportStopCalls.load();
      while (activeNow > observedMax && !state_->maxConcurrentTransportStopCalls.compare_exchange_weak(observedMax, activeNow))
      {
      }

      try
      {
        if (callIndex == 1)
        {
          std::unique_lock<std::mutex> lock(state_->mutex);
          if (state_->gateFirstStop)
          {
            state_->firstStopEntered = true;
            state_->cv.notify_all();
            static_cast<void>(state_->cv.wait_for(lock, kGateTimeout, [this]() -> bool { return state_->releaseFirstStop; }));
          }
        }
      }
      catch (...)
      {
        // noexcept guarantee
      }

      running_.store(false);
      state_->activeTransportStopCalls.fetch_sub(1);
    }

    auto isRunning() const noexcept -> bool override { return running_.load(); }

    auto send(mcp::jsonrpc::Message message) -> void override
    {
      if (!running_.load())
      {
        throw std::runtime_error("GatedConcurrentStopTransport is stopped");
      }
      if (!std::holds_alternative<mcp::jsonrpc::Request>(message))
      {
        return;
      }
      const auto &request = std::get<mcp::jsonrpc::Request>(message);
      const std::shared_ptr<mcp::client::Client> client = client_.lock();
      if (!client)
      {
        return;
      }
      if (request.method == "server/discover")
      {
        JsonValue result = JsonValue::object();
        result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
        result["supportedVersions"] = JsonValue::array({std::string(kModernVersion)});
        result["capabilities"] = JsonValue::object();
        static_cast<void>(client->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(request.id, std::move(result))));
        return;
      }
      if (request.method == "ping")
      {
        JsonValue result = JsonValue::object();
        result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
        static_cast<void>(client->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(request.id, std::move(result))));
      }
    }

  private:
    std::weak_ptr<mcp::client::Client> client_;
    std::shared_ptr<StopGateState> state_;
    std::atomic<bool> running_ {false};
  };

  struct StopReleaseGuard
  {
    std::shared_ptr<StopGateState> state;
    ~StopReleaseGuard() noexcept
    {
      try
      {
        if (state)
        {
          {
            const std::scoped_lock lock(state->mutex);
            state->releaseCallbackToStop = true;
            state->releaseFirstStop = true;
          }
          state->cv.notify_all();
        }
      }
      catch (...)
      {
        // noexcept
      }
    }
  };

  SECTION("1. A stop from a response callback waits for the stop another thread is running and does not stop the transport again")
  {
    const auto state = std::make_shared<StopGateState>();
    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<GatedConcurrentStopTransport>(client, state);
    client->attachTransport(transport);
    client->start();

    std::weak_ptr<mcp::client::Client> weakClient = client;
    client->sendRequestAsync("ping",
                             JsonValue::object(),
                             [weakClient, state](const mcp::jsonrpc::Response &) -> void
                             {
                               {
                                 std::unique_lock<std::mutex> lock(state->mutex);
                                 state->callbackEntered = true;
                                 state->cv.notify_all();
                                 static_cast<void>(state->cv.wait_for(lock, kGateTimeout, [&state]() -> bool { return state->releaseCallbackToStop; }));
                               }
                               bool ok = false;
                               if (const auto c = weakClient.lock())
                               {
                                 try
                                 {
                                   c->stop();
                                   ok = true;
                                 }
                                 catch (...)
                                 {
                                   ok = false;
                                 }
                               }
                               {
                                 const std::scoped_lock lock(state->mutex);
                                 state->callbackStopSucceeded = ok;
                                 state->callbackSawTransportStopped = state->transportStopCalls.load() == 1 && state->activeTransportStopCalls.load() == 0;
                                 state->callbackStopReturned = true;
                               }
                               state->cv.notify_all();
                             });

    {
      std::unique_lock<std::mutex> lock(state->mutex);
      REQUIRE(state->cv.wait_for(lock, kGateTimeout, [&state]() -> bool { return state->callbackEntered; }));
    }

    std::thread externalStopThread([&client]() -> void { client->stop(); });
    ScopedThreadJoin joinExternal(externalStopThread);
    const StopReleaseGuard releaseGuard {state};

    {
      std::unique_lock<std::mutex> lock(state->mutex);
      REQUIRE(state->cv.wait_for(lock, kGateTimeout, [&state]() -> bool { return state->firstStopEntered; }));
      state->releaseCallbackToStop = true;
    }
    state->cv.notify_all();

    // The other stop is paused inside transport->stop(): the stop of the callback does not
    // return before the transport has stopped.
    {
      std::unique_lock<std::mutex> lock(state->mutex);
      REQUIRE_FALSE(state->cv.wait_for(lock, std::chrono::milliseconds {200}, [&state]() -> bool { return state->callbackStopReturned; }));
      state->releaseFirstStop = true;
    }
    state->cv.notify_all();
    externalStopThread.join();

    // The external stop waits for the callback, whose own stop has returned by then, after
    // the transport was stopped once.
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->callbackStopReturned);
    REQUIRE(state->callbackStopSucceeded);
    REQUIRE(state->callbackSawTransportStopped);
    REQUIRE(state->transportStopCalls.load() == 1);
    REQUIRE(state->closeStreamsCalls.load() == 1);
    REQUIRE(state->maxConcurrentTransportStopCalls.load() == 1);
  }

  SECTION("2. A stop from another thread waits for the stop a response callback is running and for that callback")
  {
    const auto state = std::make_shared<StopGateState>();
    state->releaseCallbackToStop = true;
    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<GatedConcurrentStopTransport>(client, state);
    client->attachTransport(transport);
    client->start();

    std::weak_ptr<mcp::client::Client> weakClient = client;
    client->sendRequestAsync("ping",
                             JsonValue::object(),
                             [weakClient, state](const mcp::jsonrpc::Response &) -> void
                             {
                               bool ok = false;
                               if (const auto c = weakClient.lock())
                               {
                                 try
                                 {
                                   c->stop();
                                   ok = true;
                                 }
                                 catch (...)
                                 {
                                   ok = false;
                                 }
                               }
                               {
                                 const std::scoped_lock lock(state->mutex);
                                 state->callbackStopSucceeded = ok;
                                 state->callbackBodyDone = true;
                               }
                               state->cv.notify_all();
                             });

    std::thread externalStopThread;
    ScopedThreadJoin joinExternal(externalStopThread);
    const StopReleaseGuard releaseGuard {state};

    {
      std::unique_lock<std::mutex> lock(state->mutex);
      REQUIRE(state->cv.wait_for(lock, kGateTimeout, [&state]() -> bool { return state->firstStopEntered; }));
    }

    externalStopThread = std::thread(
      [&client, state]() -> void
      {
        {
          const std::scoped_lock lock(state->mutex);
          state->externalThreadStarted = true;
        }
        state->cv.notify_all();
        client->stop();
        const std::scoped_lock lock(state->mutex);
        state->externalSawCallbackBodyDone = state->callbackBodyDone;
      });

    {
      std::unique_lock<std::mutex> lock(state->mutex);
      REQUIRE(state->cv.wait_for(lock, kGateTimeout, [&state]() -> bool { return state->externalThreadStarted; }));
      state->releaseFirstStop = true;
    }
    state->cv.notify_all();
    externalStopThread.join();

    REQUIRE(state->callbackStopSucceeded);
    REQUIRE(state->externalSawCallbackBodyDone);
    REQUIRE(state->transportStopCalls.load() == 1);
    REQUIRE(state->maxConcurrentTransportStopCalls.load() == 1);
  }
}

TEST_CASE("Lifecycle: finished subscription workers do not touch client after marking done during concurrent reap and stop", "[ext][ext_framework][F1-P-972]")
{
  class ImmediateCloseListenTransport final : public mcp::transport::Transport
  {
  public:
    explicit ImmediateCloseListenTransport(std::weak_ptr<mcp::client::Client> client)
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
        throw std::runtime_error("ImmediateCloseListenTransport is stopped");
      }
      if (!std::holds_alternative<mcp::jsonrpc::Request>(message))
      {
        return;
      }
      const auto &request = std::get<mcp::jsonrpc::Request>(message);
      const std::shared_ptr<mcp::client::Client> client = client_.lock();
      if (!client)
      {
        return;
      }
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
        JsonValue result = JsonValue::object();
        result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
        static_cast<void>(client->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(request.id, std::move(result))));
      }
    }

  private:
    std::weak_ptr<mcp::client::Client> client_;
    std::atomic<bool> running_ {false};
  };

  static constexpr std::size_t kIterations = 24U;
  for (std::size_t iteration = 0U; iteration < kIterations; ++iteration)
  {
    auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    auto transport = std::make_shared<ImmediateCloseListenTransport>(client);
    client->attachTransport(transport);
    client->start();

    JsonValue params = JsonValue::object();
    params["notifications"] = JsonValue::object();
    params["notifications"]["toolsListChanged"] = true;
    auto [listenId, listenFuture] = client->dispatchSubscriptionListen(std::move(params));
    static_cast<void>(listenId);
    REQUIRE(listenFuture.wait_for(kGateTimeout) == std::future_status::ready);
    static_cast<void>(listenFuture.get());

    // Concurrently trigger reapFinishedSubscriptionWorkers() via a follow-up
    // dispatchSubscriptionListen() while another thread calls stop().
    std::thread reaperThread(
      [&client]() -> void
      {
        try
        {
          JsonValue followUpParams = JsonValue::object();
          followUpParams["notifications"] = JsonValue::object();
          followUpParams["notifications"]["toolsListChanged"] = true;
          auto [followId, followFuture] = client->dispatchSubscriptionListen(std::move(followUpParams));
          static_cast<void>(followId);
          if (followFuture.wait_for(kGateTimeout) == std::future_status::ready)
          {
            try
            {
              static_cast<void>(followFuture.get());
            }
            catch (...)
            {
              // Dropped due to concurrent stop().
            }
          }
        }
        catch (...)
        {
          // Stopped concurrently.
        }
      });
    ScopedThreadJoin joinReaper(reaperThread);

    client->stop();
    reaperThread.join();
    client.reset();
  }
  mcp::client::Client::waitForDeferredDeletions();
}
