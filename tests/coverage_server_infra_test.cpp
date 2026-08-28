// Coverage-targeted suite: server infrastructure paths.
//
// Exercises previously never-executed windows in:
//   - src/server/stdio_runner.cpp           (response routing, EOF/oversize frames, stop()/startAsync(),
//                                            move operations, listen error)
//   - src/server/streamable_http_runner.cpp (legacy response routing, session-cap eviction, move ops, options())
//   - src/jsonrpc/router.cpp                (unregisterHandler, sync handler throw, in-flight cap, request timeout,
//                                            outbound-send failure paths incl. catch(...))
//   - src/lifecycle/session.cpp             (register handlers, sendRequestAsync, statelessMode, role)
//   - src/server/detail/helpers.cpp         (base64, log levels, cursors, caps serialization, executeToolCall branches)
//   - src/schema/validator.cpp              (extension-definition diagnostics, $ref/$id scan errors, compile failure)
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <future>
#include <istream>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/detail/base64url.hpp>
#include <mcp/http/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/schema/validator.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/detail/helpers.hpp>
#include <mcp/server/stdio_runner.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>

namespace
{

namespace mcp_http = mcp::transport::http;
namespace detail_helpers = mcp::server::detail;
namespace schema_ns = mcp::schema;

using mcp::jsonrpc::ErrorResponse;
using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Message;
using mcp::jsonrpc::Notification;
using mcp::jsonrpc::Request;
using mcp::jsonrpc::RequestContext;
using mcp::jsonrpc::RequestId;
using mcp::jsonrpc::Response;
using mcp::jsonrpc::Router;
using mcp::jsonrpc::RouterOptions;
using mcp::jsonrpc::SuccessResponse;

auto makeInitializeRequestJson() -> std::string
{
  return R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":")" + std::string(mcp::kLatestProtocolVersion)
    + R"(","capabilities":{},"clientInfo":{"name":"test-client","version":"1.0.0"}}})";
}

auto makeRequestJson(std::int64_t id, std::string_view method) -> std::string
{
  return R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":") + std::string(method) + R"("})";
}

struct ReporterLog
{
  std::mutex mutex;
  std::vector<mcp::sdk::ErrorEvent> events;

  auto add(const mcp::sdk::ErrorEvent &event) -> void
  {
    const std::scoped_lock lock(mutex);
    events.push_back(event);
  }

  [[nodiscard]] auto snapshot() -> std::vector<mcp::sdk::ErrorEvent>
  {
    const std::scoped_lock lock(mutex);
    return events;
  }
};

auto makeReporter(ReporterLog &log) -> mcp::sdk::ErrorReporter
{
  return [&log](const mcp::sdk::ErrorEvent &event) -> void { log.add(event); };
}

/// Server factory producing a minimal tool-capable server, counting calls.
struct FactoryState
{
  std::atomic<int> count {0};

  auto create() -> std::shared_ptr<mcp::server::Server>
  {
    ++count;
    auto server = mcp::server::Server::create();

    mcp::server::ToolDefinition toolDef;
    toolDef.name = "ping";
    toolDef.inputSchema = JsonValue::object();
    toolDef.inputSchema["type"] = "object";
    toolDef.inputSchema["properties"] = JsonValue::object();

    server->registerTool(std::move(toolDef),
                         [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           mcp::server::CallToolResult result;
                           result.content = JsonValue::array();
                           JsonValue block = JsonValue::object();
                           block["type"] = "text";
                           block["text"] = "pong";
                           result.content.push_back(std::move(block));
                           return result;
                         });

    return server;
  }
};

/// Server advertising tools.listChanged (needed for a valid subscriptions/listen).
auto makeListChangedServer() -> std::shared_ptr<mcp::server::Server>
{
  mcp::lifecycle::session::ToolsCapability toolsCapability;
  toolsCapability.listChanged = true;
  mcp::lifecycle::session::ServerCapabilities capabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt);

  mcp::server::ServerConfiguration config;
  config.capabilities = capabilities;
  return mcp::server::Server::create(std::move(config));
}

auto modernParams() -> JsonValue
{
  JsonValue params = JsonValue::object();
  JsonValue meta = JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = JsonValue::object();
  params["_meta"] = std::move(meta);
  return params;
}

/// Modern subscriptions/listen request that passes the pinned schema (the
/// notifications filter is a well-formed object) but is rejected
/// semantically by openSubscriptionStream: taskIds without the tasks
/// extension declaration -> JSON-RPC error RESPONSE (exercising the
/// handleListenRequest error-write branch), not a throw.
auto makeModernListenWithoutTaskExtension(std::int64_t id) -> std::string
{
  JsonValue params = modernParams();
  JsonValue notifications = JsonValue::object();
  JsonValue taskIds = JsonValue::array();
  taskIds.push_back(std::string("task-1"));
  notifications["taskIds"] = std::move(taskIds);
  params["notifications"] = std::move(notifications);
  Request request;
  request.id = id;
  request.method = std::string(mcp::server::kSubscriptionsListenMethod);
  request.params = params;
  return mcp::jsonrpc::serializeMessage(Message {request});
}

auto parseOutputLines(std::string_view output) -> std::vector<Message>
{
  std::vector<Message> messages;
  std::size_t pos = 0;
  while (pos < output.size())
  {
    const std::size_t nl = output.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos ? output.substr(pos) : output.substr(pos, nl - pos);
    if (!line.empty())
    {
      messages.push_back(mcp::jsonrpc::parseMessage(std::string(line)));
    }
    if (nl == std::string_view::npos)
    {
      break;
    }
    pos = nl + 1;
  }
  return messages;
}

/// istream over scripted lines that counts buffer-drain attempts, so the
/// runner's exit path (loop-condition stop flag vs. getline EOF) is observable.
class CountedLineStream final : public std::istream
{
public:
  explicit CountedLineStream(const std::vector<std::string> &lines)
    : std::istream(&buffer_)
  {
    std::string scripted;
    for (const std::string &line : lines)
    {
      scripted += line;
      scripted += '\n';
    }
    buffer_.str(scripted);
    buffer_.owner_ = this;
  }

  [[nodiscard]] auto extractionCount() const -> int { return extractionCount_.load(); }

private:
  struct Buf final : std::stringbuf
  {
    auto underflow() -> int_type override
    {
      ++owner_->extractionCount_;
      return std::stringbuf::underflow();
    }

    CountedLineStream *owner_ = nullptr;
  };

  Buf buffer_;
  std::atomic<int> extractionCount_ {0};
};

}  // namespace

// ============================================================================
// A. StdioServerRunner
// ============================================================================

TEST_CASE("StdioRunner routes response-shaped messages to handleResponse without replying", "[coverage][server-infra]")
{
  FactoryState factoryState;
  mcp::server::StdioServerRunner runner([&factoryState]() -> std::shared_ptr<mcp::server::Server> { return factoryState.create(); });

  std::ostringstream input;
  input << R"({"jsonrpc":"2.0","id":77,"result":{}})" << '\n' << R"({"jsonrpc":"2.0","id":78,"error":{"code":-32603,"message":"x"}})" << '\n';

  std::ostringstream output;
  std::ostringstream errorStream;
  std::istringstream lineInput(input.str());
  runner.run(lineInput, output, errorStream);
  REQUIRE(output.str().empty());
  REQUIRE(errorStream.str().empty());
}

TEST_CASE("StdioRunner writes openSubscriptionStream errors for subscriptions/listen", "[coverage][server-infra]")
{
  mcp::server::StdioServerRunner runner([]() -> std::shared_ptr<mcp::server::Server> { return makeListChangedServer(); });

  std::ostringstream output;
  std::ostringstream errorStream;
  // Schema-valid filter, semantically rejected: taskIds present without the
  // tasks extension declaration.
  const std::string listenLine = makeModernListenWithoutTaskExtension(5) + "\n";
  INFO("request-line: " << listenLine);
  std::istringstream input(listenLine);
  runner.run(input, output, errorStream);
  INFO("response: " << output.str());
  const std::vector<Message> messages = parseOutputLines(output.str());
  REQUIRE(messages.size() == 1);
  REQUIRE(std::holds_alternative<ErrorResponse>(messages[0]));
  const ErrorResponse &error = std::get<ErrorResponse>(messages[0]);
  REQUIRE(error.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability));
}

TEST_CASE("StdioRunner rejects unterminated EOF frame and oversize lines", "[coverage][server-infra]")
{
  mcp::server::StdioServerRunnerOptions options;
  options.transportOptions.limits.maxMessageSizeBytes = 48;

  mcp::server::StdioServerRunner runner([]() -> std::shared_ptr<mcp::server::Server> { return mcp::server::Server::create(); }, std::move(options));

  // Oversized line (with newline) then a final line without trailing newline.
  const std::string oversized = std::string(60, 'x');
  std::istringstream input(oversized + "\n" + R"({"jsonrpc":"2.0")");

  std::ostringstream output;
  std::ostringstream errorStream;
  runner.run(input, output, errorStream);

  const std::vector<Message> messages = parseOutputLines(output.str());
  REQUIRE(messages.size() == 2);
  REQUIRE(std::get<ErrorResponse>(messages[0]).error.message.find("exceeds maximum size limit") != std::string::npos);
  REQUIRE(std::get<ErrorResponse>(messages[1]).error.message.find("Unterminated EOF frame") != std::string::npos);
  REQUIRE(std::get<ErrorResponse>(messages[1]).hasUnknownId);
}

TEST_CASE("StdioRunner stop() is idempotent and preempts the input loop entirely", "[coverage][server-infra]")
{
  FactoryState factoryState;
  mcp::server::StdioServerRunner runner([&factoryState]() -> std::shared_ptr<mcp::server::Server> { return factoryState.create(); });

  runner.stop();
  runner.stop();  // noexcept + idempotent

  CountedLineStream input {std::vector<std::string> {makeInitializeRequestJson()}};
  std::ostringstream output;
  std::ostringstream errorStream;
  runner.run(input, output, errorStream);

  // Loop never extracted a line: the factory still ran once (create/start/stop
  // via the guard), but no message was processed and nothing was written.
  REQUIRE(input.extractionCount() == 0);
  REQUIRE(output.str().empty());
  REQUIRE(factoryState.count == 1);
}

TEST_CASE("StdioRunner startAsync drives run() over rebound stdin and honors stop()", "[coverage][server-infra]")
{
  FactoryState factoryState;
  mcp::server::StdioServerRunner runner([&factoryState]() -> std::shared_ptr<mcp::server::Server> { return factoryState.create(); });

  // Rebind std::cin with an immediately-EOF buffer so startAsync's run()
  // (which reads std::cin) terminates deterministically on any host.
  std::stringbuf eofBuffer;
  std::streambuf *original = std::cin.rdbuf(&eofBuffer);
  std::thread worker;
  try
  {
    worker = runner.startAsync();
    worker.join();
  }
  catch (...)
  {
    std::cin.rdbuf(original);
    throw;
  }
  std::cin.rdbuf(original);

  // run() created exactly one server, started it, and the RAII guard stopped
  // it on the EOF exit path; no input lines, no output.
  REQUIRE(factoryState.count == 1);
}

TEST_CASE("StdioRunner move construction and move assignment transfer the factory", "[coverage][server-infra]")
{
  FactoryState first;
  FactoryState second;
  FactoryState third;

  mcp::server::StdioServerRunner original([&first]() -> std::shared_ptr<mcp::server::Server> { return first.create(); });
  mcp::server::StdioServerRunner moved([&second]() -> std::shared_ptr<mcp::server::Server> { return second.create(); });

  // Move constructor transfers the second runner's state.
  mcp::server::StdioServerRunner constructed(std::move(moved));
  std::ostringstream out1;
  std::ostringstream err1;
  std::istringstream input1(makeInitializeRequestJson() + "\n");
  constructed.run(input1, out1, err1);
  REQUIRE(first.count == 0);
  REQUIRE(second.count == 1);
  REQUIRE(parseOutputLines(out1.str()).size() == 1);

  // Move assignment transfers the third runner's state.
  mcp::server::StdioServerRunner assigned([&third]() -> std::shared_ptr<mcp::server::Server> { return third.create(); });
  constructed = std::move(assigned);
  std::ostringstream out2;
  std::ostringstream err2;
  std::istringstream input2(makeInitializeRequestJson() + "\n");
  constructed.run(input2, out2, err2);
  REQUIRE(third.count == 1);
  REQUIRE(parseOutputLines(out2.str()).size() == 1);
}

// ============================================================================
// B. StreamableHttpServerRunner
// ============================================================================

namespace
{

auto makeRunnerOptions(std::string path = "/mcp", bool requireSessionId = false) -> mcp::server::StreamableHttpServerRunnerOptions
{
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.port = 0;
  options.transportOptions.http.endpoint.path = std::move(path);
  options.transportOptions.http.requireSessionId = requireSessionId;
  return options;
}

}  // namespace

TEST_CASE("StreamableRunner legacy single-server mode rejects unmatched response bodies", "[coverage][server-infra]")
{
  FactoryState factoryState;
  mcp::server::StreamableHttpServerRunner runner([&factoryState]() -> std::shared_ptr<mcp::server::Server> { return factoryState.create(); }, makeRunnerOptions("/mcp", false));
  runner.start();

  mcp::transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  mcp::transport::http::HttpClientRuntime client(std::move(clientOptions));

  // Establish the single server with initialize (legacy era).
  mcp_http::ServerRequest initRequest;
  initRequest.method = mcp_http::ServerRequestMethod::kPost;
  initRequest.path = "/mcp";
  initRequest.body = makeInitializeRequestJson();
  mcp_http::setHeader(initRequest.headers, mcp_http::kHeaderContentType, "application/json");
  const mcp_http::ServerResponse initResponse = client.execute(std::move(initRequest));
  REQUIRE(initResponse.statusCode == 200);

  // A legacy response-shaped body routes to runner handleResponse's
  // single-server branch: no in-flight request matches -> false -> HTTP 400
  // with the transport's rejection envelope.
  mcp_http::ServerRequest responseRequest;
  responseRequest.method = mcp_http::ServerRequestMethod::kPost;
  responseRequest.path = "/mcp";
  responseRequest.body = R"({"jsonrpc":"2.0","id":99,"result":{}})";
  mcp_http::setHeader(responseRequest.headers, mcp_http::kHeaderContentType, "application/json");
  const mcp_http::ServerResponse responseRejection = client.execute(std::move(responseRequest));

  REQUIRE(responseRejection.statusCode == 400);
  REQUIRE(responseRejection.body.find("Response was rejected by server policy") != std::string::npos);

  runner.stop();
  REQUIRE_FALSE(runner.isRunning());
}

TEST_CASE("StreamableRunner evicts to make room when maxSessionCount is reached", "[coverage][server-infra]")
{
  FactoryState factoryState;
  auto factory = [&factoryState]() -> std::shared_ptr<mcp::server::Server> { return factoryState.create(); };

  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions("/mcp", true);
  options.maxSessionCount = 1;

  mcp::server::StreamableHttpServerRunner runner(std::move(factory), std::move(options));
  runner.start();

  mcp::transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  mcp::transport::http::HttpClientRuntime client(std::move(clientOptions));

  auto initialize = [&client](std::optional<std::string> &sessionIdOut) -> int
  {
    mcp_http::ServerRequest request;
    request.method = mcp_http::ServerRequestMethod::kPost;
    request.path = "/mcp";
    request.body = makeInitializeRequestJson();
    mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
    const mcp_http::ServerResponse response = client.execute(std::move(request));
    const std::optional<std::string> sessionId = mcp_http::getHeader(response.headers, mcp_http::kHeaderMcpSessionId);
    sessionIdOut = sessionId;
    return response.statusCode;
  };

  std::optional<std::string> sessionA;
  std::optional<std::string> sessionB;
  REQUIRE(initialize(sessionA) == 200);
  REQUIRE(sessionA.has_value());
  REQUIRE(initialize(sessionB) == 200);
  REQUIRE(sessionB.has_value());
  REQUIRE(*sessionA != *sessionB);
  REQUIRE(factoryState.count == 2);  // the LRU eviction of A happened before B's create
  // Session A was evicted: the transport dropped its session state, so any
  // POST against A is a 404 (same contract as the streamable-runner suite's
  // LRU test).
  mcp_http::ServerRequest staleRequest;
  staleRequest.method = mcp_http::ServerRequestMethod::kPost;
  staleRequest.path = "/mcp";
  staleRequest.body = R"({"jsonrpc":"2.0","method":"test/notification","params":{}})";
  mcp_http::setHeader(staleRequest.headers, mcp_http::kHeaderContentType, "application/json");
  mcp_http::setHeader(staleRequest.headers, mcp_http::kHeaderMcpSessionId, *sessionA);
  const mcp_http::ServerResponse staleResponse = client.execute(std::move(staleRequest));

  REQUIRE(staleResponse.statusCode == 404);

  // Session B is still alive: a plain notification is accepted (202). A
  // request would 400 until notifications/initialized, same as the reference
  // LRU suite's expectation.
  mcp_http::ServerRequest aliveRequest;
  aliveRequest.method = mcp_http::ServerRequestMethod::kPost;
  aliveRequest.path = "/mcp";
  aliveRequest.body = R"({"jsonrpc":"2.0","method":"test/notification","params":{}})";
  mcp_http::setHeader(aliveRequest.headers, mcp_http::kHeaderContentType, "application/json");
  mcp_http::setHeader(aliveRequest.headers, mcp_http::kHeaderMcpSessionId, *sessionB);
  const mcp_http::ServerResponse aliveResponse = client.execute(std::move(aliveRequest));
  REQUIRE(aliveResponse.statusCode == 202);

  runner.stop();
}

TEST_CASE("StreamableRunner options() exposes the negotiated configuration", "[coverage][server-infra]")
{
  FactoryState factoryState;
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions("/moved", true);
  options.maxSessionCount = 4;
  options.idleSessionTimeout = std::chrono::milliseconds {60000};

  mcp::server::StreamableHttpServerRunner runner([&factoryState]() -> std::shared_ptr<mcp::server::Server> { return factoryState.create(); }, std::move(options));

  REQUIRE(runner.options().transportOptions.http.requireSessionId == true);
  REQUIRE(runner.options().transportOptions.http.endpoint.path == "/moved");
  REQUIRE(runner.options().maxSessionCount.value() == 4);
  REQUIRE(runner.options().idleSessionTimeout.value() == std::chrono::milliseconds {60000});
  REQUIRE_FALSE(runner.isRunning());
  REQUIRE(runner.localPort() == 0);

  runner.start();
  REQUIRE(runner.isRunning());
  REQUIRE(runner.localPort() > 0);
  runner.stop();
  runner.stop();  // idempotent, noexcept
  REQUIRE_FALSE(runner.isRunning());
}

// ============================================================================
// C. Router
// ============================================================================

TEST_CASE("Router unregisterHandler reports precise removal outcomes", "[coverage][server-infra]")
{
  Router router;

  router.registerRequestHandler("echo",
                                [](const RequestContext &, const Request &request) -> std::future<Response>
                                {
                                  SuccessResponse response;
                                  response.id = request.id;
                                  response.result = JsonValue::object();
                                  return detail_helpers::makeReadyResponseFuture(Response {std::move(response)});
                                });
  router.registerNotificationHandler("notice", [](const RequestContext &, const Notification &) -> void {});

  REQUIRE(router.unregisterHandler("missing") == false);
  REQUIRE(router.unregisterHandler("notice") == true);  // notification-only map hit
  REQUIRE(router.unregisterHandler("notice") == false);  // already gone
  REQUIRE(router.unregisterHandler("echo") == true);
  REQUIRE(router.unregisterHandler("echo") == false);

  Request request;
  request.id = std::int64_t {1};
  request.method = "echo";
  const Response response = router.dispatchRequest(RequestContext {}, request).get();
  REQUIRE(std::holds_alternative<ErrorResponse>(response));
  REQUIRE(std::get<ErrorResponse>(response).error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound));
}

TEST_CASE("Router sync handler throw becomes internal error and is reported", "[coverage][server-infra]")
{
  ReporterLog reporterLog;
  RouterOptions options;
  options.errorReporter = makeReporter(reporterLog);
  Router router(std::move(options));

  router.registerRequestHandler("boom", [](const RequestContext &, const Request &) -> std::future<Response> { throw std::runtime_error("sync-boom"); });

  Request request;
  request.id = std::int64_t {1};
  request.method = "boom";
  const Response response = router.dispatchRequest(RequestContext {}, request).get();

  REQUIRE(std::holds_alternative<ErrorResponse>(response));
  const ErrorResponse &error = std::get<ErrorResponse>(response);
  REQUIRE(error.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInternalError));
  REQUIRE(error.error.message == "Request handler threw an exception.");

  bool reported = false;
  for (const mcp::sdk::ErrorEvent &event : reporterLog.snapshot())
  {
    if (event.component() == "Router::dispatchRequest(sync handler)")
    {
      reported = true;
    }
  }
  REQUIRE(reported);
}

TEST_CASE("Router rejects duplicate request ids and caps concurrent inbound work", "[coverage][server-infra]")
{
  ReporterLog reporterLog;
  RouterOptions options;
  options.errorReporter = makeReporter(reporterLog);
  options.maxConcurrentInFlightRequests = 1;
  Router router(std::move(options));

  std::promise<Response> held;
  auto heldFuture = std::make_shared<std::future<Response>>(held.get_future());

  router.registerRequestHandler("hold",
                                [heldFuture](const RequestContext &, const Request &) -> std::future<Response>
                                {
                                  std::promise<Response> forwarding;
                                  std::future<Response> future = forwarding.get_future();
                                  // Complete asynchronously when the test releases `held`.
                                  std::thread(
                                    [heldFuture, promise = std::move(forwarding)]() mutable
                                    {
                                      Response carried = heldFuture->get();
                                      promise.set_value(std::move(carried));
                                    })
                                    .detach();
                                  return future;
                                });
  router.registerRequestHandler("quick",
                                [](const RequestContext &, const Request &request) -> std::future<Response>
                                {
                                  SuccessResponse response;
                                  response.id = request.id;
                                  response.result = JsonValue::object();
                                  return detail_helpers::makeReadyResponseFuture(Response {std::move(response)});
                                });

  Request first;
  first.id = std::int64_t {10};
  first.method = "hold";
  std::future<Response> firstFuture = router.dispatchRequest(RequestContext {}, first);

  // Same sender (empty context) reusing an id: rejected before capacity checks.
  Request duplicateId;
  duplicateId.id = std::int64_t {10};
  duplicateId.method = "quick";
  const Response duplicate = router.dispatchRequest(RequestContext {}, duplicateId).get();
  REQUIRE(std::holds_alternative<ErrorResponse>(duplicate));
  REQUIRE(std::get<ErrorResponse>(duplicate).error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidRequest));

  // Different id, but the single inbound slot is occupied.
  Request second;
  second.id = std::int64_t {11};
  second.method = "quick";
  const Response overCapacity = router.dispatchRequest(RequestContext {}, second).get();
  REQUIRE(std::holds_alternative<ErrorResponse>(overCapacity));
  REQUIRE(std::get<ErrorResponse>(overCapacity).error.message.find("max concurrent in-flight") != std::string::npos);

  SuccessResponse carried;
  carried.id = std::int64_t {10};
  carried.result = JsonValue::object();
  held.set_value(Response {std::move(carried)});
  REQUIRE(std::holds_alternative<SuccessResponse>(firstFuture.get()));
}

TEST_CASE("Router request timeout completes future and emits cancellation notification", "[coverage][server-infra]")
{
  std::mutex senderMutex;
  std::vector<Message> sent;
  auto recorder = [&senderMutex, &sent](const RequestContext &, const Message &message) -> void
  {
    const std::scoped_lock lock(senderMutex);
    sent.push_back(message);
  };

  Router router;
  router.setOutboundMessageSender(recorder);

  Request request;
  request.id = std::int64_t {500};
  request.method = "slow";
  mcp::jsonrpc::OutboundRequestOptions sendOptions;
  sendOptions.timeout = std::chrono::milliseconds {20};
  std::future<Response> future = router.sendRequest(RequestContext {}, request, sendOptions);
  const Response timedOut = future.get();
  REQUIRE(std::holds_alternative<ErrorResponse>(timedOut));
  REQUIRE(std::get<ErrorResponse>(timedOut).error.message == "Request timed out.");

  // Late response for the timed-out id is ignored (false), and the runner saw
  // the outbound request plus a cancellation notification.
  SuccessResponse late;
  late.id = std::int64_t {500};
  late.result = JsonValue::object();
  REQUIRE(router.dispatchResponse(RequestContext {}, Response {late}) == false);

  // The outbound request is dispatched synchronously by sendRequest; the
  // cancellation notification is emitted from the timeout pool thread right
  // after the promise completes. Poll for both under one mutex (a plain read
  // races the async dispatch, especially under instrumented builds).
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  bool sawRequest = false;
  bool sawCancel = false;
  while ((!sawRequest || !sawCancel) && std::chrono::steady_clock::now() < deadline)
  {
    {
      const std::scoped_lock lock(senderMutex);
      for (const Message &message : sent)
      {
        if (std::holds_alternative<Request>(message) && std::get<Request>(message).method == "slow")
        {
          sawRequest = true;
        }
        if (std::holds_alternative<Notification>(message) && std::get<Notification>(message).method == "notifications/cancelled")
        {
          sawCancel = true;
        }
      }
    }
    if (!sawRequest || !sawCancel)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
  REQUIRE(sawRequest);
  REQUIRE(sawCancel);
}

TEST_CASE("Router outbound send failures surface as internal errors with catch-all handling", "[coverage][server-infra]")
{
  // (a) No sender configured at all.
  Router withoutSender;
  Request request;
  request.id = std::int64_t {600};
  request.method = "ping";
  Response failedSend = withoutSender.sendRequest(RequestContext {}, request).get();
  REQUIRE(std::holds_alternative<ErrorResponse>(failedSend));
  REQUIRE(std::get<ErrorResponse>(failedSend).error.message == "Failed to send outbound request.");

  // (b) Sender throws a std::exception: what() is reported as the failure reason.
  Router stdThrower;
  stdThrower.setOutboundMessageSender([](const RequestContext &, const Message &) -> void { throw std::runtime_error("sender-boom"); });
  request.id = std::int64_t {601};
  failedSend = stdThrower.sendRequest(RequestContext {}, request).get();
  REQUIRE(std::holds_alternative<ErrorResponse>(failedSend));
  REQUIRE(std::get<ErrorResponse>(failedSend).error.message == "Failed to send outbound request.");
  REQUIRE(std::get<ErrorResponse>(failedSend).error.data.has_value());

  // (c) Sender throws a non-std value: dispatchOutboundMessage catch(...) maps it to "unknown exception".
  Router intThrower;
  intThrower.setOutboundMessageSender([](const RequestContext &, const Message &) -> void { throw int {5}; });
  request.id = std::int64_t {602};
  failedSend = intThrower.sendRequest(RequestContext {}, request).get();
  REQUIRE(std::holds_alternative<ErrorResponse>(failedSend));
  REQUIRE(std::get<ErrorResponse>(failedSend).error.message == "Failed to send outbound request.");
  REQUIRE(std::get<ErrorResponse>(failedSend).error.data.has_value());
}

TEST_CASE("Router task-augmented timeout publishes pending cancellation instead of cancel message", "[coverage][server-infra]")
{
  std::vector<Message> sent;
  Router router;
  router.setOutboundMessageSender([&sent](const RequestContext &, const Message &message) -> void { sent.push_back(message); });

  Request request;
  request.id = std::int64_t {700};
  request.method = "tools/call";
  JsonValue params = JsonValue::object();
  params["task"] = JsonValue::object();  // marks the request task-augmented
  request.params = params;
  mcp::jsonrpc::OutboundRequestOptions sendOptions;
  sendOptions.timeout = std::chrono::milliseconds {20};
  Response timedOut = router.sendRequest(RequestContext {}, request, sendOptions).get();
  REQUIRE(std::get<ErrorResponse>(timedOut).error.message == "Request timed out.");

  // Only the original request went out: with taskAugmented and no taskId the
  // timeout publishes a pending cancellation and sends nothing further.
  REQUIRE(sent.size() == 1);
  REQUIRE(std::holds_alternative<Request>(sent[0]));

  // A late CreateTaskResult-shaped response consumes the pending cancellation
  // entry and answers with tasks/cancel (dispatchResponse late-cancel branch).
  SuccessResponse taskResult;
  taskResult.id = std::int64_t {700};
  taskResult.result = JsonValue::object();
  taskResult.result["taskType"] = std::string("create_task");
  taskResult.result["taskId"] = std::string("task-1");
  REQUIRE(router.dispatchResponse(RequestContext {}, Response {taskResult}) == false);
}

// ============================================================================
// D. Session
// ============================================================================

TEST_CASE("Session handler registration overwrite, role, stateless mode and async request", "[coverage][server-infra]")
{
  mcp::lifecycle::Session session;

  REQUIRE(session.role() == mcp::lifecycle::session::SessionRole::kClient);
  REQUIRE_FALSE(session.statelessMode());

  // Re-registering the same method replaces the handler without throwing.
  session.registerRequestHandler("custom",
                                 [](const RequestContext &, const Request &request) -> std::future<Response>
                                 {
                                   SuccessResponse response;
                                   response.id = request.id;
                                   response.result = JsonValue::object();
                                   return detail_helpers::makeReadyResponseFuture(Response {std::move(response)});
                                 });
  REQUIRE_NOTHROW(session.registerRequestHandler(
    "custom", [](const RequestContext &, const Request &) -> std::future<Response> { return detail_helpers::makeReadyResponseFuture(Response {ErrorResponse {}}); }));
  REQUIRE_NOTHROW(session.registerNotificationHandler("notice", [](const RequestContext &, const Notification &) -> void {}));
  REQUIRE_NOTHROW(session.registerNotificationHandler("notice", [](const RequestContext &, const Notification &) -> void {}));

  // Legacy client lifecycle gating rejects non-initialize requests from Created.
  REQUIRE_THROWS_AS(session.sendRequest("ping", JsonValue::object()), mcp::lifecycle::session::LifecycleError);
  bool threwFromAsync = false;
  try
  {
    session.sendRequestAsync("ping", JsonValue::object(), [](const Response &) -> void {});
  }
  catch (const mcp::lifecycle::session::LifecycleError &)
  {
    threwFromAsync = true;
  }
  REQUIRE(threwFromAsync);

  // Stateless mode suspends the gating and the compat wrapper delivers its
  // placeholder response to the callback.
  session.setStatelessMode(true);
  REQUIRE(session.statelessMode());
  bool callbackFired = false;
  session.sendRequestAsync("ping",
                           JsonValue::object(),
                           [&callbackFired](const Response &response) -> void
                           {
                             callbackFired = true;
                             CHECK(std::holds_alternative<ErrorResponse>(response));
                           });
  REQUIRE(callbackFired);

  std::future<Response> placeholder = session.sendRequest("ping", JsonValue::object());
  REQUIRE(std::holds_alternative<ErrorResponse>(placeholder.get()));

  session.setStatelessMode(false);
  REQUIRE_FALSE(session.statelessMode());

  session.setRole(mcp::lifecycle::session::SessionRole::kServer);
  REQUIRE(session.role() == mcp::lifecycle::session::SessionRole::kServer);
  // A server-role session cannot send feature requests before operating.
  REQUIRE_THROWS_AS(session.sendRequest("tools/list", JsonValue::object()), mcp::lifecycle::session::LifecycleError);

  session.stop();  // noexcept from Created state
}

// ============================================================================
// E. server::detail helpers
// ============================================================================

TEST_CASE("encodeStandardBase64 covers every remainder class and non-ASCII bytes", "[coverage][server-infra]")
{
  REQUIRE(detail_helpers::encodeStandardBase64("") == "");
  REQUIRE(detail_helpers::encodeStandardBase64("f") == "Zg==");
  REQUIRE(detail_helpers::encodeStandardBase64("fo") == "Zm8=");
  REQUIRE(detail_helpers::encodeStandardBase64("foo") == "Zm9v");
  REQUIRE(detail_helpers::encodeStandardBase64("foobar") == "Zm9vYmFy");
  // High bytes must be treated as unsigned octets (é = 0xC3 0xA9).
  REQUIRE(detail_helpers::encodeStandardBase64(std::string("\xC3\xA9")) == "w6k=");
  REQUIRE(detail_helpers::encodeStandardBase64(std::string("\xFF\xFE\xFD")) == "//79");
}

TEST_CASE("log level helpers cover every weight and parse/serialize round-trip", "[coverage][server-infra]")
{
  const std::vector<mcp::server::LogLevel> levels {mcp::server::LogLevel::kDebug,
                                                   mcp::server::LogLevel::kInfo,
                                                   mcp::server::LogLevel::kNotice,
                                                   mcp::server::LogLevel::kWarning,
                                                   mcp::server::LogLevel::kError,
                                                   mcp::server::LogLevel::kCritical,
                                                   mcp::server::LogLevel::kAlert,
                                                   mcp::server::LogLevel::kEmergency};

  int previousWeight = -1;
  for (mcp::server::LogLevel level : levels)
  {
    const int weight = detail_helpers::logLevelWeight(level);
    REQUIRE(weight > previousWeight);
    previousWeight = weight;

    const std::string_view name = detail_helpers::logLevelToString(level);
    REQUIRE_FALSE(name.empty());
    REQUIRE(detail_helpers::parseLogLevel(name).value() == level);
  }

  REQUIRE(detail_helpers::parseLogLevel("verbose").has_value() == false);
  REQUIRE(detail_helpers::parseLogLevel("").has_value() == false);
}

TEST_CASE("pagination cursors round-trip and every malformed form parses to nullopt", "[coverage][server-infra]")
{
  using mcp::server::ListEndpoint;

  const std::string toolsCursor = detail_helpers::makePaginationCursor(ListEndpoint::kTools, 50);
  REQUIRE(detail_helpers::parsePaginationCursor(ListEndpoint::kTools, toolsCursor) == std::optional<std::size_t> {50});
  REQUIRE(detail_helpers::makePaginationCursor(ListEndpoint::kTools, 0) != detail_helpers::makePaginationCursor(ListEndpoint::kPrompts, 0));

  // Wrong endpoint label: same payload shape, different label.
  const std::string promptsCursor = detail_helpers::makePaginationCursor(ListEndpoint::kPrompts, 7);
  REQUIRE(detail_helpers::parsePaginationCursor(ListEndpoint::kTools, promptsCursor) == std::nullopt);
  REQUIRE(detail_helpers::parsePaginationCursor(ListEndpoint::kPrompts, promptsCursor) == std::optional<std::size_t> {7});

  REQUIRE(detail_helpers::parsePaginationCursor(ListEndpoint::kTools, "") == std::nullopt);  // empty
  REQUIRE(detail_helpers::parsePaginationCursor(ListEndpoint::kTools, "!!!not-base64!!!") == std::nullopt);  // invalid chars
  REQUIRE(detail_helpers::parsePaginationCursor(ListEndpoint::kTools, "bm8tbm90LWEtY3Vyc29y") == std::nullopt);  // decodes, wrong prefix

  // Payloads are base64url-no-pad; craft malformed bodies with that alphabet so
  // the failure lands in the decode/prefix/stoull branches, not the charset gate.
  REQUIRE(detail_helpers::parsePaginationCursor(ListEndpoint::kTools, mcp::detail::encodeBase64UrlNoPad("mcp:v1:tools:12x")) == std::nullopt);  // trailing garbage
  REQUIRE(detail_helpers::parsePaginationCursor(ListEndpoint::kTools, mcp::detail::encodeBase64UrlNoPad("mcp:v1:tools:")) == std::nullopt);  // empty index
  REQUIRE(detail_helpers::parsePaginationCursor(ListEndpoint::kTools, mcp::detail::encodeBase64UrlNoPad("mcp:v1:tools:99999999999999999999999")) == std::nullopt);  // stoull throws
}

TEST_CASE("validateParamsObject rejects missing and non-object params", "[coverage][server-infra]")
{
  Request request;
  request.id = std::int64_t {1};

  const std::optional<Response> missing = detail_helpers::validateParamsObject(request, "tools/call");
  REQUIRE(missing.has_value());
  REQUIRE(std::get<ErrorResponse>(*missing).error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidParams));
  REQUIRE(std::get<ErrorResponse>(*missing).error.message == "tools/call requires params object");

  request.params = JsonValue::array();
  REQUIRE(detail_helpers::validateParamsObject(request, "tools/call").has_value());

  request.params = JsonValue::object();
  REQUIRE_FALSE(detail_helpers::validateParamsObject(request, "tools/call").has_value());
}

TEST_CASE("serializeServerCapabilitiesForDiscover filters malformed extension entries", "[coverage][server-infra]")
{
  mcp::sdk::ExtensionsMap extensions;
  extensions["vendor/valid"] = JsonValue::object();
  extensions["vendor/valid"]["mode"] = std::string("fast");
  extensions["no-slash"] = JsonValue::object();  // invalid identifier -> dropped
  extensions["vendor/bad"] = JsonValue(std::int64_t {5});  // non-object settings -> dropped

  mcp::lifecycle::session::ToolsCapability toolsCapability;
  toolsCapability.listChanged = true;
  mcp::lifecycle::session::TasksCapability tasksCapability;
  mcp::lifecycle::session::ServerCapabilities capabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt, extensions);

  const JsonValue discoverPayload = detail_helpers::serializeServerCapabilitiesForDiscover(capabilities);
  REQUIRE(discoverPayload.contains("extensions"));
  const JsonValue &emitted = discoverPayload.at("extensions");
  REQUIRE(emitted.contains("vendor/valid"));
  REQUIRE(emitted.at("vendor/valid").at("mode").as<std::string>() == "fast");
  REQUIRE_FALSE(emitted.contains("no-slash"));
  REQUIRE_FALSE(emitted.contains("vendor/bad"));
  REQUIRE(emitted.contains(std::string(detail_helpers::kTasksExtensionIdentifier)));  // tasks bridge
  REQUIRE(discoverPayload.contains("tools"));

  // Only-dropped case: no valid entries and no tasks -> key omitted entirely.
  mcp::sdk::ExtensionsMap onlyBad;
  onlyBad["no-slash"] = JsonValue::object();
  mcp::lifecycle::session::ServerCapabilities allBad(std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, onlyBad);
  const JsonValue allBadPayload = detail_helpers::serializeServerCapabilitiesForDiscover(allBad);
  REQUIRE_FALSE(allBadPayload.contains("extensions"));
}

TEST_CASE("isRequiredClientCapabilityDeclared honours object-valued capabilities only", "[coverage][server-infra]")
{
  RequestContext context;
  REQUIRE_FALSE(detail_helpers::isRequiredClientCapabilityDeclared(context, "elicitation"));

  context.clientCapabilities = JsonValue::array();
  REQUIRE_FALSE(detail_helpers::isRequiredClientCapabilityDeclared(context, "elicitation"));

  JsonValue caps = JsonValue::object();
  caps["elicitation"] = JsonValue::object();
  context.clientCapabilities = caps;
  REQUIRE(detail_helpers::isRequiredClientCapabilityDeclared(context, "elicitation"));
  REQUIRE_FALSE(detail_helpers::isRequiredClientCapabilityDeclared(context, "sampling"));

  caps["elicitation"] = std::int64_t {5};
  context.clientCapabilities = caps;
  REQUIRE_FALSE(detail_helpers::isRequiredClientCapabilityDeclared(context, "elicitation"));
}

TEST_CASE("executeToolCall covers validation, handler-throw, MRTR gating and output-schema branches", "[coverage][server-infra]")
{
  RequestContext legacyContext;  // protocolVersion defaults to legacy
  RequestContext modernContext;
  modernContext.protocolVersion = std::string(mcp::sdk::kProtocolVersion20260728);

  mcp::server::ToolDefinition definition;
  definition.name = "worker";
  definition.inputSchema = JsonValue::object();
  definition.inputSchema["type"] = std::string("object");
  definition.inputSchema["properties"] = JsonValue::object();
  definition.inputSchema["properties"]["count"] = JsonValue::object();
  definition.inputSchema["properties"]["count"]["type"] = std::string("integer");

  // 1) Input schema violation short-circuits to an isError success response.
  {
    const Response response = detail_helpers::executeToolCall(
      legacyContext,
      RequestId {std::int64_t {1}},
      "worker",
      definition,
      [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult::text("no"); },
      JsonValue::parse(R"({"count":"bad"})"));
    REQUIRE(std::holds_alternative<SuccessResponse>(response));
    REQUIRE(std::get<SuccessResponse>(response).result.at("isError").as<bool>());
    REQUIRE(std::get<SuccessResponse>(response).result.at("content")[0].at("text").as<std::string>().find("input validation failed") != std::string::npos);
  }

  // 2) Handler throwing a std::exception becomes the failure text.
  {
    const Response response = detail_helpers::executeToolCall(
      legacyContext,
      RequestId {std::int64_t {2}},
      "worker",
      definition,
      [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { throw std::runtime_error("boom"); },
      JsonValue::object());
    REQUIRE(std::get<SuccessResponse>(response).result.at("content")[0].at("text").as<std::string>() == "Tool execution failed: boom");
    REQUIRE(std::get<SuccessResponse>(response).result.at("isError").as<bool>());
  }

  // 3) input_required under a legacy peer is downgraded to an error text.
  {
    const Response response = detail_helpers::executeToolCall(
      legacyContext,
      RequestId {std::int64_t {3}},
      "worker",
      definition,
      [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
      {
        mcp::server::CallToolResult result;
        mcp::mrtr::InputRequiredResult inputRequired;
        inputRequired.requestState = std::string("state");
        result.inputRequired = inputRequired;
        return result;
      },
      JsonValue::object());
    REQUIRE(std::get<SuccessResponse>(response).result.at("content")[0].at("text").as<std::string>().find("does not support multi round-trip") != std::string::npos);
  }

  // 4) Modern MRTR with undeclared client capability -> -32021 error response.
  {
    modernContext.clientCapabilities = JsonValue::object();  // empty: elicitation not declared
    const Response response = detail_helpers::executeToolCall(
      modernContext,
      RequestId {std::int64_t {4}},
      "worker",
      definition,
      [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
      {
        mcp::server::CallToolResult result;
        mcp::mrtr::InputRequiredResult inputRequired;
        mcp::mrtr::InputRequests requests;
        JsonValue elicit = JsonValue::object();
        elicit["method"] = std::string("elicitation/create");
        elicit["params"] = JsonValue::object();
        requests["a"] = std::move(elicit);
        inputRequired.inputRequests = requests;
        result.inputRequired = inputRequired;
        return result;
      },
      JsonValue::object());
    REQUIRE(std::holds_alternative<ErrorResponse>(response));
    REQUIRE(std::get<ErrorResponse>(response).error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability));
    modernContext.clientCapabilities.reset();
  }

  // 5) Modern input_required without inputRequests or requestState -> invalid params.
  {
    const Response response = detail_helpers::executeToolCall(
      modernContext,
      RequestId {std::int64_t {5}},
      "worker",
      definition,
      [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
      {
        mcp::server::CallToolResult result;
        result.inputRequired = mcp::mrtr::InputRequiredResult {};
        return result;
      },
      JsonValue::object());
    REQUIRE(std::holds_alternative<ErrorResponse>(response));
    REQUIRE(std::get<ErrorResponse>(response).error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidParams));
  }

  // 6) Non-array content from a handler is replaced with a fixed error payload.
  {
    const Response response = detail_helpers::executeToolCall(
      legacyContext,
      RequestId {std::int64_t {6}},
      "worker",
      definition,
      [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
      {
        mcp::server::CallToolResult result;
        result.content = JsonValue::parse("5");
        return result;
      },
      JsonValue::object());
    REQUIRE(std::get<SuccessResponse>(response).result.at("content")[0].at("text").as<std::string>() == "Tool returned invalid content payload");
  }

  // 7) outputSchema declared but no structuredContent (legacy wording).
  {
    mcp::server::ToolDefinition schemaTool = definition;
    schemaTool.outputSchema = JsonValue::parse(R"({"type":"object"})");
    const Response response = detail_helpers::executeToolCall(
      legacyContext,
      RequestId {std::int64_t {7}},
      "worker",
      schemaTool,
      [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult::text("x"); },
      JsonValue::object());
    REQUIRE(std::get<SuccessResponse>(response).result.at("content")[0].at("text").as<std::string>().find("structuredContent") != std::string::npos);
  }
}

// ============================================================================
// F. Validator
// ============================================================================

TEST_CASE("Pinned validator routes tasks methods through the extension definition with diagnostics", "[coverage][server-infra]")
{
  const schema_ns::Validator validator = schema_ns::Validator::loadPinnedMcpSchema();

  // Valid tasks/update request passes the extension definition (params
  // require taskId + inputResponses).
  const JsonValue good = JsonValue::parse(R"({"jsonrpc":"2.0","id":1,"method":"tasks/update","params":{"taskId":"t-1","inputResponses":{}}})");
  const schema_ns::ValidationResult goodResult = validator.validateMcpMethodMessage(good);
  REQUIRE(goodResult.valid);
  REQUIRE(goodResult.diagnostics.empty());

  // Missing the required 'inputResponses' member -> extension-definition
  // diagnostics are collected.
  const JsonValue bad = JsonValue::parse(R"({"jsonrpc":"2.0","id":2,"method":"tasks/update","params":{"taskId":"t-1","status":"bogus"}})");
  const schema_ns::ValidationResult badResult = validator.validateMcpMethodMessage(bad);
  REQUIRE_FALSE(badResult.valid);
  REQUIRE_FALSE(badResult.diagnostics.empty());
  bool located = false;
  for (const schema_ns::ValidationDiagnostic &diagnostic : badResult.diagnostics)
  {
    if (!diagnostic.instanceLocation.empty())
    {
      located = true;
    }
  }
  REQUIRE(located);

  // notifications/tasks with a wrong status also fails via the extension path.
  const JsonValue badNotification =
    JsonValue::parse(R"({"jsonrpc":"2.0","method":"notifications/tasks","params":{"taskId":"t-1","status":"nope","createdAt":"x","lastUpdatedAt":"y","ttlMs":1}})");
  REQUIRE_FALSE(validator.validateMcpMethodMessage(badNotification).valid);

  // Unknown methods with an id fall back to the generic request definition.
  const JsonValue unknownRequest = JsonValue::parse(R"({"jsonrpc":"2.0","id":3,"method":"vendor/whatever"})");
  REQUIRE(validator.validateMcpMethodMessage(unknownRequest).valid);
}

TEST_CASE("Modern-revision validator loads and validates modern messages", "[coverage][server-infra]")
{
  const schema_ns::Validator modernValidator = schema_ns::Validator::loadPinnedMcpSchemaForRevision(mcp::sdk::kProtocolVersion20260728);
  REQUIRE_FALSE(modernValidator.metadata().upstreamRef.empty());

  const JsonValue modernCall = JsonValue::parse(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"x","arguments":{}}})");
  // The modern revision requires per-request _meta: a bare call is rejected.
  REQUIRE_FALSE(modernValidator.validateMcpMethodMessage(modernCall).valid);
}

TEST_CASE("Schema scan reports invalid, relative and unresolvable refs, budgets and byte caps", "[coverage][server-infra]")
{
  // Invalid $ref URI (uri parse throws internally).
  {
    const JsonValue schema = JsonValue::parse(R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","$ref":"http://[bad"})");
    const schema_ns::ValidationResult result = schema_ns::Validator::validateInstanceAgainstSchema(schema, JsonValue::object());
    REQUIRE_FALSE(result.valid);
    REQUIRE(result.diagnostics[0].message.find("not a valid URI") != std::string::npos);
  }

  // Relative $ref without a base URI.
  {
    const JsonValue schema = JsonValue::parse(R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","$ref":"other.json#/defs/x"})");
    const schema_ns::ValidationResult result = schema_ns::Validator::validateInstanceAgainstSchema(schema, JsonValue::object());
    REQUIRE_FALSE(result.valid);
    REQUIRE(result.diagnostics[0].message.find("Relative $ref") != std::string::npos);
  }

  // Absolute external $ref with no resolver configured.
  {
    const JsonValue schema = JsonValue::parse(R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","$ref":"http://example.com/a.json"})");
    const schema_ns::ValidationResult result = schema_ns::Validator::validateInstanceAgainstSchema(schema, JsonValue::object());
    REQUIRE_FALSE(result.valid);
    REQUIRE(result.diagnostics[0].message.find("no schema resolver is configured") != std::string::npos);
  }

  // Resolver that provides a non-schema (array) document. (A resolver-
  // returned null document is treated as an empty annotation in modern mode
  // and validates cleanly — probe-verified, locked as contract below.)
  {
    const JsonValue schema = JsonValue::parse(R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","$ref":"http://example.com/missing.json"})");
    schema_ns::SchemaValidationOptions options;
    options.mode = schema_ns::ToolSchemaMode::kModern;
    options.resolver = [](const std::string &) -> JsonValue { return JsonValue::parse("[1,2]"); };
    const schema_ns::ValidationResult result = schema_ns::Validator::validateInstanceAgainstSchema(schema, JsonValue::object(), options);
    REQUIRE_FALSE(result.valid);
    REQUIRE(result.diagnostics[0].message.find("did not provide a schema document") != std::string::npos);
  }

  // Resolver returning a null document in modern mode: accepted vacuously.
  {
    const JsonValue schema = JsonValue::parse(R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","$ref":"http://example.com/nullish.json"})");
    schema_ns::SchemaValidationOptions options;
    options.mode = schema_ns::ToolSchemaMode::kModern;
    options.resolver = [](const std::string &) -> JsonValue { return JsonValue(); };
    const schema_ns::ValidationResult result = schema_ns::Validator::validateInstanceAgainstSchema(schema, JsonValue::object(), options);
    REQUIRE(result.valid);
  }

  // External-document cycle beyond a zero cycle budget.
  {
    const JsonValue schema = JsonValue::parse(R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","$ref":"http://example.com/a.json"})");
    schema_ns::SchemaValidationOptions options;
    options.mode = schema_ns::ToolSchemaMode::kModern;
    options.budget.maxRefCycles = 0;
    options.resolver = [](const std::string &uri) -> JsonValue
    {
      JsonValue document = JsonValue::object();
      document["$ref"] = uri == "http://example.com/a.json" ? std::string("http://example.com/b.json") : std::string("http://example.com/a.json");
      return document;
    };
    const schema_ns::ValidationResult result = schema_ns::Validator::validateInstanceAgainstSchema(schema, JsonValue::object(), options);
    REQUIRE_FALSE(result.valid);
    REQUIRE(result.diagnostics[0].message.find("cycle exceeds the maximum cycle budget") != std::string::npos);
  }

  // Reference nesting beyond a zero depth budget.
  {
    const JsonValue schema = JsonValue::parse(R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","$ref":"http://example.com/a.json"})");
    schema_ns::SchemaValidationOptions options;
    options.mode = schema_ns::ToolSchemaMode::kModern;
    options.budget.maxRefDepth = 0;
    options.resolver = [](const std::string &) -> JsonValue { return JsonValue::parse(R"({"type":"object"})"); };
    const schema_ns::ValidationResult result = schema_ns::Validator::validateInstanceAgainstSchema(schema, JsonValue::object(), options);
    REQUIRE_FALSE(result.valid);
    REQUIRE(result.diagnostics[0].message.find("maximum depth") != std::string::npos);
  }

  // Serialized-schema byte budget.
  {
    const JsonValue schema = JsonValue::parse(R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"a":{"type":"string"}}})");
    schema_ns::SchemaValidationOptions options;
    options.budget.maxSchemaBytes = 8;
    const schema_ns::ValidationResult result = schema_ns::Validator::validateInstanceAgainstSchema(schema, JsonValue::object(), options);
    REQUIRE_FALSE(result.valid);
    REQUIRE(result.diagnostics[0].message.find("maximum total size") != std::string::npos);
  }

  // An absolute $id becomes the base URI for relative refs (scan succeeds).
  {
    const JsonValue schema =
      JsonValue::parse(R"({"$schema":"https://json-schema.org/draft/2020-12/schema","$id":"http://example.com/root.json","type":"object","$ref":"sub.json"})");
    schema_ns::SchemaValidationOptions options;
    options.mode = schema_ns::ToolSchemaMode::kModern;
    std::string resolvedUri;
    options.resolver = [&resolvedUri](const std::string &uri) -> JsonValue
    {
      resolvedUri = uri;
      return JsonValue::parse(R"({"type":"object"})");
    };
    const schema_ns::ValidationResult result = schema_ns::Validator::validateInstanceAgainstSchema(schema, JsonValue::object(), options);
    REQUIRE(result.valid);
    REQUIRE(resolvedUri == "http://example.com/sub.json");  // merged against the $id base
  }

  // A malformed $id is rejected by the scan itself (checked before the
  // relative $ref resolution: the scan aborts at the first error).
  {
    const JsonValue schema = JsonValue::parse(R"({"$schema":"https://json-schema.org/draft/2020-12/schema","$id":"not a uri","type":"object","$ref":"sub.json"})");
    const schema_ns::ValidationResult result = schema_ns::Validator::validateInstanceAgainstSchema(schema, JsonValue::object());
    REQUIRE_FALSE(result.valid);
    REQUIRE(result.diagnostics[0].message.find("'$id' value is not a valid URI") != std::string::npos);
  }
}

TEST_CASE("Schema compilation failures are reported for tool schema and instance validation", "[coverage][server-infra]")
{
  const schema_ns::Validator validator = schema_ns::Validator::loadPinnedMcpSchema();

  const JsonValue broken = JsonValue::parse(R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"bogus"})");

  const schema_ns::ValidationResult instanceResult = schema_ns::Validator::validateInstanceAgainstSchema(broken, JsonValue::object());
  REQUIRE_FALSE(instanceResult.valid);
  REQUIRE(instanceResult.diagnostics[0].message.find("Schema compilation failed") != std::string::npos);

  schema_ns::SchemaValidationOptions modernOptions;
  modernOptions.mode = schema_ns::ToolSchemaMode::kModern;
  const schema_ns::ValidationResult toolResult = validator.validateToolSchema(broken, schema_ns::ToolSchemaKind::kInput, modernOptions);
  REQUIRE_FALSE(toolResult.valid);
  REQUIRE(toolResult.diagnostics[0].message.find("Schema compilation failed") != std::string::npos);
}
