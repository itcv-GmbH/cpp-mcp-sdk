// Regressions for the Streamable HTTP runner rows of the gap inventory
// (.mydocs/plans/plan-concurrency-model.md, Appendix A): G-02, G-06, G-07,
// G-08, G-14, G-24 and G-25. Each case drives a StreamableHttpServerRunner
// through a raw HttpClientRuntime peer and asserts the behaviour the plan
// wants after the fix (row CM-12 and the HSV acceptance list).

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/oauth_server_authorization_options.hpp>
#include <mcp/auth/oauth_token_verification_request.hpp>
#include <mcp/auth/oauth_token_verification_result.hpp>
#include <mcp/auth/oauth_token_verifier.hpp>
#include <mcp/http/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/util/in_memory_task_store.hpp>
#include <mcp/util/task_status.hpp>

#include "cm_support.hpp"

namespace
{

namespace mcp_http = mcp::transport::http;
using JsonValue = mcp::jsonrpc::JsonValue;

/// Bound for anything that must happen.
constexpr auto kMustHappen = std::chrono::milliseconds {5000};
/// Last-resort bound for a handler that waits on the test; every case opens
/// its gates long before.
constexpr auto kHandlerBackstop = std::chrono::milliseconds {60000};
/// Last-resort deadline of one HTTP exchange.
constexpr auto kExchangeBackstop = std::chrono::milliseconds {30000};
constexpr std::size_t kIoWorkerCount = 4;
constexpr auto kIdleSessionTimeout = std::chrono::milliseconds {1000};
constexpr auto kIdleMargin = std::chrono::milliseconds {150};
constexpr std::uint16_t kHttpOk = 200;
constexpr std::uint16_t kHttpAccepted = 202;
constexpr std::uint16_t kHttpNoContent = 204;
constexpr std::uint16_t kHttpNotFound = 404;

constexpr std::string_view kLegacyVersion = mcp::sdk::kProtocolVersion20251125;
constexpr std::string_view kModernVersion = mcp::sdk::kProtocolVersion20260728;
constexpr std::string_view kAfterHoldMethod = "test/after-hold";
constexpr std::string_view kSessionNoteMethod = "test/session-note";
constexpr std::string_view kBroadcastMethod = "test/stateless-broadcast";
constexpr std::string_view kUnknownSessionId = "unknown-session-0123456789abcdef";

/// One-shot gate: open() releases every present and later wait.
class Gate
{
public:
  auto open() -> void
  {
    std::call_once(once_, [this]() -> void { promise_.set_value(); });
  }

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit) const -> bool { return future_.wait_for(limit) == std::future_status::ready; }

private:
  std::promise<void> promise_;
  std::shared_future<void> future_ {promise_.get_future().share()};
  std::once_flag once_;
};

/// What the servers built by the test factory report to the test. Shared by
/// every server of one runner; handlers hold it by shared_ptr.
struct Hooks
{
  Gate holdEntered;
  Gate holdRelease;
  std::atomic<bool> notifyAfterHold {false};
  /// Set once the "hold" tool's notification call returned without throwing.
  std::atomic<bool> afterHoldNotificationCalled {false};

  Gate askWaiting;
  Gate askReturned;
  std::atomic<bool> askReturnedError {false};
  std::mutex askServerMutex;
  std::weak_ptr<mcp::server::Server> askServer;

  std::atomic<bool> broadcastSent {false};

  std::atomic<int> factoryCalls {0};
  std::atomic<int> blockedFactoryCall {0};
  Gate factoryEntered;
  Gate factoryRelease;

  auto lockAskServer() -> std::shared_ptr<mcp::server::Server>
  {
    const std::scoped_lock lock(askServerMutex);
    return askServer.lock();
  }
};

/// Opens every gate a handler or the factory may wait on, so a case that
/// fails half way still lets the runner stop. Declare it after the runner.
class ReleaseOnExit
{
public:
  explicit ReleaseOnExit(std::shared_ptr<Hooks> hooks)
    : hooks_(std::move(hooks))
  {
  }

  ~ReleaseOnExit()
  {
    hooks_->holdRelease.open();
    hooks_->factoryRelease.open();
  }

  ReleaseOnExit(const ReleaseOnExit &) = delete;
  ReleaseOnExit(ReleaseOnExit &&) = delete;
  auto operator=(const ReleaseOnExit &) -> ReleaseOnExit & = delete;
  auto operator=(ReleaseOnExit &&) -> ReleaseOnExit & = delete;

private:
  std::shared_ptr<Hooks> hooks_;
};

auto makeClientOptions(const std::string &url) -> mcp_http::HttpClientOptions
{
  mcp_http::HttpClientOptions options;
  options.endpointUrl = url;
  options.requestTimeout = kExchangeBackstop;
  return options;
}

/// One HTTP exchange on its own thread and its own client, so the test can
/// wait for it with a bound. The destructor aborts it if it is still open.
class Exchange
{
public:
  Exchange(const std::string &url, mcp_http::ServerRequest request)
    : client_(makeClientOptions(url))
    , worker_(
        [this, request = std::move(request)]() -> void
        {
          try
          {
            promise_.set_value(client_.execute(request));
          }
          catch (...)
          {
            promise_.set_exception(std::current_exception());
          }
          done_.store(true);
        })
  {
  }

  ~Exchange()
  {
    while (!done_.load())
    {
      client_.cancelInFlight();
      std::this_thread::sleep_for(std::chrono::milliseconds {10});
    }
    worker_.join();
  }

  Exchange(const Exchange &) = delete;
  Exchange(Exchange &&) = delete;
  auto operator=(const Exchange &) -> Exchange & = delete;
  auto operator=(Exchange &&) -> Exchange & = delete;

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit) const -> bool { return future_.wait_for(limit) == std::future_status::ready; }

  /// The response; rethrows a failed exchange. Call once, after waitFor().
  [[nodiscard]] auto get() -> mcp_http::ServerResponse { return future_.get(); }

private:
  mcp_http::HttpClientRuntime client_;
  std::promise<mcp_http::ServerResponse> promise_;
  std::future<mcp_http::ServerResponse> future_ {promise_.get_future()};
  std::atomic<bool> done_ {false};
  std::thread worker_;
};

auto execute(const std::string &url, const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
{
  const mcp_http::HttpClientRuntime client(makeClientOptions(url));
  return client.execute(request);
}

auto endpointUrl(const mcp::server::StreamableHttpServerRunner &runner) -> std::string
{
  return "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
}

auto makeRunnerOptions(bool requireSessionId) -> mcp::server::StreamableHttpServerRunnerOptions
{
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = requireSessionId;
  options.transportOptions.http.workerThreadCount = kIoWorkerCount;
  return options;
}

// ---- Messages ---------------------------------------------------------------

auto makeInitializeJson(std::int64_t id) -> std::string
{
  return R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":"initialize","params":{"protocolVersion":")" + std::string(kLegacyVersion)
    + R"(","capabilities":{},"clientInfo":{"name":"gap-runner-test","version":"1.0.0"}}})";
}

auto makeInitializedJson() -> std::string
{
  return R"({"jsonrpc":"2.0","method":"notifications/initialized"})";
}

auto makePingJson(std::int64_t id) -> std::string
{
  return R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":"ping"})";
}

auto makeToolCallJson(std::int64_t id, std::string_view tool) -> std::string
{
  return R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":"tools/call","params":{"name":")" + std::string(tool) + R"(","arguments":{}}})";
}

auto makeModernRequestJson(std::int64_t id, std::string method, std::optional<std::string> toolName) -> std::string
{
  JsonValue meta = JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(kModernVersion);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = JsonValue::object();

  JsonValue params = JsonValue::object();
  params["_meta"] = std::move(meta);
  if (toolName.has_value())
  {
    params["name"] = *toolName;
    params["arguments"] = JsonValue::object();
  }

  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::move(method);
  request.params = std::move(params);
  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {request});
}

/// A legacy POST; with @p sessionId it also carries the negotiated revision.
auto makePost(std::string body, const std::optional<std::string> &sessionId = std::nullopt) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kPost;
  request.path = "/mcp";
  request.body = std::move(body);
  mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
  if (sessionId.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpSessionId, *sessionId);
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(kLegacyVersion));
  }
  return request;
}

/// A stateless (2026-07-28) POST with its routing headers.
auto makeModernPost(std::int64_t id, std::string method, std::optional<std::string> toolName = std::nullopt) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request = makePost(makeModernRequestJson(id, method, toolName));
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(kModernVersion));
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpMethod, method);
  if (toolName.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpName, *toolName);
  }
  return request;
}

auto makeGet(const std::optional<std::string> &sessionId) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kGet;
  request.path = "/mcp";
  mcp_http::setHeader(request.headers, mcp_http::kHeaderAccept, "text/event-stream");
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(kLegacyVersion));
  if (sessionId.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpSessionId, *sessionId);
  }
  return request;
}

auto makeDelete(const std::string &sessionId) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kDelete;
  request.path = "/mcp";
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpSessionId, sessionId);
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(kLegacyVersion));
  return request;
}

auto describe(const mcp_http::ServerResponse &response) -> std::string
{
  return "HTTP " + std::to_string(response.statusCode) + " " + response.body;
}

auto sessionIdOf(const mcp_http::ServerResponse &response) -> std::optional<std::string>
{
  return mcp_http::getHeader(response.headers, mcp_http::kHeaderMcpSessionId);
}

auto parseBody(const mcp_http::ServerResponse &response) -> std::optional<mcp::jsonrpc::Message>
{
  try
  {
    return mcp::jsonrpc::parseMessage(response.body);
  }
  catch (const std::exception &)
  {
    return std::nullopt;
  }
}

/// HTTP 200 carrying a JSON-RPC success for request @p id.
auto isSuccessFor(const mcp_http::ServerResponse &response, std::int64_t id) -> bool
{
  const std::optional<mcp::jsonrpc::Message> message = parseBody(response);
  return response.statusCode == kHttpOk && message.has_value() && std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*message)
    && std::get<mcp::jsonrpc::SuccessResponse>(*message).id == mcp::jsonrpc::RequestId {id};
}

/// HTTP 200 carrying a JSON-RPC answer (success or error) for request @p id.
auto isAnswerFor(const mcp_http::ServerResponse &response, std::int64_t id) -> bool
{
  const std::optional<mcp::jsonrpc::Message> message = parseBody(response);
  if (response.statusCode != kHttpOk || !message.has_value())
  {
    return false;
  }
  if (std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*message))
  {
    return std::get<mcp::jsonrpc::SuccessResponse>(*message).id == mcp::jsonrpc::RequestId {id};
  }
  if (std::holds_alternative<mcp::jsonrpc::ErrorResponse>(*message))
  {
    const std::optional<mcp::jsonrpc::RequestId> &errorId = std::get<mcp::jsonrpc::ErrorResponse>(*message).id;
    return errorId.has_value() && *errorId == mcp::jsonrpc::RequestId {id};
  }
  return false;
}

auto isErrorResponse(const mcp_http::ServerResponse &response) -> bool
{
  const std::optional<mcp::jsonrpc::Message> message = parseBody(response);
  return message.has_value() && std::holds_alternative<mcp::jsonrpc::ErrorResponse>(*message);
}

/// True when an SSE body carries a notification with @p method.
auto sseCarriesNotification(const std::string &body, std::string_view method) -> bool
{
  for (const mcp::http::sse::Event &event : mcp::http::sse::parseEvents(body))
  {
    if (event.data.empty())
    {
      continue;
    }
    try
    {
      const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(event.data);
      if (std::holds_alternative<mcp::jsonrpc::Notification>(message) && std::get<mcp::jsonrpc::Notification>(message).method == method)
      {
        return true;
      }
    }
    catch (const std::exception &)
    {
      continue;
    }
  }
  return false;
}

/// Runs initialize and notifications/initialized; returns the session id.
auto initializeSession(const std::string &url) -> std::string
{
  const mcp_http::ServerResponse initializeResponse = execute(url, makePost(makeInitializeJson(1)));
  REQUIRE(initializeResponse.statusCode == kHttpOk);
  const std::optional<std::string> sessionId = sessionIdOf(initializeResponse);
  REQUIRE(sessionId.has_value());

  const mcp_http::ServerResponse initializedResponse = execute(url, makePost(makeInitializedJson(), *sessionId));
  REQUIRE(initializedResponse.statusCode == kHttpAccepted);
  return *sessionId;
}

// ---- Servers ------------------------------------------------------------------

auto makeToolDefinition(std::string name) -> mcp::server::ToolDefinition
{
  mcp::server::ToolDefinition definition;
  definition.name = std::move(name);
  definition.description = "gap regression tool";
  definition.inputSchema = JsonValue::object();
  definition.inputSchema["type"] = "object";
  definition.inputSchema["properties"] = JsonValue::object();
  return definition;
}

auto makeNotification(std::string_view method) -> mcp::jsonrpc::Notification
{
  mcp::jsonrpc::Notification notification;
  notification.method = std::string(method);
  notification.params = JsonValue::object();
  return notification;
}

/// Tools:
/// - hold: blocks inline (on the HTTP I/O thread) until holdRelease opens;
///   with notifyAfterHold it then sends a notification to its session.
/// - ask: sends a server-to-client request without a timeout and waits for
///   the reply inline, like examples/bidirectional_sampling_elicitation.
/// - notify: sends a notification to the calling session.
/// - broadcast: sends a notification outside any request (empty context).
auto makeServer(const std::shared_ptr<Hooks> &hooks) -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));
  const std::weak_ptr<mcp::server::Server> self = server;

  server->registerTool(makeToolDefinition("hold"),
                       [hooks, self](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         hooks->holdEntered.open();
                         static_cast<void>(hooks->holdRelease.waitFor(kHandlerBackstop));
                         if (hooks->notifyAfterHold.load())
                         {
                           if (const std::shared_ptr<mcp::server::Server> owner = self.lock())
                           {
                             owner->sendNotification(context.requestContext, makeNotification(kAfterHoldMethod));
                             hooks->afterHoldNotificationCalled.store(true);
                           }
                         }
                         return mcp::server::CallToolResult::text("held");
                       });

  server->registerTool(makeToolDefinition("ask"),
                       [hooks, self](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         const std::shared_ptr<mcp::server::Server> owner = self.lock();
                         if (!owner)
                         {
                           return mcp::server::CallToolResult::errorText("server gone");
                         }
                         {
                           const std::scoped_lock lock(hooks->askServerMutex);
                           hooks->askServer = owner;
                         }

                         mcp::jsonrpc::Request question;
                         question.id = std::string("server-question-1");
                         question.method = "test/clientQuestion";
                         question.params = JsonValue::object();
                         std::future<mcp::jsonrpc::Response> reply = owner->sendRequest(context.requestContext, std::move(question));
                         hooks->askWaiting.open();
                         const mcp::jsonrpc::Response answer = reply.get();
                         hooks->askReturnedError.store(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(answer));
                         hooks->askReturned.open();
                         return mcp::server::CallToolResult::text("asked");
                       });

  server->registerTool(makeToolDefinition("notify"),
                       [self](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         if (const std::shared_ptr<mcp::server::Server> owner = self.lock())
                         {
                           owner->sendNotification(context.requestContext, makeNotification(kSessionNoteMethod));
                         }
                         return mcp::server::CallToolResult::text("notified");
                       });

  server->registerTool(makeToolDefinition("broadcast"),
                       [hooks, self](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         if (const std::shared_ptr<mcp::server::Server> owner = self.lock())
                         {
                           owner->sendNotification(mcp::jsonrpc::RequestContext {}, makeNotification(kBroadcastMethod));
                           hooks->broadcastSent.store(true);
                         }
                         return mcp::server::CallToolResult::text("broadcast");
                       });

  return server;
}

/// The factory counts its calls; call number `blockedFactoryCall` waits for
/// factoryRelease. Call 1 is the server start() validates (the runner's
/// spare), which serves the first session or the stateless requests.
auto makeFactory(const std::shared_ptr<Hooks> &hooks) -> mcp::server::ServerFactory
{
  return [hooks]() -> std::shared_ptr<mcp::server::Server>
  {
    const int call = ++hooks->factoryCalls;
    if (call == hooks->blockedFactoryCall.load())
    {
      hooks->factoryEntered.open();
      static_cast<void>(hooks->factoryRelease.waitFor(kHandlerBackstop));
    }
    return makeServer(hooks);
  };
}

// ---- Shared runs ------------------------------------------------------------------

struct DeleteDuringPostRun
{
  std::uint16_t deleteStatus = 0;
  bool postCompleted = false;
  bool postAnswered = false;
  std::uint16_t nextRequestStatus = 0;
  std::size_t streamCount = 0;
  std::size_t pendingSessionCount = 0;
  bool lateNotificationCalled = false;
};

/// A tools/call of the session is held in its handler; the session is
/// deleted; the handler is released and sends a notification to its session
/// before it returns. Then the next request with the id is sent.
auto runDeleteDuringInFlightPost() -> DeleteDuringPostRun
{
  const auto hooks = std::make_shared<Hooks>();
  hooks->notifyAfterHold.store(true);
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), makeRunnerOptions(true));
  runner.start();
  const ReleaseOnExit release(hooks);
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);

  DeleteDuringPostRun run;
  Exchange held(url, makePost(makeToolCallJson(2, "hold"), sessionId));
  REQUIRE(hooks->holdEntered.waitFor(kMustHappen));

  Exchange deletion(url, makeDelete(sessionId));
  REQUIRE(deletion.waitFor(kMustHappen));
  run.deleteStatus = deletion.get().statusCode;

  hooks->holdRelease.open();
  run.postCompleted = held.waitFor(kMustHappen);
  if (run.postCompleted)
  {
    run.postAnswered = isAnswerFor(held.get(), 2);
  }
  run.lateNotificationCalled = hooks->afterHoldNotificationCalled.load();

  run.nextRequestStatus = execute(url, makePost(makePingJson(3), sessionId)).statusCode;
  run.streamCount = runner.streamCount();
  run.pendingSessionCount = runner.pendingSessionCount();
  runner.stop();
  return run;
}

struct BlockedFactoryRun
{
  bool answeredInTime = false;
  std::uint16_t status = 0;
};

/// The first stateless request makes the runner build its shared stateless
/// server with the user's factory, which blocks. The spare server from
/// start() was taken by the session initialized first, so this is a real
/// factory call. While it blocks, the request @p makeProbe builds is sent.
auto probeWhileStatelessFactoryBlocked(const std::function<mcp_http::ServerRequest(const std::string &sessionId)> &makeProbe) -> BlockedFactoryRun
{
  const auto hooks = std::make_shared<Hooks>();
  hooks->blockedFactoryCall.store(2);
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), makeRunnerOptions(true));
  runner.start();
  const ReleaseOnExit release(hooks);
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);
  REQUIRE(hooks->factoryCalls.load() == 1);

  Exchange bootstrap(url, makeModernPost(10, "ping"));
  REQUIRE(hooks->factoryEntered.waitFor(kMustHappen));

  BlockedFactoryRun run;
  Exchange probe(url, makeProbe(sessionId));
  run.answeredInTime = probe.waitFor(kMustHappen);

  hooks->factoryRelease.open();
  REQUIRE(probe.waitFor(kMustHappen));
  run.status = probe.get().statusCode;
  REQUIRE(bootstrap.waitFor(kMustHappen));
  runner.stop();
  return run;
}

}  // namespace

// ---- G-02 -----------------------------------------------------------------------

TEST_CASE("http runner: stop() returns while a handler awaits a client reply without a timeout, and that reply future holds an error", "[concurrency][gap][GAP-P-501]")
{
  const auto hooks = std::make_shared<Hooks>();
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), makeRunnerOptions(true));
  runner.start();
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);

  // The handler runs inline on an HTTP I/O thread and waits there for the
  // client's reply to its request; the client never replies.
  Exchange asking(url, makePost(makeToolCallJson(2, "ask"), sessionId));
  REQUIRE(hooks->askWaiting.waitFor(kMustHappen));

  const auto stopped = std::make_shared<std::promise<void>>();
  std::future<void> stoppedFuture = stopped->get_future();
  std::thread stopper(
    [&runner, stopped]() -> void
    {
      runner.stop();
      stopped->set_value();
    });

  const bool stopReturnedInTime = stoppedFuture.wait_for(kMustHappen) == std::future_status::ready;
  if (!stopReturnedInTime)
  {
    // stop() is joining the I/O thread the handler blocks. Abort the
    // server's outbound requests by hand (what stop() does only after the
    // join) so stop() can finish and the case fails normally.
    if (const std::shared_ptr<mcp::server::Server> server = hooks->lockAskServer())
    {
      server->stop();
    }
    if (stoppedFuture.wait_for(kMustHappen) != std::future_status::ready)
    {
      stopper.detach();
      cm_support::failAndAbandon("runner.stop() still blocked after the server's outbound requests were aborted by hand");
    }
  }
  stopper.join();

  CHECK(stopReturnedInTime);
  REQUIRE(hooks->askReturned.waitFor(kMustHappen));
  CHECK(hooks->askReturnedError.load());
}

// ---- G-06 -----------------------------------------------------------------------

TEST_CASE("http runner: a request that runs longer than idleSessionTimeout keeps its session answering", "[concurrency][gap][GAP-P-502]")
{
  const auto hooks = std::make_shared<Hooks>();
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(true);
  options.idleSessionTimeout = kIdleSessionTimeout;
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), std::move(options));
  runner.start();
  const ReleaseOnExit release(hooks);
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);

  Exchange held(url, makePost(makeToolCallJson(2, "hold"), sessionId));
  REQUIRE(hooks->holdEntered.waitFor(kMustHappen));

  // The session's last activity is not later than the moment its request
  // entered the handler, so once idleSessionTimeout has passed since then,
  // every eviction check sees the session as idle (the condition is defined
  // in time; the in-flight request is held by the gate, not by the wait).
  std::this_thread::sleep_until(std::chrono::steady_clock::now() + kIdleSessionTimeout + kIdleMargin);

  const mcp_http::ServerResponse duringRequest = execute(url, makePost(makePingJson(3), sessionId));
  INFO("ping while the request is held: " << describe(duringRequest));
  CHECK(isSuccessFor(duringRequest, 3));

  hooks->holdRelease.open();
  REQUIRE(held.waitFor(kMustHappen));
  CHECK(isSuccessFor(held.get(), 2));

  const mcp_http::ServerResponse afterRequest = execute(url, makePost(makePingJson(4), sessionId));
  INFO("ping after the request completed: " << describe(afterRequest));
  CHECK(isSuccessFor(afterRequest, 4));
  runner.stop();
}

TEST_CASE("http runner: a session with a request in flight is not evicted to make room for a new session", "[concurrency][gap][GAP-P-503]")
{
  const auto hooks = std::make_shared<Hooks>();
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(true);
  options.maxSessionCount = 1;
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), std::move(options));
  runner.start();
  const ReleaseOnExit release(hooks);
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);

  Exchange held(url, makePost(makeToolCallJson(2, "hold"), sessionId));
  REQUIRE(hooks->holdEntered.waitFor(kMustHappen));

  // A second client asks for a session while the only slot's session is
  // still serving a request. Whatever the answer (or none yet: a runner may
  // also make it wait), it must not end the busy session.
  Exchange newcomer(url, makePost(makeInitializeJson(1)));
  static_cast<void>(newcomer.waitFor(kMustHappen));

  const mcp_http::ServerResponse duringRequest = execute(url, makePost(makePingJson(3), sessionId));
  INFO("ping while the request is held: " << describe(duringRequest));
  CHECK(isSuccessFor(duringRequest, 3));

  hooks->holdRelease.open();
  REQUIRE(held.waitFor(kMustHappen));
  CHECK(isSuccessFor(held.get(), 2));
  static_cast<void>(newcomer.waitFor(kMustHappen));
  runner.stop();
}

TEST_CASE("http runner: a POST in flight across a DELETE of its session completes, and the next request with that id gets 404", "[concurrency][gap][GAP-P-504]")
{
  const DeleteDuringPostRun run = runDeleteDuringInFlightPost();
  REQUIRE(run.deleteStatus == kHttpNoContent);
  CHECK(run.postCompleted);
  CHECK(run.postAnswered);
  CHECK(run.nextRequestStatus == kHttpNotFound);
}

TEST_CASE("http runner: a session deleted while its POST was in flight leaves no stream or queued message behind", "[concurrency][gap][GAP-N-501]")
{
  const DeleteDuringPostRun run = runDeleteDuringInFlightPost();
  REQUIRE(run.deleteStatus == kHttpNoContent);
  REQUIRE(run.postCompleted);
  // Without this the two counts below would hold trivially: the handler did send to its deleted session.
  REQUIRE(run.lateNotificationCalled);
  CHECK(run.streamCount == 0);
  CHECK(run.pendingSessionCount == 0);
}

TEST_CASE("http runner: a DELETE during an in-flight POST completes the POST, leaves no stream or queue state, and 404s the next request", "[concurrency][gap][GAP-P-514]")
{
  const auto hooks = std::make_shared<Hooks>();
  hooks->notifyAfterHold.store(true);
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), makeRunnerOptions(true));
  runner.start();
  const ReleaseOnExit release(hooks);
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);

  // CM-12 (row GAP-06): the POST is in flight — its handler holds the
  // session — and the session is deleted while the handler runs.
  Exchange held(url, makePost(makeToolCallJson(2, "hold"), sessionId));
  REQUIRE(hooks->holdEntered.waitFor(kMustHappen));

  Exchange deletion(url, makeDelete(sessionId));
  REQUIRE(deletion.waitFor(kMustHappen));
  REQUIRE(deletion.get().statusCode == kHttpNoContent);

  hooks->holdRelease.open();
  REQUIRE(held.waitFor(kMustHappen));
  // The POST completed with its answer: the registry transition does not
  // abort an exchange in flight.
  CHECK(isAnswerFor(held.get(), 2));
  CHECK(hooks->afterHoldNotificationCalled.load());

  // No stream or queue state exists for the id afterwards, in either layer:
  // the late notification of the closing session was dropped, not queued.
  CHECK(runner.streamCount() == 0);
  CHECK(runner.pendingSessionCount() == 0);

  // The next request with the id gets 404, and a fresh session still
  // initializes: the deleted session left the registry completely.
  CHECK(execute(url, makePost(makePingJson(3), sessionId)).statusCode == kHttpNotFound);
  const std::string freshSessionId = initializeSession(url);
  CHECK(isSuccessFor(execute(url, makePost(makePingJson(4), freshSessionId)), 4));

  runner.stop();
}

// ---- G-07 -----------------------------------------------------------------------

TEST_CASE("http runner: two overlapping initialize requests with maxSessionCount 1 leave exactly one session and refuse the other", "[concurrency][gap][GAP-P-505]")
{
  const auto hooks = std::make_shared<Hooks>();
  hooks->blockedFactoryCall.store(2);
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(true);
  options.maxSessionCount = 1;
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), std::move(options));
  runner.start();
  const ReleaseOnExit release(hooks);
  const std::string url = endpointUrl(runner);

  // A stateless request takes the spare server, so the next session needs a
  // factory call: call 2 holds the first initialize after it was admitted.
  static_cast<void>(execute(url, makeModernPost(10, "ping")));
  REQUIRE(hooks->factoryCalls.load() == 1);

  Exchange first(url, makePost(makeInitializeJson(1)));
  REQUIRE(hooks->factoryEntered.waitFor(kMustHappen));

  Exchange second(url, makePost(makeInitializeJson(1)));
  REQUIRE(second.waitFor(kMustHappen));
  const mcp_http::ServerResponse secondResponse = second.get();

  hooks->factoryRelease.open();
  REQUIRE(first.waitFor(kMustHappen));
  const mcp_http::ServerResponse firstResponse = first.get();

  const std::optional<std::string> firstId = sessionIdOf(firstResponse);
  const std::optional<std::string> secondId = sessionIdOf(secondResponse);
  REQUIRE(firstId.has_value() != secondId.has_value());

  const std::string sessionId = firstId.has_value() ? *firstId : *secondId;
  const mcp_http::ServerResponse &refused = firstId.has_value() ? secondResponse : firstResponse;
  CHECK(isErrorResponse(refused));

  REQUIRE(execute(url, makePost(makeInitializedJson(), sessionId)).statusCode == kHttpAccepted);
  CHECK(isSuccessFor(execute(url, makePost(makePingJson(3), sessionId)), 3));
  runner.stop();
}

TEST_CASE("http runner: maxSessionCount 1 with two concurrent initialize requests leaves exactly one session and no orphan in either layer", "[concurrency][gap][GAP-P-515]")
{
  const auto hooks = std::make_shared<Hooks>();
  hooks->blockedFactoryCall.store(2);
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(true);
  options.maxSessionCount = 1;
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), std::move(options));
  runner.start();
  const ReleaseOnExit release(hooks);
  const std::string url = endpointUrl(runner);

  // The stateless request takes the server start() validated, so the next
  // session needs factory call 2 — which blocks and holds its Creating slot
  // while the second initialize arrives (CM-12, row GAP-07).
  static_cast<void>(execute(url, makeModernPost(10, "ping")));
  REQUIRE(hooks->factoryCalls.load() == 1);

  Exchange first(url, makePost(makeInitializeJson(1)));
  REQUIRE(hooks->factoryEntered.waitFor(kMustHappen));

  // The second initialize is refused: the reserved Creating slot counts
  // against maxSessionCount and is never evicted.
  Exchange second(url, makePost(makeInitializeJson(1)));
  REQUIRE(second.waitFor(kMustHappen));
  const mcp_http::ServerResponse secondResponse = second.get();

  hooks->factoryRelease.open();
  REQUIRE(first.waitFor(kMustHappen));
  const mcp_http::ServerResponse firstResponse = first.get();

  // Exactly one session: the creator won the id, the refused one carries an
  // error and no id.
  const std::optional<std::string> firstId = sessionIdOf(firstResponse);
  REQUIRE(firstId.has_value());
  CHECK_FALSE(sessionIdOf(secondResponse).has_value());
  CHECK(isErrorResponse(secondResponse));

  // No orphan in the registry layer: the refused request built no server of
  // its own (the factory ran exactly twice: the start() spare and the winner).
  CHECK(hooks->factoryCalls.load() == 2);

  // No orphan in the transport layer: the refused session left no record,
  // and the winner serves normally.
  CHECK(runner.pendingSessionCount() == 0);
  CHECK(runner.streamCount() == 0);
  REQUIRE(execute(url, makePost(makeInitializedJson(), *firstId)).statusCode == kHttpAccepted);
  CHECK(isSuccessFor(execute(url, makePost(makePingJson(3), *firstId)), 3));

  runner.stop();
}

// ---- G-08 -----------------------------------------------------------------------

TEST_CASE("http runner: after stop() and start() a session id of the first run gets HTTP 404", "[concurrency][gap][GAP-P-506]")
{
  const auto hooks = std::make_shared<Hooks>();
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), makeRunnerOptions(true));
  runner.start();
  const std::string firstRunUrl = endpointUrl(runner);
  const std::string sessionId = initializeSession(firstRunUrl);
  REQUIRE(isSuccessFor(execute(firstRunUrl, makePost(makePingJson(2), sessionId)), 2));

  runner.stop();
  runner.start();
  const std::string secondRunUrl = endpointUrl(runner);

  const mcp_http::ServerResponse response = execute(secondRunUrl, makePost(makePingJson(3), sessionId));
  INFO("request with the first run's session id: " << describe(response));
  CHECK(response.statusCode == kHttpNotFound);
  runner.stop();
}

TEST_CASE("http runner: stop() leaves no stream record or queued message of its sessions in the transport", "[concurrency][gap][GAP-N-502]")
{
  const auto hooks = std::make_shared<Hooks>();
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), makeRunnerOptions(true));
  runner.start();
  const std::string url = endpointUrl(runner);

  // Session one keeps a GET stream record (kept for Last-Event-ID resumption);
  // session two has a server notification queued with no stream to carry it.
  const std::string listening = initializeSession(url);
  REQUIRE(execute(url, makeGet(listening)).statusCode == kHttpOk);
  const std::string queued = initializeSession(url);
  REQUIRE(isSuccessFor(execute(url, makePost(makeToolCallJson(2, "notify"), queued)), 2));
  REQUIRE(runner.streamCount() >= 1);
  REQUIRE(runner.pendingSessionCount() >= 1);

  runner.stop();

  CHECK(runner.streamCount() == 0);
  CHECK(runner.pendingSessionCount() == 0);
}

// ---- G-14 -----------------------------------------------------------------------

TEST_CASE("http runner: a runner move-constructed from a started runner answers requests", "[concurrency][gap][GAP-P-507]")
{
  const auto hooks = std::make_shared<Hooks>();
  auto original = std::make_unique<mcp::server::StreamableHttpServerRunner>(makeFactory(hooks), makeRunnerOptions(true));
  original->start();
  const std::string url = endpointUrl(*original);

  mcp::server::StreamableHttpServerRunner moved(std::move(*original));
  REQUIRE(moved.isRunning());

  const mcp_http::ServerResponse response = execute(url, makePost(makeInitializeJson(1)));
  CHECK(response.statusCode == kHttpOk);
  CHECK(sessionIdOf(response).has_value());

  moved.stop();
  original.reset();
}

TEST_CASE("http runner: destroying a moved-from runner leaves the moved-to runner running until its own stop()", "[concurrency][gap][GAP-P-508]")
{
  const auto hooks = std::make_shared<Hooks>();
  auto original = std::make_unique<mcp::server::StreamableHttpServerRunner>(makeFactory(hooks), makeRunnerOptions(true));
  original->start();

  mcp::server::StreamableHttpServerRunner moved(std::move(*original));
  original.reset();

  CHECK(moved.isRunning());
  moved.stop();
  CHECK_FALSE(moved.isRunning());
}

// ---- G-24 -----------------------------------------------------------------------

TEST_CASE("http runner: a request of an existing session is answered while the user's server factory is blocked", "[concurrency][gap][GAP-P-509]")
{
  const BlockedFactoryRun run = probeWhileStatelessFactoryBlocked([](const std::string &sessionId) -> mcp_http::ServerRequest { return makePost(makePingJson(3), sessionId); });
  CHECK(run.answeredInTime);
  CHECK(run.status == kHttpOk);
}

TEST_CASE("http runner: a DELETE is answered while the user's server factory is blocked", "[concurrency][gap][GAP-P-510]")
{
  const BlockedFactoryRun run = probeWhileStatelessFactoryBlocked([](const std::string &sessionId) -> mcp_http::ServerRequest { return makeDelete(sessionId); });
  CHECK(run.answeredInTime);
  CHECK(run.status == kHttpNoContent);
}

TEST_CASE("http runner: a request with an unknown session id gets 404 while the user's server factory is blocked", "[concurrency][gap][GAP-P-511]")
{
  const BlockedFactoryRun run =
    probeWhileStatelessFactoryBlocked([](const std::string &) -> mcp_http::ServerRequest { return makePost(makePingJson(3), std::string(kUnknownSessionId)); });
  CHECK(run.answeredInTime);
  CHECK(run.status == kHttpNotFound);
}

// ---- G-25 -----------------------------------------------------------------------

TEST_CASE("http runner: a message the stateless server sends outside any request does not reach a session-less legacy GET", "[concurrency][gap][GAP-N-503]")
{
  const auto hooks = std::make_shared<Hooks>();
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), makeRunnerOptions(false));
  runner.start();
  const std::string url = endpointUrl(runner);

  // A stateless peer calls a tool of the shared stateless server, which sends
  // a notification with no request context (no stream, no session).
  const mcp_http::ServerResponse call = execute(url, makeModernPost(1, "tools/call", std::string("broadcast")));
  REQUIRE(call.statusCode == kHttpOk);
  REQUIRE(hooks->broadcastSent.load());

  // An unrelated legacy peer without a session opens its GET stream.
  const mcp_http::ServerResponse listen = execute(url, makeGet(std::nullopt));
  REQUIRE(listen.statusCode == kHttpOk);
  CHECK_FALSE(sseCarriesNotification(listen.body, kBroadcastMethod));
  runner.stop();
}

// ---- G-02, follow-up: task workers, servers published during stop() ----------

namespace
{

/// What the servers of the follow-up G-02 cases report to the test. Shared by
/// every server of one runner; handlers hold it by shared_ptr.
struct StopHooks
{
  /// The task store of every server the factory builds.
  std::shared_ptr<mcp::util::InMemoryTaskStore> taskStore = std::make_shared<mcp::util::InMemoryTaskStore>();

  Gate workerWaiting;
  Gate workerReturned;
  std::atomic<bool> workerReplyError {false};

  Gate sessionAskWaiting;
  Gate sessionAskReturned;
  Gate statelessAskReturned;
  std::atomic<bool> statelessAskError {false};

  /// The bearer token kHoldToken waits in the verifier until verifierRelease opens.
  Gate verifierEntered;
  Gate verifierRelease;

  std::mutex serversMutex;
  std::vector<std::weak_ptr<mcp::server::Server>> servers;

  /// Stops every server the factory built, which ends their outbound
  /// requests: lets a case whose runner.stop() blocked finish and fail.
  auto stopEveryServer() -> void
  {
    std::vector<std::shared_ptr<mcp::server::Server>> alive;
    {
      const std::scoped_lock lock(serversMutex);
      for (const std::weak_ptr<mcp::server::Server> &server : servers)
      {
        if (std::shared_ptr<mcp::server::Server> locked = server.lock())
        {
          alive.push_back(std::move(locked));
        }
      }
    }
    for (const std::shared_ptr<mcp::server::Server> &server : alive)
    {
      server->stop();
    }
  }
};

constexpr std::string_view kGoodToken = "good-token";
constexpr std::string_view kHoldToken = "hold-token";

/// Accepts every token; kHoldToken first waits for verifierRelease. Without
/// a verification executor the runner calls it inline on the HTTP I/O thread
/// of the request, before the request reaches the runner's servers.
class HoldingVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  explicit HoldingVerifier(std::shared_ptr<StopHooks> hooks)
    : hooks_(std::move(hooks))
  {
  }

  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest &request) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    if (request.bearerToken == kHoldToken)
    {
      hooks_->verifierEntered.open();
      static_cast<void>(hooks_->verifierRelease.waitFor(kHandlerBackstop));
    }

    mcp::auth::OAuthTokenVerificationResult result;
    result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
    result.audienceBound = true;
    result.authorizationContext.taskIsolationKey = "principal-a";
    return result;
  }

private:
  std::shared_ptr<StopHooks> hooks_;
};

/// Opens the verifier gate, so a case that fails half way still lets the
/// runner stop. Declare it after the runner.
class ReleaseVerifierOnExit
{
public:
  explicit ReleaseVerifierOnExit(std::shared_ptr<StopHooks> hooks)
    : hooks_(std::move(hooks))
  {
  }

  ~ReleaseVerifierOnExit() { hooks_->verifierRelease.open(); }

  ReleaseVerifierOnExit(const ReleaseVerifierOnExit &) = delete;
  ReleaseVerifierOnExit(ReleaseVerifierOnExit &&) = delete;
  auto operator=(const ReleaseVerifierOnExit &) -> ReleaseVerifierOnExit & = delete;
  auto operator=(ReleaseVerifierOnExit &&) -> ReleaseVerifierOnExit & = delete;

private:
  std::shared_ptr<StopHooks> hooks_;
};

/// Sends a @p method request without a timeout, opens @p waiting and waits
/// for the reply. True when the reply is an error.
auto askClientAndWait(const std::weak_ptr<mcp::server::Server> &self, const mcp::jsonrpc::RequestContext &context, std::string method, std::string questionId, Gate &waiting)
  -> bool
{
  const std::shared_ptr<mcp::server::Server> owner = self.lock();
  if (!owner)
  {
    waiting.open();
    return true;
  }

  mcp::jsonrpc::Request question;
  question.id = std::move(questionId);
  question.method = std::move(method);
  question.params = JsonValue::object();
  std::future<mcp::jsonrpc::Response> reply = owner->sendRequest(context, std::move(question));
  waiting.open();
  return std::holds_alternative<mcp::jsonrpc::ErrorResponse>(reply.get());
}

/// Tools:
/// - task-ask (task required): its task worker asks the client and waits for
///   the reply.
/// - session-ask: asks the client of its session and waits for the reply
///   inline (on the HTTP I/O thread).
/// - stateless-ask: pings a peer through a context without a revision and
///   waits for the reply inline. Server::sendRequest refuses a 2026-07-28
///   context, and a server session that never ran initialize may send only
///   ping; the shared stateless server may still reach a session-less legacy
///   peer this way.
auto makeStopServer(const std::shared_ptr<StopHooks> &hooks) -> std::shared_ptr<mcp::server::Server>
{
  mcp::lifecycle::session::TasksCapability tasks;
  tasks.toolsCall = true;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, tasks, std::nullopt);
  configuration.taskStore = hooks->taskStore;
  auto server = mcp::server::Server::create(std::move(configuration));
  {
    const std::scoped_lock lock(hooks->serversMutex);
    hooks->servers.push_back(server);
  }
  const std::weak_ptr<mcp::server::Server> self = server;

  mcp::server::ToolDefinition taskAsk = makeToolDefinition("task-ask");
  taskAsk.execution = JsonValue::object();
  (*taskAsk.execution)["taskSupport"] = "required";
  server->registerTool(std::move(taskAsk),
                       [hooks, self](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         hooks->workerReplyError.store(askClientAndWait(self, context.requestContext, "test/clientQuestion", "task-question", hooks->workerWaiting));
                         hooks->workerReturned.open();
                         return mcp::server::CallToolResult::text("asked");
                       });

  server->registerTool(makeToolDefinition("session-ask"),
                       [hooks, self](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         static_cast<void>(askClientAndWait(self, context.requestContext, "test/clientQuestion", "session-question", hooks->sessionAskWaiting));
                         hooks->sessionAskReturned.open();
                         return mcp::server::CallToolResult::text("asked");
                       });

  server->registerTool(makeToolDefinition("stateless-ask"),
                       [hooks, self](const mcp::server::ToolCallContext & /*context*/) -> mcp::server::CallToolResult
                       {
                         Gate waiting;
                         hooks->statelessAskError.store(askClientAndWait(self, mcp::jsonrpc::RequestContext {}, "ping", "stateless-question", waiting));
                         hooks->statelessAskReturned.open();
                         return mcp::server::CallToolResult::text("asked");
                       });

  return server;
}

auto makeStopFactory(const std::shared_ptr<StopHooks> &hooks) -> mcp::server::ServerFactory
{
  return [hooks]() -> std::shared_ptr<mcp::server::Server> { return makeStopServer(hooks); };
}

auto makeTaskToolCallJson(std::int64_t id, std::string_view tool) -> std::string
{
  return R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":"tools/call","params":{"name":")" + std::string(tool) + R"(","arguments":{},"task":{"ttl":60000}}})";
}

/// The task id of a CreateTaskResult answer (legacy encoding).
auto taskIdOf(const mcp_http::ServerResponse &response) -> std::optional<std::string>
{
  const std::optional<mcp::jsonrpc::Message> message = parseBody(response);
  if (!message.has_value() || !std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*message))
  {
    return std::nullopt;
  }
  const JsonValue &result = std::get<mcp::jsonrpc::SuccessResponse>(*message).result;
  if (!result.contains("task") || !result["task"].contains("taskId"))
  {
    return std::nullopt;
  }
  return result["task"]["taskId"].as<std::string>();
}

auto withBearer(mcp_http::ServerRequest request, std::string_view token) -> mcp_http::ServerRequest
{
  mcp_http::setHeader(request.headers, mcp_http::kHeaderAuthorization, "Bearer " + std::string(token));
  return request;
}

/// Session runner whose requests need a bearer token (HoldingVerifier).
auto makeAuthorizedRunnerOptions(const std::shared_ptr<StopHooks> &hooks) -> mcp::server::StreamableHttpServerRunnerOptions
{
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(true);
  mcp::auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = std::make_shared<HoldingVerifier>(hooks);
  authorization.protectedResourceMetadata.resource = "https://mcp.example.com/mcp";
  authorization.protectedResourceMetadata.authorizationServers = {"https://auth.example.com"};
  options.transportOptions.http.authorization = std::move(authorization);
  return options;
}

/// initializeSession() with kGoodToken.
auto initializeAuthorizedSession(const std::string &url) -> std::string
{
  const mcp_http::ServerResponse initializeResponse = execute(url, withBearer(makePost(makeInitializeJson(1)), kGoodToken));
  REQUIRE(initializeResponse.statusCode == kHttpOk);
  const std::optional<std::string> sessionId = sessionIdOf(initializeResponse);
  REQUIRE(sessionId.has_value());

  const mcp_http::ServerResponse initializedResponse = execute(url, withBearer(makePost(makeInitializedJson(), *sessionId), kGoodToken));
  REQUIRE(initializedResponse.statusCode == kHttpAccepted);
  return *sessionId;
}

}  // namespace

TEST_CASE("http runner: stop() cancels the task of a task worker that awaits a client reply without a timeout", "[concurrency][gap][GAP-P-512]")
{
  const auto hooks = std::make_shared<StopHooks>();
  mcp::server::StreamableHttpServerRunner runner(makeStopFactory(hooks), makeRunnerOptions(true));
  runner.start();
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);

  // The task's worker asks the client and waits; the client never replies.
  const mcp_http::ServerResponse created = execute(url, makePost(makeTaskToolCallJson(2, "task-ask"), sessionId));
  INFO("task-augmented tools/call: " << describe(created));
  const std::optional<std::string> taskId = taskIdOf(created);
  REQUIRE(taskId.has_value());
  REQUIRE(hooks->workerWaiting.waitFor(kMustHappen));

  if (!cm_support::completesWithin(kMustHappen, [&runner]() -> void { runner.stop(); }))
  {
    cm_support::failAndAbandon("runner.stop() did not return while a task worker awaited a client reply");
  }

  // A worker released by its aborted request finds its task already
  // terminal: stopping the runner cancelled it.
  REQUIRE(hooks->workerReturned.waitFor(kMustHappen));
  CHECK(hooks->workerReplyError.load());
  const mcp::util::TaskRecordResult record = hooks->taskStore->getTask(*taskId, std::nullopt);
  REQUIRE(record.error == mcp::util::TaskStoreError::kNone);
  CHECK(mcp::util::toString(record.task.status) == mcp::util::toString(mcp::util::TaskStatus::kCancelled));
}

TEST_CASE("http runner: stop() also ends the outbound requests of a server published after it took its snapshot", "[concurrency][gap][GAP-P-513]")
{
  const auto hooks = std::make_shared<StopHooks>();
  mcp::server::StreamableHttpServerRunner runner(makeStopFactory(hooks), makeAuthorizedRunnerOptions(hooks));
  runner.start();
  const ReleaseVerifierOnExit release(hooks);
  const std::string url = endpointUrl(runner);
  // The session takes the server start() built; no stateless server exists yet.
  const std::string sessionId = initializeAuthorizedSession(url);

  // A handler of the session waits for a client reply on an I/O thread.
  // stop() ends that wait when it takes its snapshot of the servers.
  Exchange sessionAsk(url, withBearer(makePost(makeToolCallJson(2, "session-ask"), sessionId), kGoodToken));
  REQUIRE(hooks->sessionAskWaiting.waitFor(kMustHappen));

  // The first stateless request waits in the verifier, before the runner
  // builds and publishes the stateless server.
  Exchange statelessAsk(url, withBearer(makeModernPost(3, "tools/call", std::string("stateless-ask")), kHoldToken));
  REQUIRE(hooks->verifierEntered.waitFor(kMustHappen));

  // No REQUIRE between the thread start and its join.
  const auto stopped = std::make_shared<std::promise<void>>();
  std::future<void> stoppedFuture = stopped->get_future();
  std::thread stopper(
    [&runner, stopped]() -> void
    {
      runner.stop();
      stopped->set_value();
    });

  // Once the session's handler has returned, stop() has taken its snapshot.
  // Then the stateless request goes on: the runner publishes the stateless
  // server, whose handler pings a peer and waits for the reply.
  const bool snapshotTaken = hooks->sessionAskReturned.waitFor(kMustHappen);
  hooks->verifierRelease.open();

  const bool stopReturnedInTime = stoppedFuture.wait_for(kMustHappen) == std::future_status::ready;
  if (!stopReturnedInTime)
  {
    // stop() is joining the I/O thread the stateless handler blocks. Stop
    // every server by hand so stop() can finish and the case fails normally.
    hooks->stopEveryServer();
    if (stoppedFuture.wait_for(kMustHappen) != std::future_status::ready)
    {
      stopper.detach();
      cm_support::failAndAbandon("runner.stop() still blocked after every server was stopped by hand");
    }
  }
  stopper.join();

  CHECK(snapshotTaken);
  CHECK(stopReturnedInTime);
  // The late request is answered in one of two stop-legal ways. The handler
  // usually wins the pickup race: it runs, its ping is rejected by the
  // self-cancelled outbound, and the gate opens with the error flag. Under
  // contention the step-4 abort of stop() can remove the in-flight entry
  // before the posted handler start is picked up: the handler never runs,
  // the gate stays closed, and the abort's answer reaches the peer as an
  // error response or as a closed connection. Either way nothing hangs - a
  // missing answer is the hazard.
  const bool answered = statelessAsk.waitFor(kMustHappen);
  REQUIRE(answered);
  if (hooks->statelessAskReturned.waitFor(std::chrono::milliseconds {0}))
  {
    CHECK(hooks->statelessAskError.load());
  }
  else
  {
    // The abort answered the request without running the handler: either an
    // error response reaches the peer, or the shutdown path closes the
    // connection instead. Both notify the peer; neither hangs.
    try
    {
      const mcp_http::ServerResponse response = statelessAsk.get();
      const std::optional<mcp::jsonrpc::Message> message = parseBody(response);
      const bool errorAnswered = !message.has_value() || std::holds_alternative<mcp::jsonrpc::ErrorResponse>(*message) || response.statusCode != kHttpOk;
      CHECK(errorAnswered);
    }
    catch (const std::exception &ex)
    {
      INFO(std::string("the exchange failed after the abort (connection closed): ") + ex.what());
    }
  }
}

// ---- CM-03: the I/O-thread watchdog -----------------------------------------

namespace
{

/// The runner runtime of the CM-03 watchdog: a small handler pool, so that 2x
/// its size in blocked handlers saturates the chain-invocation path if that
/// path blocks.
auto makeCm03Runtime(std::size_t handlerThreads) -> std::shared_ptr<mcp::runtime::Runtime>
{
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = 2;
  options.handlerThreads = handlerThreads;
  return mcp::runtime::Runtime::create(options);
}

/// What the CM-03 watchdog reports to the case: how many "test/block" handlers
/// entered, plus the responders they captured (released by the case).
struct Cm03State
{
  std::atomic<std::size_t> entered {0};
  std::mutex mutex;
  std::vector<std::pair<mcp::jsonrpc::RequestId, mcp::jsonrpc::Responder>> responders;
};

/// A server whose "test/block" handler captures its responder and does not
/// answer: the request stays in flight until the case releases it. The handler
/// returns at once, so it holds no handler-executor thread while blocked.
auto makeCm03Server(const std::shared_ptr<Cm03State> &state) -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));
  server->registerAsyncRequestHandler("test/block",
                                      [state](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request, mcp::jsonrpc::Responder responder) -> void
                                      {
                                        state->entered.fetch_add(1);
                                        const std::scoped_lock lock(state->mutex);
                                        state->responders.emplace_back(request.id, std::move(responder));
                                      });
  return server;
}

/// Releases the captured responders when the scope ends, so a case that fails
/// half way still completes the blocked requests (each abandoned responder
/// delivers an internal error). Declared after the runner: it runs before the
/// runner's stop() joins.
class ReleaseCm03RespondersOnExit
{
public:
  explicit ReleaseCm03RespondersOnExit(std::shared_ptr<Cm03State> state)
    : state_(std::move(state))
  {
  }

  ~ReleaseCm03RespondersOnExit()
  {
    const std::scoped_lock lock(state_->mutex);
    for (auto &[id, responder] : state_->responders)
    {
      mcp::jsonrpc::SuccessResponse response;
      response.id = id;
      response.result = JsonValue::object();
      responder.respond(mcp::jsonrpc::Response {std::move(response)});
    }
    state_->responders.clear();
  }

  ReleaseCm03RespondersOnExit(const ReleaseCm03RespondersOnExit &) = delete;
  auto operator=(const ReleaseCm03RespondersOnExit &) -> ReleaseCm03RespondersOnExit & = delete;

private:
  std::shared_ptr<Cm03State> state_;
};

auto makeMethodCallJson(std::int64_t id, std::string_view method) -> std::string
{
  return R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":")" + std::string(method) + R"(","params":{}})";
}

/// Waits until @p predicate holds, for at most kMustHappen.
template<typename Predicate>
auto cm03Eventually(Predicate predicate) -> bool
{
  const auto deadline = std::chrono::steady_clock::now() + kMustHappen;
  while (!predicate())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds {5});
  }
  return true;
}

}  // namespace

TEST_CASE("http runner: ping keeps answering while 2x handlerThreads server handlers are blocked", "[concurrency][gap][GAP-P-516]")
{
  constexpr std::size_t kHandlerThreads = 2;
  const std::size_t kBlocked = 2 * kHandlerThreads;

  const auto state = std::make_shared<Cm03State>();
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(true);
  options.runtime = makeCm03Runtime(kHandlerThreads);
  mcp::server::StreamableHttpServerRunner runner([state]() -> std::shared_ptr<mcp::server::Server> { return makeCm03Server(state); }, std::move(options));
  runner.start();
  const ReleaseCm03RespondersOnExit releaseResponders(state);
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);

  // 2x handlerThreads requests whose handlers capture their responders and do
  // not answer: they are in flight (blocked) without holding handler-executor
  // threads.
  std::vector<std::unique_ptr<Exchange>> blocked;
  blocked.reserve(kBlocked);
  for (std::size_t i = 0; i < kBlocked; ++i)
  {
    blocked.push_back(std::make_unique<Exchange>(url, makePost(makeMethodCallJson(static_cast<std::int64_t>(100) + static_cast<std::int64_t>(i), "test/block"), sessionId)));
  }

  // Every blocked handler entered: the request path deferred each one instead
  // of blocking its chain-invocation thread on the unanswered handler.
  REQUIRE(cm03Eventually([state, kBlocked]() -> bool { return state->entered.load() >= kBlocked; }));

  // The watchdog: a ping is answered while all of them are blocked.
  Exchange ping(url, makePost(makePingJson(99), sessionId));
  REQUIRE(ping.waitFor(kMustHappen));
  CHECK(isSuccessFor(ping.get(), 99));

  // Release the blocked handlers; their requests complete.
  {
    const std::scoped_lock lock(state->mutex);
    for (auto &[id, responder] : state->responders)
    {
      mcp::jsonrpc::SuccessResponse response;
      response.id = id;
      response.result = JsonValue::object();
      responder.respond(mcp::jsonrpc::Response {std::move(response)});
    }
    state->responders.clear();
  }
  for (std::unique_ptr<Exchange> &exchange : blocked)
  {
    REQUIRE(exchange->waitFor(kMustHappen));
  }

  runner.stop();
}

// ---- CM-10: a handler that awaits a peer's request gets its result -----------

namespace
{

constexpr std::string_view kSampledText = "sampled-from-client";

/// What the CM-10 case reports to the test: the handler sent its sampling
/// request and now awaits the client's reply.
struct Cm10Hooks
{
  Gate samplingSent;
};

/// The text of the first content block of a sampling reply.
auto firstSamplingText(const JsonValue &result) -> std::string
{
  if (result.contains("content") && result["content"].is_array() && result["content"].size() > 0)
  {
    const JsonValue &content = result["content"][0];
    if (content.contains("text") && content["text"].is_string())
    {
      return content["text"].as<std::string>();
    }
  }
  return std::string {};
}

/// A server whose "ask-sampling" tool sends sampling/createMessage to the
/// client and waits for its reply inline, like examples/bidirectional_sampling_elicitation.
/// When the client answers, the tool returns the sampled text.
auto makeCm10Server(const std::shared_ptr<Cm10Hooks> &hooks) -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));
  const std::weak_ptr<mcp::server::Server> self = server;

  server->registerTool(makeToolDefinition("ask-sampling"),
                       [hooks, self](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         const std::shared_ptr<mcp::server::Server> owner = self.lock();
                         if (!owner)
                         {
                           return mcp::server::CallToolResult::errorText("server gone");
                         }

                         mcp::jsonrpc::Request sampling;
                         sampling.id = std::string("sampling-1");
                         sampling.method = "sampling/createMessage";
                         sampling.params = JsonValue::object();
                         (*sampling.params)["messages"] = JsonValue::array();
                         (*sampling.params)["maxTokens"] = std::int64_t {16};

                         std::future<mcp::jsonrpc::Response> reply = owner->sendRequest(context.requestContext, std::move(sampling));
                         hooks->samplingSent.open();
                         const mcp::jsonrpc::Response answer = reply.get();

                         if (std::holds_alternative<mcp::jsonrpc::ErrorResponse>(answer))
                         {
                           return mcp::server::CallToolResult::errorText("sampling failed");
                         }
                         return mcp::server::CallToolResult::text(firstSamplingText(std::get<mcp::jsonrpc::SuccessResponse>(answer).result));
                       });

  return server;
}

/// The client's answer to the sampling request: the sampled text.
auto makeSamplingReplyJson(std::string_view id, std::string_view text) -> std::string
{
  return R"({"jsonrpc":"2.0","id":")" + std::string(id) + R"(","result":{"role":"assistant","model":"cm10","content":[{"type":"text","text":")" + std::string(text) + R"("}]}})";
}

/// The sampling/createMessage request carried by an SSE body, if any.
auto findSamplingRequest(const std::string &body) -> std::optional<mcp::jsonrpc::Request>
{
  for (const mcp::http::sse::Event &event : mcp::http::sse::parseEvents(body))
  {
    if (event.data.empty())
    {
      continue;
    }
    try
    {
      const std::optional<mcp::jsonrpc::Message> message = mcp::jsonrpc::parseMessage(event.data);
      if (message.has_value() && std::holds_alternative<mcp::jsonrpc::Request>(*message))
      {
        const mcp::jsonrpc::Request &request = std::get<mcp::jsonrpc::Request>(*message);
        if (request.method == "sampling/createMessage")
        {
          return request;
        }
      }
    }
    catch (const std::exception &)
    {
      continue;
    }
  }
  return std::nullopt;
}

}  // namespace

TEST_CASE("http runner: a tools/call handler awaiting sampling/createMessage gets its tool result over HTTP", "[concurrency][gap][GAP-P-517]")
{
  const auto hooks = std::make_shared<Cm10Hooks>();
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(true);
  mcp::server::StreamableHttpServerRunner runner([hooks]() -> std::shared_ptr<mcp::server::Server> { return makeCm10Server(hooks); }, std::move(options));
  runner.start();
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);

  // The tools/call POST stays open while its handler awaits the sampling reply
  // (the request path deferred it instead of blocking a thread on the wait).
  Exchange ask(url, makePost(makeToolCallJson(2, "ask-sampling"), sessionId));
  REQUIRE(hooks->samplingSent.waitFor(kMustHappen));

  // The sampling request reaches the client over the session's GET stream.
  const mcp_http::ServerResponse listen = execute(url, makeGet(sessionId));
  REQUIRE(listen.statusCode == kHttpOk);
  const std::optional<mcp::jsonrpc::Request> sampling = findSamplingRequest(listen.body);
  REQUIRE(sampling.has_value());

  // The client answers the sampling; the handler wakes and completes the POST.
  const mcp_http::ServerResponse reply = execute(url, makePost(makeSamplingReplyJson("sampling-1", kSampledText), sessionId));
  REQUIRE(reply.statusCode == kHttpAccepted);

  // The tool result arrives in the (now completed) tools/call POST and carries
  // the sampled text: the reply was read while the tool was still awaiting it.
  REQUIRE(ask.waitFor(kMustHappen));
  const mcp_http::ServerResponse toolResult = ask.get();
  INFO("tools/call response: " << describe(toolResult));
  REQUIRE(isSuccessFor(toolResult, 2));
  CHECK(toolResult.body.find(kSampledText) != std::string::npos);

  runner.stop();
}

namespace
{

/// A verification executor that keeps the next submitted task unrun until the
/// case releases it (the matrix cell's ParkingExecutor): the request defers,
/// its deferred wait is established, and the task stays parked. A task
/// submitted while nothing is held runs inline.
class KeptVerificationTask
{
public:
  auto submit(std::function<void()> task) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      if (holdNext_)
      {
        held_ = std::move(task);
        holdNext_ = false;
      }
      else
      {
        queued_.push_back(std::move(task));
      }
    }
    changed_.notify_all();
  }

  /// The next task submitted is kept instead of run.
  auto holdNext() -> void
  {
    const std::scoped_lock lock(mutex_);
    holdNext_ = true;
  }

  auto waitHeld(std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, limit, [this]() -> bool { return static_cast<bool>(held_); });
  }

  /// Runs the kept task now (the matrix cell releases it after the stop);
  /// with nothing kept it runs the first task queued in the meantime.
  auto release() -> void
  {
    std::function<void()> task;
    {
      const std::scoped_lock lock(mutex_);
      task = std::move(held_);
      held_ = nullptr;
      if (!task && !queued_.empty())
      {
        task = std::move(queued_.front());
        queued_.erase(queued_.begin());
      }
    }
    if (task)
    {
      task();
    }
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::function<void()> held_;
  std::vector<std::function<void()>> queued_;
  bool holdNext_ = false;
};

/// A verifier that counts its calls - the matrix effect-(c) counter - and
/// accepts every token.
class CountingVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  explicit CountingVerifier(std::shared_ptr<std::atomic<int>> calls)
    : calls_(std::move(calls))
  {
  }

  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest &request) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    calls_->fetch_add(1);
    mcp::auth::OAuthTokenVerificationResult result;
    result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
    result.audienceBound = true;
    result.authorizationContext.taskIsolationKey = "principal-a";
    return result;
  }

private:
  std::shared_ptr<std::atomic<int>> calls_;
};

}  // namespace

TEST_CASE("http runner: stop() settles a deferred token verification and a kept verification task never calls the verifier after the stop returned",
          "[concurrency][gap][GAP-N-504]")
{
  // The matrix effect-(c) counter: every call the user's verifier receives.
  auto verifierCalls = std::make_shared<std::atomic<int>>(0);
  auto kept = std::make_shared<KeptVerificationTask>();

  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(false);
  mcp::auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = std::make_shared<CountingVerifier>(verifierCalls);
  authorization.protectedResourceMetadata.resource = "https://mcp.example.com/mcp";
  authorization.protectedResourceMetadata.authorizationServers = {"https://auth.example.com"};
  authorization.tokenVerificationExecutor = [kept](std::function<void()> task) -> void { kept->submit(std::move(task)); };
  options.transportOptions.http.authorization = std::move(authorization);

  mcp::server::StreamableHttpServerRunner runner(
    []() -> std::shared_ptr<mcp::server::Server>
    {
      mcp::server::ServerConfiguration configuration;
      configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
        std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
      return mcp::server::Server::create(std::move(configuration));
    },
    std::move(options));

  runner.start();
  const std::string url = endpointUrl(runner);

  // The request defers: its verification task is kept, its deferred wait is
  // established, and the verifier has not been called.
  kept->holdNext();
  Exchange parked(url, withBearer(makeModernPost(1, "tools/call", "witness-tool"), kGoodToken));
  REQUIRE(kept->waitHeld(kMustHappen));
  const int callsBeforeStop = verifierCalls->load();
  CHECK(callsBeforeStop == 0);

  // stop() settles the deferred wait with a stop-error answer through the held
  // resume chain and returns promptly: the kept task is never run, so the
  // 30 s deferredRequestTimeout bound is not waited out.
  if (!cm_support::completesWithin(kMustHappen, [&runner]() -> void { runner.stop(); }))
  {
    cm_support::failAndAbandon("runner.stop() did not return while a token verification was pending");
  }

  // The settle delivered the stop-error answer to the peer.
  CHECK(parked.waitFor(kMustHappen));
  const int callsAtStop = verifierCalls->load();
  CHECK(callsAtStop == callsBeforeStop);

  // Release the kept task after the stop: its resume-gate made the settle a
  // no-op for the verifier, and the gate makes the task skip the verifier.
  kept->release();
  const int callsAfterRelease = verifierCalls->load();
  CHECK(callsAfterRelease == callsAtStop);
}

namespace
{

/// What the two notification-semantics pins (GAP-P-518/519) report to their
/// case: handler entry, the release gate, completion, and error reports.
struct NotificationPinState
{
  Gate entered;
  Gate release;
  std::atomic<bool> completed {false};
  std::mutex reportsMutex;
  std::vector<std::string> reports;

  auto record(std::string report) -> void
  {
    const std::scoped_lock lock(reportsMutex);
    reports.push_back(std::move(report));
  }

  auto reportCount() -> std::size_t
  {
    const std::scoped_lock lock(reportsMutex);
    return reports.size();
  }

  auto joinedReports() -> std::string
  {
    const std::scoped_lock lock(reportsMutex);
    std::string joined;
    for (const std::string &report : reports)
    {
      joined += report + "\n";
    }
    return joined;
  }
};

/// Opens the pin's release gate when the scope ends, so a case that fails
/// half way does not leave its handler parked on the backstop. Declare it
/// after the runner: it runs before the runner is destroyed.
class ReleaseNotificationPinOnExit
{
public:
  explicit ReleaseNotificationPinOnExit(std::shared_ptr<NotificationPinState> state)
    : state_(std::move(state))
  {
  }

  ~ReleaseNotificationPinOnExit() { state_->release.open(); }

  ReleaseNotificationPinOnExit(const ReleaseNotificationPinOnExit &) = delete;
  auto operator=(const ReleaseNotificationPinOnExit &) -> ReleaseNotificationPinOnExit & = delete;

private:
  std::shared_ptr<NotificationPinState> state_;
};

constexpr std::string_view kPinMethod518 = "test/pin-518";
constexpr std::string_view kPinMethod519 = "test/pin-519";

auto makeNotificationJson(std::string_view method) -> std::string
{
  return R"({"jsonrpc":"2.0","method":")" + std::string(method) + R"(","params":{}})";
}

auto makePinServerConfiguration() -> mcp::server::ServerConfiguration
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  return configuration;
}

}  // namespace

TEST_CASE("http runner: the notification 202 confirms routing, not handler completion", "[concurrency][gap][GAP-P-518]")
{
  // HSV named behavior change (29a0ddfc): the notification handler execution
  // is posted as its own guarded task; the 202 is the routing decision and
  // arrives while the handler has not run to completion (fire-and-forget).
  const auto state = std::make_shared<NotificationPinState>();
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(true);
  mcp::server::StreamableHttpServerRunner runner(
    [state]() -> std::shared_ptr<mcp::server::Server>
    {
      auto server = mcp::server::Server::create(makePinServerConfiguration());
      server->registerNotificationHandler(std::string(kPinMethod518),
                                          [state](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                          {
                                            state->entered.open();
                                            static_cast<void>(state->release.waitFor(kHandlerBackstop));
                                            state->completed.store(true);
                                          });
      return server;
    },
    std::move(options));
  runner.start();
  const ReleaseNotificationPinOnExit releaseOnExit(state);
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);

  // The POST is answered while its handler is still blocked on the release
  // gate: the 202 does not wait for handler completion.
  Exchange post(url, makePost(makeNotificationJson(kPinMethod518), sessionId));
  REQUIRE(post.waitFor(kMustHappen));
  const mcp_http::ServerResponse response = post.get();
  INFO("notification POST: " << describe(response));
  REQUIRE(response.statusCode == kHttpAccepted);

  // The posted task ran the handler (it entered) and the handler has not
  // completed: the release gate is still closed, so completion is impossible
  // until the case opens it - after the 202 arrived.
  REQUIRE(state->entered.waitFor(kMustHappen));
  CHECK_FALSE(state->completed.load());

  state->release.open();
  REQUIRE(cm03Eventually([state]() -> bool { return state->completed.load(); }));

  runner.stop();
}

TEST_CASE("http runner: a throwing notification handler is reported after the 202 and the POST is never refused", "[concurrency][gap][GAP-P-519]")
{
  // HSV named behavior change (29a0ddfc): an exception thrown while the
  // server routes and runs a notification is reported through the error
  // reporter instead of turning the POST into a 400 (F1-03: notifications
  // cannot be refused). The handler throws only after the case releases it -
  // after the 202 arrived - so the report is causally after the response.
  const auto state = std::make_shared<NotificationPinState>();
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(true);
  mcp::server::StreamableHttpServerRunner runner(
    [state]() -> std::shared_ptr<mcp::server::Server>
    {
      mcp::server::ServerConfiguration configuration = makePinServerConfiguration();
      configuration.sessionOptions.errorReporter = [state](const mcp::sdk::ErrorEvent &event) -> void
      { state->record(std::string(event.component()) + ": " + std::string(event.message())); };
      auto server = mcp::server::Server::create(std::move(configuration));
      server->registerNotificationHandler(std::string(kPinMethod519),
                                          [state](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                          {
                                            state->entered.open();
                                            static_cast<void>(state->release.waitFor(kHandlerBackstop));
                                            throw std::runtime_error("pin-519 handler throw");
                                          });
      return server;
    },
    std::move(options));
  runner.start();
  const ReleaseNotificationPinOnExit releaseOnExit(state);
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);

  // The POST is accepted: a throwing notification handler never turns the
  // response into a 400.
  Exchange post(url, makePost(makeNotificationJson(kPinMethod519), sessionId));
  REQUIRE(post.waitFor(kMustHappen));
  const mcp_http::ServerResponse response = post.get();
  INFO("notification POST: " << describe(response));
  REQUIRE(response.statusCode == kHttpAccepted);

  // The handler ran and parks just before its throw; the case releases it
  // only now, after the 202 arrived.
  REQUIRE(state->entered.waitFor(kMustHappen));
  state->release.open();

  // The throw is reported through the error reporter - not swallowed, not
  // mapped to a 400.
  REQUIRE(cm03Eventually([state]() -> bool { return state->reportCount() > 0; }));
  INFO("reports:\n" << state->joinedReports());
  CHECK(state->joinedReports().find("pin-519 handler throw") != std::string::npos);

  runner.stop();
}
