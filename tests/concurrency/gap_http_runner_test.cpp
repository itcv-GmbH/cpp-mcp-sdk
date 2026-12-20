// Regressions for the Streamable HTTP runner rows of the gap inventory
// (.mydocs/plans/plan-concurrency-model.md, Appendix A): G-02, G-06, G-07,
// G-08, G-14, G-24 and G-25. Each case drives a StreamableHttpServerRunner
// through a raw HttpClientRuntime peer and asserts the behaviour the plan
// wants after the fix (row CM-12 and the HSV acceptance list).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <initializer_list>
#include <limits>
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
#if defined(_MSC_VER)
#  include <intrin.h>
#endif

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/execution/blocking.hpp>
#include <boost/asio/execution/context.hpp>
#include <boost/asio/execution_context.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/query.hpp>
#include <boost/asio/require.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/oauth_server_authorization_options.hpp>
#include <mcp/auth/oauth_token_verification_request.hpp>
#include <mcp/auth/oauth_token_verification_result.hpp>
#include <mcp/auth/oauth_token_verifier.hpp>
#include <mcp/detail/completion.hpp>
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
constexpr std::uint16_t kHttpBadRequest = 400;
constexpr std::uint16_t kHttpNotFound = 404;

constexpr std::string_view kLegacyVersion = mcp::sdk::kProtocolVersion20251125;
constexpr std::string_view kModernVersion = mcp::sdk::kProtocolVersion20260728;
constexpr std::string_view kAfterHoldMethod = "test/after-hold";
constexpr std::string_view kSessionNoteMethod = "test/session-note";
constexpr std::string_view kBroadcastMethod = "test/stateless-broadcast";
constexpr std::string_view kUnknownSessionId = "unknown-session-0123456789abcdef";
constexpr std::string_view kCreatorNoteMethod = "test/stateless-creator-note";
constexpr std::string_view kFollowerNoteMethod = "test/stateless-follower-note";
constexpr std::string_view kLaterNoteMethod = "test/stateless-later-note";
/// The tool that records its call in the order the servers saw their messages (Hooks::record()).
constexpr std::string_view kRecordTool = "record";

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
  /// How many factory calls, the blocked one first, throw instead of building a server.
  std::atomic<int> failingFactoryCalls {0};
  Gate factoryEntered;
  Gate factoryRelease;
  /// The runtime the servers the test factory builds run on; Runtime::shared() when empty. Set
  /// before the runner starts.
  std::shared_ptr<mcp::runtime::Runtime> serverRuntime;

  /// Notifications kCreatorNoteMethod and kFollowerNoteMethod the servers received.
  std::atomic<int> creatorNotes {0};
  std::atomic<int> followerNotes {0};

  /// The order in which the servers' handlers saw the recorded messages: the method of each
  /// notification above and kLaterNoteMethod, the name of the kRecordTool tool.
  auto record(std::string message) -> void
  {
    const std::scoped_lock lock(recordedMutex);
    recordedMessages.push_back(std::move(message));
  }

  [[nodiscard]] auto recorded() -> std::vector<std::string>
  {
    const std::scoped_lock lock(recordedMutex);
    return recordedMessages;
  }

  std::mutex recordedMutex;
  std::vector<std::string> recordedMessages;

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
/// - record: records its call (Hooks::record()).
auto makeServer(const std::shared_ptr<Hooks> &hooks) -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  configuration.runtime = hooks->serverRuntime;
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

  server->registerTool(makeToolDefinition(std::string(kRecordTool)),
                       [hooks](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         hooks->record(std::string(kRecordTool));
                         return mcp::server::CallToolResult::text("recorded");
                       });

  server->registerNotificationHandler(std::string(kCreatorNoteMethod),
                                      [hooks](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notification) -> void
                                      {
                                        hooks->creatorNotes.fetch_add(1);
                                        hooks->record(notification.method);
                                      });
  server->registerNotificationHandler(std::string(kFollowerNoteMethod),
                                      [hooks](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notification) -> void
                                      {
                                        hooks->followerNotes.fetch_add(1);
                                        hooks->record(notification.method);
                                      });
  server->registerNotificationHandler(
    std::string(kLaterNoteMethod), [hooks](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notification) -> void { hooks->record(notification.method); });

  return server;
}

/// The factory counts its calls; call number `blockedFactoryCall` waits for
/// factoryRelease. That call and the next `failingFactoryCalls - 1` throw
/// instead of building a server. Call 1 is the server start() validates (the
/// runner's spare), which serves the first session or the stateless requests.
auto makeFactory(const std::shared_ptr<Hooks> &hooks) -> mcp::server::ServerFactory
{
  return [hooks]() -> std::shared_ptr<mcp::server::Server>
  {
    const int call = ++hooks->factoryCalls;
    const int blocked = hooks->blockedFactoryCall.load();
    if (call == blocked)
    {
      hooks->factoryEntered.open();
      static_cast<void>(hooks->factoryRelease.waitFor(kHandlerBackstop));
    }
    if (blocked > 0 && call >= blocked && call < blocked + hooks->failingFactoryCalls.load())
    {
      throw std::runtime_error("the factory refuses this server");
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

namespace
{

constexpr std::string_view kReleaseToken = "release-token";

/// The only owner of the runner of the release-inside-the-verifier case, and the error reports
/// of the runner's transport.
struct ReleasingRig
{
  std::mutex mutex;
  std::shared_ptr<mcp::server::StreamableHttpServerRunner> runner;
  std::vector<std::string> reports;
  Gate released;

  /// Releases the last runner handle on the calling thread, outside the lock.
  auto releaseRunner() -> void
  {
    std::shared_ptr<mcp::server::StreamableHttpServerRunner> last;
    {
      const std::scoped_lock lock(mutex);
      last = std::move(runner);
    }
    last.reset();
    released.open();
  }

  auto record(std::string report) -> void
  {
    const std::scoped_lock lock(mutex);
    reports.push_back(std::move(report));
  }

  [[nodiscard]] auto reportCount() -> std::size_t
  {
    const std::scoped_lock lock(mutex);
    return reports.size();
  }

  [[nodiscard]] auto joinedReports() -> std::string
  {
    const std::scoped_lock lock(mutex);
    std::string joined;
    for (const std::string &report : reports)
    {
      joined += report + "\n";
    }
    return joined;
  }
};

/// Accepts every token; kReleaseToken releases the runner's last handle from inside the verifier.
class ReleasingVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  explicit ReleasingVerifier(std::weak_ptr<ReleasingRig> rig)
    : rig_(std::move(rig))
  {
  }

  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest &request) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    if (request.bearerToken == kReleaseToken)
    {
      if (const std::shared_ptr<ReleasingRig> rig = rig_.lock(); rig != nullptr)
      {
        rig->releaseRunner();
      }
    }

    mcp::auth::OAuthTokenVerificationResult result;
    result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
    result.audienceBound = true;
    result.authorizationContext.taskIsolationKey = "principal-a";
    return result;
  }

private:
  std::weak_ptr<ReleasingRig> rig_;
};

}  // namespace

TEST_CASE("http runner: releasing the last runner handle inside its token verifier reports no error, and the request ends", "[concurrency][gap]")
{
  // Plan 6.5: a destructor is stop(), and dropping the last handle inside one of the object's own
  // callbacks neither crashes, hangs nor defers. The verifier runs on the request's own frame, which
  // goes on through the runner's transport after the verifier returned.
  const auto rig = std::make_shared<ReleasingRig>();
  const auto startRunner = [&rig](bool requireSessionId) -> std::string
  {
    mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(requireSessionId);
    options.transportOptions.http.errorReporter = [weakRig = std::weak_ptr<ReleasingRig>(rig)](const mcp::sdk::ErrorEvent &event) -> void
    {
      if (const std::shared_ptr<ReleasingRig> reportTo = weakRig.lock(); reportTo != nullptr)
      {
        reportTo->record(std::string(event.component()) + ": " + std::string(event.message()));
      }
    };
    mcp::auth::OAuthServerAuthorizationOptions authorization;
    authorization.tokenVerifier = std::make_shared<ReleasingVerifier>(rig);
    authorization.protectedResourceMetadata.resource = "https://mcp.example.com/mcp";
    authorization.protectedResourceMetadata.authorizationServers = {"https://auth.example.com"};
    options.transportOptions.http.authorization = std::move(authorization);

    auto runner = std::make_shared<mcp::server::StreamableHttpServerRunner>(
      []() -> std::shared_ptr<mcp::server::Server> { return mcp::server::Server::create(mcp::server::ServerConfiguration {}); }, std::move(options));
    runner->start();
    std::string url = endpointUrl(*runner);
    const std::scoped_lock lock(rig->mutex);
    rig->runner = std::move(runner);
    return url;
  };

  std::unique_ptr<Exchange> post;
  // What the request ends with. It is not served: the runner that would serve
  // it is gone. A stateless request's connection ends without an answer; the
  // request of a session is refused with 404, the session having ended with
  // the runner.
  std::optional<std::uint16_t> expectedStatus;
  SECTION("a stateless request")
  {
    const std::string url = startRunner(false);
    post = std::make_unique<Exchange>(url, withBearer(makeModernPost(1, "ping"), kReleaseToken));
  }
  SECTION("a request of a session")
  {
    const std::string url = startRunner(true);
    const std::string sessionId = initializeAuthorizedSession(url);
    post = std::make_unique<Exchange>(url, withBearer(makePost(makePingJson(2), sessionId), kReleaseToken));
    expectedStatus = kHttpNotFound;
  }

  REQUIRE(rig->released.waitFor(kMustHappen));
  REQUIRE(post->waitFor(kMustHappen));
  std::optional<mcp_http::ServerResponse> response;
  std::string failure;
  try
  {
    response = post->get();
  }
  catch (const std::exception &error)
  {
    failure = error.what();
  }
  INFO("the request: " << (response.has_value() ? describe(*response) : "the exchange failed: " + failure));
  INFO("error reports:\n" << rig->joinedReports());
  CHECK(rig->reportCount() == 0U);
  REQUIRE(response.has_value() == expectedStatus.has_value());
  if (response.has_value())
  {
    CHECK(response->statusCode == *expectedStatus);
  }
}

// ---- Stateless creation by a notification ---------------------------------------------

namespace
{

/// Holds, once armed, the next submission one thread makes to a GatedExecutor until the case
/// lets it go: a thread that hands work to an executor stops at that point, with what it handed
/// on before submitted and nothing after.
class SubmissionGate
{
public:
  /// Holds the next submission @p thread makes.
  auto arm(std::thread::id thread) -> void
  {
    const std::scoped_lock lock(mutex_);
    armedFor_ = thread;
  }

  /// Called before each submission: holds the armed thread's next one until release().
  auto pass() -> void
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!armedFor_.has_value() || *armedFor_ != std::this_thread::get_id())
    {
      return;
    }
    armedFor_.reset();
    holding_ = true;
    changed_.notify_all();
    static_cast<void>(changed_.wait_for(lock, kHandlerBackstop, [this]() -> bool { return released_; }));
  }

  /// Waits (at most @p limit) until the gate holds a submission.
  [[nodiscard]] auto awaitHolding(std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, limit, [this]() -> bool { return holding_; });
  }

  auto release() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      released_ = true;
    }
    changed_.notify_all();
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::optional<std::thread::id> armedFor_;
  bool holding_ = false;
  bool released_ = false;
};

/// The executor of an io_context that passes each submission through a SubmissionGate first.
class GatedExecutor
{
public:
  using Inner = decltype(boost::asio::require(std::declval<boost::asio::io_context::executor_type>(), boost::asio::execution::blocking.never));

  GatedExecutor(boost::asio::io_context &context, std::shared_ptr<SubmissionGate> gate)
    : inner_(boost::asio::require(context.get_executor(), boost::asio::execution::blocking.never))
    , gate_(std::move(gate))
  {
  }

  template<typename Function>
  auto execute(Function &&function) const -> void
  {
    gate_->pass();
    inner_.execute(std::forward<Function>(function));
  }

  [[nodiscard]] auto query(boost::asio::execution::context_t /*unused*/) const noexcept -> boost::asio::execution_context &
  {
    return boost::asio::query(inner_, boost::asio::execution::context);
  }

  static constexpr auto query(boost::asio::execution::blocking_t /*unused*/) noexcept -> boost::asio::execution::blocking_t { return boost::asio::execution::blocking.never; }

  [[nodiscard]] auto require(boost::asio::execution::blocking_t::never_t /*unused*/) const noexcept -> GatedExecutor { return *this; }

  // The context_as query and the identity preferences exist for the MSVC/C++17 fallback path:
  // Asio's deduced traits are off there (asio detail/config.hpp), so the free-dispatch fallback
  // that resolves these in deduced builds is not detected and the members must exist. They
  // return what that fallback resolves to: the context, and the unchanged executor.
  [[nodiscard]] auto query(boost::asio::execution::context_as_t<boost::asio::execution_context &> /*unused*/) const noexcept -> boost::asio::execution_context &
  {
    return query(boost::asio::execution::context_t {});
  }

  [[nodiscard]] auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::blocking_t::possibly_t> /*unused*/) const noexcept -> GatedExecutor { return *this; }
  [[nodiscard]] auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::tracked_t> /*unused*/) const noexcept -> GatedExecutor { return *this; }
  [[nodiscard]] auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::untracked_t> /*unused*/) const noexcept -> GatedExecutor
  {
    return *this;
  }
  [[nodiscard]] auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::fork_t> /*unused*/) const noexcept -> GatedExecutor { return *this; }
  [[nodiscard]] auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::continuation_t> /*unused*/) const noexcept -> GatedExecutor
  {
    return *this;
  }

  friend auto operator==(const GatedExecutor &left, const GatedExecutor &right) noexcept -> bool { return left.inner_ == right.inner_ && left.gate_ == right.gate_; }
  friend auto operator!=(const GatedExecutor &left, const GatedExecutor &right) noexcept -> bool { return !(left == right); }

private:
  Inner inner_;
  std::shared_ptr<SubmissionGate> gate_;
};

}  // namespace

namespace boost::asio::traits
{

// Fallback-path specializations for GatedExecutor (Boost.Asio "Proposed Standard Executors",
// "Traits for Deducing Conformance to the Executor Concept"). Asio turns its expression-SFINAE
// trait deduction off on MSVC/C++17; there the type needs explicit specializations or
// any_io_executor's constructor rejects it. The guards keep them out of the deduced builds.
// Each specialization states exactly what the member it describes does.

#if !defined(BOOST_ASIO_HAS_DEDUCED_EXECUTE_MEMBER_TRAIT)
template<typename Function>
struct execute_member<GatedExecutor, Function>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef void result_type;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_EXECUTE_MEMBER_TRAIT)

#if !defined(BOOST_ASIO_HAS_DEDUCED_EQUALITY_COMPARABLE_TRAIT)
template<>
struct equality_comparable<GatedExecutor>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_EQUALITY_COMPARABLE_TRAIT)

#if !defined(BOOST_ASIO_HAS_DEDUCED_QUERY_MEMBER_TRAIT)
template<>
struct query_member<GatedExecutor, boost::asio::execution::context_as_t<boost::asio::execution_context &>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef boost::asio::execution_context &result_type;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_QUERY_MEMBER_TRAIT)

#if !defined(BOOST_ASIO_HAS_DEDUCED_REQUIRE_MEMBER_TRAIT)
template<>
struct require_member<GatedExecutor, boost::asio::execution::blocking_t::never_t>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef GatedExecutor result_type;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_REQUIRE_MEMBER_TRAIT)

#if !defined(BOOST_ASIO_HAS_DEDUCED_PREFER_MEMBER_TRAIT)
template<>
struct prefer_member<GatedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::blocking_t::possibly_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef GatedExecutor result_type;
};

template<>
struct prefer_member<GatedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::tracked_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef GatedExecutor result_type;
};

template<>
struct prefer_member<GatedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::untracked_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef GatedExecutor result_type;
};

template<>
struct prefer_member<GatedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::fork_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef GatedExecutor result_type;
};

template<>
struct prefer_member<GatedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::continuation_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef GatedExecutor result_type;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_PREFER_MEMBER_TRAIT)

}  // namespace boost::asio::traits

namespace
{

/// The handler executor of a runner's runtime, driven by the case: a driver
/// thread runs its handlers, and the case thread runs one itself while the
/// driver is held.
class DrivenHandlers
{
public:
  DrivenHandlers()
    : driver_([this]() -> void { static_cast<void>(context_.run()); })
  {
  }

  ~DrivenHandlers()
  {
    work_.reset();
    driver_.join();
  }

  DrivenHandlers(const DrivenHandlers &) = delete;
  DrivenHandlers(DrivenHandlers &&) = delete;
  auto operator=(const DrivenHandlers &) -> DrivenHandlers & = delete;
  auto operator=(DrivenHandlers &&) -> DrivenHandlers & = delete;

  [[nodiscard]] auto executor() -> boost::asio::any_io_executor { return context_.get_executor(); }

  /// The executor, with each submission passed through @p gate first.
  [[nodiscard]] auto gatedExecutor(std::shared_ptr<SubmissionGate> gate) -> boost::asio::any_io_executor { return GatedExecutor(context_, std::move(gate)); }

  /// The thread that runs the handlers the case does not run itself.
  [[nodiscard]] auto driverId() const -> std::thread::id { return driver_.get_id(); }

  /// Runs one handler on the calling thread; false when none was ready within @p limit.
  [[nodiscard]] auto runOne(std::chrono::milliseconds limit) -> bool { return context_.run_one_for(limit) != 0U; }

private:
  boost::asio::io_context context_;
  boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work_ {context_.get_executor()};
  std::thread driver_;
};

/// A stateless (2026-07-28) notification POST with its routing headers.
auto makeModernNotificationPost(std::string_view method) -> mcp_http::ServerRequest
{
  JsonValue meta = JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(kModernVersion);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = JsonValue::object();
  JsonValue params = JsonValue::object();
  params["_meta"] = std::move(meta);

  mcp::jsonrpc::Notification notification;
  notification.method = std::string(method);
  notification.params = std::move(params);
  mcp_http::ServerRequest request = makePost(mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {notification}));
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(kModernVersion));
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpMethod, std::string(method));
  return request;
}

}  // namespace

TEST_CASE("http runner: a stateless request deferred while a notification creates the stateless server is answered once that server is published", "[concurrency][gap]")
{
  // The notification's handler creates the stateless server on the driver
  // thread, which waits in the user's factory. The case thread runs the
  // request's handler meanwhile, so the request is deferred behind that
  // creation before the factory returns.
  DrivenHandlers handlers;
  mcp::runtime::RuntimeOptions ioOptions;
  ioOptions.ioThreads = 2;
  ioOptions.handlerThreads = 1;
  ioOptions.blockingThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> ioRuntime = mcp::runtime::Runtime::create(ioOptions);
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::adopt(ioRuntime->ioExecutor(), handlers.executor(), ioRuntime->blockingExecutor());

  const auto hooks = std::make_shared<Hooks>();
  hooks->blockedFactoryCall.store(2);
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(true);
  options.transportOptions.http.workerThreadCount = 0;
  options.runtime = runtime;
  // A request left in its deferral is answered 503 at this deadline, long
  // after the case expects its answer.
  options.transportOptions.http.deferredRequestTimeout = 2 * kMustHappen;
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), std::move(options));
  runner.start();
  const ReleaseOnExit release(hooks);
  const std::string url = endpointUrl(runner);
  // The session takes the server start() built: the stateless server is a factory call.
  static_cast<void>(initializeSession(url));
  REQUIRE(hooks->factoryCalls.load() == 1);

  Exchange notification(url, makeModernNotificationPost("notifications/test/stateless-note"));
  REQUIRE(hooks->factoryEntered.waitFor(kMustHappen));

  Exchange request(url, makeModernPost(20, "tools/list"));
  REQUIRE(handlers.runOne(kMustHappen));
  // The handler that ran on this thread was the request's: while the driver
  // waits in the factory only this thread runs handlers, and nothing else is
  // queued. It returned before the stateless server was published, with the
  // request unanswered and no second creation started: the request was
  // deferred behind the creation in progress.
  REQUIRE_FALSE(handlers.runOne(std::chrono::milliseconds {0}));
  REQUIRE(hooks->factoryCalls.load() == 2);
  REQUIRE_FALSE(request.waitFor(std::chrono::milliseconds {0}));

  hooks->factoryRelease.open();
  REQUIRE(notification.waitFor(kMustHappen));
  CHECK(notification.get().statusCode == kHttpAccepted);

  const bool answered = request.waitFor(kMustHappen);
  CHECK(answered);
  if (answered)
  {
    const mcp_http::ServerResponse response = request.get();
    INFO("the deferred request: " << describe(response));
    CHECK(isSuccessFor(response, 20));
  }
  runner.stop();
}

// ---- A closed session's stop and the runtime's blocking executor ------------------

namespace
{

constexpr std::string_view kBlockingTurnTool = "blocking-turn";
constexpr std::string_view kHeldTaskTool = "held-task";
constexpr std::string_view kLegacyFutureMethod = "test/legacy-future";

/// What the servers built by makeClosingFactory and their task work report to the
/// test. Shared by every server of one runner.
struct ClosingRig
{
  /// The task work of kBlockingTurnTool waits for it, then needs one turn of the
  /// runtime's blocking executor.
  Gate blockingTurnGo;
  /// The task work of kHeldTaskTool waits for it; it ignores its cancellation.
  Gate heldRelease;

  std::mutex mutex;
  std::condition_variable changed;
  int workStarted = 0;
  int workFinished = 0;
  int turnsInTime = 0;
  /// Servers built and not yet destroyed.
  int liveServers = 0;

  auto add(int ClosingRig::*counter, int delta) -> void
  {
    {
      const std::scoped_lock lock(mutex);
      this->*counter += delta;
    }
    changed.notify_all();
  }

  /// Waits up to @p limit until @p counter equals @p expected.
  [[nodiscard]] auto waitFor(int ClosingRig::*counter, int expected, std::chrono::milliseconds limit = kMustHappen) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex);
    return changed.wait_for(lock, limit, [this, counter, expected]() -> bool { return this->*counter == expected; });
  }

  [[nodiscard]] auto read(int ClosingRig::*counter) -> int
  {
    const std::scoped_lock lock(mutex);
    return this->*counter;
  }
};

/// Opens the gates of a ClosingRig, so a case that fails half way still lets the
/// task work end. Declare it after the runner.
class ReleaseClosingRig
{
public:
  explicit ReleaseClosingRig(std::shared_ptr<ClosingRig> rig)
    : rig_(std::move(rig))
  {
  }

  ~ReleaseClosingRig()
  {
    rig_->blockingTurnGo.open();
    rig_->heldRelease.open();
  }

  ReleaseClosingRig(const ReleaseClosingRig &) = delete;
  ReleaseClosingRig(ReleaseClosingRig &&) = delete;
  auto operator=(const ReleaseClosingRig &) -> ReleaseClosingRig & = delete;
  auto operator=(ReleaseClosingRig &&) -> ReleaseClosingRig & = delete;

private:
  std::shared_ptr<ClosingRig> rig_;
};

/// A runtime with one blocking thread.
auto makeClosingRuntime(std::size_t handlerThreads) -> std::shared_ptr<mcp::runtime::Runtime>
{
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = 2;
  options.handlerThreads = handlerThreads;
  options.blockingThreads = 1;
  return mcp::runtime::Runtime::create(options);
}

auto makeClosingRunnerOptions(const std::shared_ptr<mcp::runtime::Runtime> &runtime) -> mcp::server::StreamableHttpServerRunnerOptions
{
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(true);
  options.transportOptions.http.workerThreadCount = 0;
  options.runtime = runtime;
  return options;
}

/// Servers on @p runtime with two task tools (taskSupport "required": the tool
/// handler is the task work) and a legacy handler whose future is not ready when
/// it returns, so the router consumes it on the blocking executor.
auto makeClosingFactory(const std::shared_ptr<ClosingRig> &rig, const std::shared_ptr<mcp::runtime::Runtime> &runtime) -> mcp::server::ServerFactory
{
  return [rig, runtime]() -> std::shared_ptr<mcp::server::Server>
  {
    mcp::lifecycle::session::TasksCapability tasks;
    tasks.toolsCall = true;
    mcp::server::ServerConfiguration configuration;
    configuration.runtime = runtime;
    configuration.capabilities =
      mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, tasks, std::nullopt);
    auto server = mcp::server::Server::create(std::move(configuration));

    // Destroyed with the server's state: counts the server out.
    rig->add(&ClosingRig::liveServers, 1);
    const auto liveness = std::shared_ptr<int>(new int(0),
                                               [rig](const int *value) -> void
                                               {
                                                 delete value;
                                                 rig->add(&ClosingRig::liveServers, -1);
                                               });

    mcp::server::ToolDefinition blockingTurn = makeToolDefinition(std::string(kBlockingTurnTool));
    blockingTurn.execution = JsonValue::object();
    (*blockingTurn.execution)["taskSupport"] = "required";
    server->registerTool(std::move(blockingTurn),
                         [rig, runtime, liveness](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           rig->add(&ClosingRig::workStarted, 1);
                           static_cast<void>(rig->blockingTurnGo.waitFor(kHandlerBackstop));
                           const auto turn = std::make_shared<std::promise<void>>();
                           std::future<void> turnTaken = turn->get_future();
                           boost::asio::post(runtime->blockingExecutor(), [turn]() -> void { turn->set_value(); });
                           if (turnTaken.wait_for(kMustHappen) == std::future_status::ready)
                           {
                             rig->add(&ClosingRig::turnsInTime, 1);
                           }
                           rig->add(&ClosingRig::workFinished, 1);
                           return mcp::server::CallToolResult::text("turned");
                         });

    mcp::server::ToolDefinition held = makeToolDefinition(std::string(kHeldTaskTool));
    held.execution = JsonValue::object();
    (*held.execution)["taskSupport"] = "required";
    server->registerTool(std::move(held),
                         [rig](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           rig->add(&ClosingRig::workStarted, 1);
                           static_cast<void>(rig->heldRelease.waitFor(kHandlerBackstop));
                           rig->add(&ClosingRig::workFinished, 1);
                           return mcp::server::CallToolResult::text("held");
                         });

    server->registerRequestHandler(std::string(kLegacyFutureMethod),
                                   [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                   {
                                     return std::async(std::launch::deferred,
                                                       [id = request.id]() -> mcp::jsonrpc::Response
                                                       {
                                                         mcp::jsonrpc::SuccessResponse response;
                                                         response.id = id;
                                                         response.result = JsonValue::object();
                                                         return response;
                                                       });
                                   });
    return server;
  };
}

auto makeLegacyFutureJson(std::int64_t id) -> std::string
{
  return R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":")" + std::string(kLegacyFutureMethod) + R"(","params":{}})";
}

/// Starts the task work of @p tool in the session @p sessionId.
auto startTaskWork(const std::string &url, const std::string &sessionId, std::int64_t id, std::string_view tool) -> void
{
  const mcp_http::ServerResponse created = execute(url, makePost(makeTaskToolCallJson(id, tool), sessionId));
  INFO("the task call: " << describe(created));
  REQUIRE(taskIdOf(created).has_value());
}

}  // namespace

TEST_CASE("http runner: the stop of a closed session leaves the only blocking thread to the task work it waits for", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeClosingRuntime(4);
  const auto rig = std::make_shared<ClosingRig>();
  mcp::server::StreamableHttpServerRunner runner(makeClosingFactory(rig, runtime), makeClosingRunnerOptions(runtime));
  runner.start();
  const ReleaseClosingRig release(rig);
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);
  startTaskWork(url, sessionId, 2, kBlockingTurnTool);
  REQUIRE(rig->waitFor(&ClosingRig::workStarted, 1));

  // The session ends while its task work runs. The work ignores the cancellation and
  // then needs a turn of the runtime's only blocking thread.
  REQUIRE(execute(url, makeDelete(sessionId)).statusCode == kHttpNoContent);
  rig->blockingTurnGo.open();
  REQUIRE(rig->waitFor(&ClosingRig::workFinished, 1, 2 * kMustHappen));
  CHECK(rig->read(&ClosingRig::turnsInTime) == 1);

  // The closed session's server goes once its work has ended, before the runner stops.
  CHECK(rig->waitFor(&ClosingRig::liveServers, 0));
  runner.stop();
}

TEST_CASE("http runner: while the task work of a closed session runs, another session's legacy future is answered", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeClosingRuntime(4);
  const auto rig = std::make_shared<ClosingRig>();
  mcp::server::StreamableHttpServerRunner runner(makeClosingFactory(rig, runtime), makeClosingRunnerOptions(runtime));
  runner.start();
  const ReleaseClosingRig release(rig);
  const std::string url = endpointUrl(runner);
  const std::string first = initializeSession(url);
  const std::string second = initializeSession(url);
  REQUIRE(isSuccessFor(execute(url, makePost(makeLegacyFutureJson(3), second)), 3));

  startTaskWork(url, first, 2, kHeldTaskTool);
  REQUIRE(rig->waitFor(&ClosingRig::workStarted, 1));
  REQUIRE(execute(url, makeDelete(first)).statusCode == kHttpNoContent);

  // The first session's task work still runs; the second session's legacy future
  // needs the runtime's only blocking thread.
  Exchange legacy(url, makePost(makeLegacyFutureJson(4), second));
  const bool answeredWhileHeld = legacy.waitFor(kMustHappen);
  rig->heldRelease.open();
  REQUIRE(legacy.waitFor(kMustHappen));
  CHECK(answeredWhileHeld);
  CHECK(isSuccessFor(legacy.get(), 4));

  // The first session's server goes once its work has ended; the second's stays.
  CHECK(rig->waitFor(&ClosingRig::liveServers, 1));
  runner.stop();
  CHECK(rig->waitFor(&ClosingRig::liveServers, 0));
}

TEST_CASE("http runner: after a DELETE storm of sessions with task work on a runtime with one blocking thread, every server goes and stop() returns", "[concurrency][gap]")
{
  constexpr int kSessions = 6;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeClosingRuntime(kSessions + 2);
  const auto rig = std::make_shared<ClosingRig>();
  mcp::server::StreamableHttpServerRunner runner(makeClosingFactory(rig, runtime), makeClosingRunnerOptions(runtime));
  runner.start();
  const ReleaseClosingRig release(rig);
  const std::string url = endpointUrl(runner);

  std::vector<std::string> sessionIds;
  for (int index = 0; index < kSessions; ++index)
  {
    sessionIds.push_back(initializeSession(url));
  }
  for (int index = 0; index < kSessions; ++index)
  {
    startTaskWork(url, sessionIds[static_cast<std::size_t>(index)], 10 + index, kBlockingTurnTool);
  }
  REQUIRE(rig->waitFor(&ClosingRig::workStarted, kSessions));

  std::atomic<int> deleted {0};
  {
    std::vector<std::thread> deleters;
    deleters.reserve(sessionIds.size());
    for (const std::string &sessionId : sessionIds)
    {
      deleters.emplace_back(
        [&url, &deleted, sessionId]() -> void
        {
          if (execute(url, makeDelete(sessionId)).statusCode == kHttpNoContent)
          {
            deleted.fetch_add(1);
          }
        });
    }
    for (std::thread &deleter : deleters)
    {
      deleter.join();
    }
  }
  REQUIRE(deleted.load() == kSessions);

  rig->blockingTurnGo.open();
  REQUIRE(rig->waitFor(&ClosingRig::workFinished, kSessions, 2 * kMustHappen));
  CHECK(rig->read(&ClosingRig::turnsInTime) == kSessions);
  CHECK(rig->waitFor(&ClosingRig::liveServers, 0));

  if (!cm_support::completesWithin(kMustHappen, [&runner]() -> void { runner.stop(); }))
  {
    cm_support::failAndAbandon("the runner's stop did not return after the DELETE storm");
  }
  CHECK(rig->read(&ClosingRig::liveServers) == 0);
}

// ---- A stop() that finds another one in progress ----------------------------------

namespace
{

constexpr std::string_view kCancelHeldTool = "cancel-held";
constexpr std::string_view kStoppingTaskTool = "stopping-task";
constexpr std::string_view kUnansweredMethod = "test/unanswered";
constexpr std::string_view kPendingFutureMethod = "test/pending-future";
/// How long a case gives a stop() that has to wait for another one to return too early.
constexpr auto kEarlyReturnWindow = std::chrono::milliseconds {500};
/// The deferred-request deadline of the case whose legacy handler future stays pending: it
/// ends the wait for that request's answer well after the stop has to have returned.
constexpr auto kPendingFutureDeadline = std::chrono::milliseconds {10000};

/// What the servers built by makeConcurrentStopFactory and their task work report to the
/// test. Shared by every server of one runner.
struct ConcurrentStopRig
{
  std::atomic<mcp::server::StreamableHttpServerRunner *> runner {nullptr};
  std::shared_ptr<mcp::util::InMemoryTaskStore> taskStore = std::make_shared<mcp::util::InMemoryTaskStore>();
  /// The task work of kCancelHeldTool registered its cancel callback and waits for its cancellation.
  Gate heldWorkStarted;
  /// The cancel callback of kCancelHeldTool runs; it returns once cancelRelease opens.
  Gate cancelEntered;
  Gate cancelRelease;
  std::atomic<bool> cancelReturned {false};
  /// The task work of kStoppingTaskTool started; it calls stop() once stopperGo opens.
  Gate stopperStarted;
  Gate stopperGo;
  Gate stopperReturned;
  /// The future the handler of kPendingFutureMethod returns.
  std::shared_ptr<std::promise<mcp::jsonrpc::Response>> pendingAnswer = std::make_shared<std::promise<mcp::jsonrpc::Response>>();
  Gate pendingEntered;

  std::mutex mutex;
  /// The first server the factory built: start() validates it, and it serves the first session.
  /// Held weakly: the server's handlers hold this rig.
  bool firstBuilt = false;
  std::weak_ptr<mcp::server::Server> firstServer;

  [[nodiscard]] auto lockFirstServer() -> std::shared_ptr<mcp::server::Server>
  {
    const std::scoped_lock lock(mutex);
    return firstServer.lock();
  }
};

/// Opens the gates of a ConcurrentStopRig, so a case that fails half way still lets the task
/// work end. Declare it after the runner.
class ReleaseConcurrentStopRig
{
public:
  explicit ReleaseConcurrentStopRig(std::shared_ptr<ConcurrentStopRig> rig)
    : rig_(std::move(rig))
  {
  }

  ~ReleaseConcurrentStopRig()
  {
    rig_->cancelRelease.open();
    rig_->stopperGo.open();
  }

  ReleaseConcurrentStopRig(const ReleaseConcurrentStopRig &) = delete;
  ReleaseConcurrentStopRig(ReleaseConcurrentStopRig &&) = delete;
  auto operator=(const ReleaseConcurrentStopRig &) -> ReleaseConcurrentStopRig & = delete;
  auto operator=(ReleaseConcurrentStopRig &&) -> ReleaseConcurrentStopRig & = delete;

private:
  std::shared_ptr<ConcurrentStopRig> rig_;
};

/// Servers on @p runtime that answer a stateless tools/call of their tools with a task
/// (2026-07-28 tasks extension):
/// - kCancelHeldTool: the work registers a cancel callback that waits for cancelRelease,
///   then waits for its cancellation.
/// - kStoppingTaskTool: the work stops the runner once stopperGo opens.
/// and a legacy handler of kPendingFutureMethod that returns the future of pendingAnswer.
auto makeConcurrentStopFactory(const std::shared_ptr<ConcurrentStopRig> &rig, const std::shared_ptr<mcp::runtime::Runtime> &runtime) -> mcp::server::ServerFactory
{
  return [rig, runtime]() -> std::shared_ptr<mcp::server::Server>
  {
    mcp::lifecycle::session::TasksCapability tasks;
    tasks.toolsCall = true;
    mcp::server::ServerConfiguration configuration;
    configuration.runtime = runtime;
    configuration.capabilities =
      mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, tasks, std::nullopt);
    configuration.capabilities.setExtension(std::string(mcp::sdk::kExtensionTasksId));
    configuration.taskStore = rig->taskStore;
    auto server = mcp::server::Server::create(std::move(configuration));
    {
      const std::scoped_lock lock(rig->mutex);
      if (!rig->firstBuilt)
      {
        rig->firstBuilt = true;
        rig->firstServer = server;
      }
    }

    server->registerTool(makeToolDefinition(std::string(kCancelHeldTool)),
                         [rig](const mcp::server::ToolCallContext &call) -> mcp::server::CallToolResult
                         {
                           if (!call.taskCreationAllowed)
                           {
                             return mcp::server::CallToolResult::errorText("the call may not be answered with a task");
                           }
                           return mcp::server::CallToolResult::runAsTask(
                             [rig](mcp::server::ToolTaskContext &task) -> mcp::server::CallToolResult
                             {
                               static_cast<void>(task.onCancel(
                                 [rig]() -> void
                                 {
                                   rig->cancelEntered.open();
                                   static_cast<void>(rig->cancelRelease.waitFor(kHandlerBackstop));
                                   rig->cancelReturned.store(true);
                                 }));
                               rig->heldWorkStarted.open();
                               static_cast<void>(task.waitForCancellation(kHandlerBackstop));
                               return mcp::server::CallToolResult::text("cancelled");
                             });
                         });

    server->registerTool(makeToolDefinition(std::string(kStoppingTaskTool)),
                         [rig](const mcp::server::ToolCallContext &call) -> mcp::server::CallToolResult
                         {
                           if (!call.taskCreationAllowed)
                           {
                             return mcp::server::CallToolResult::errorText("the call may not be answered with a task");
                           }
                           return mcp::server::CallToolResult::runAsTask(
                             [rig](mcp::server::ToolTaskContext &) -> mcp::server::CallToolResult
                             {
                               rig->stopperStarted.open();
                               static_cast<void>(rig->stopperGo.waitFor(kHandlerBackstop));
                               rig->runner.load()->stop();
                               rig->stopperReturned.open();
                               return mcp::server::CallToolResult::text("stopped");
                             });
                         });

    server->registerRequestHandler(std::string(kPendingFutureMethod),
                                   [rig](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> std::future<mcp::jsonrpc::Response>
                                   {
                                     std::future<mcp::jsonrpc::Response> pending = rig->pendingAnswer->get_future();
                                     rig->pendingEntered.open();
                                     return pending;
                                   });

    return server;
  };
}

/// A stateless tools/call of @p tool from a peer that declares the tasks extension, so the
/// tool may answer it with a task.
auto makeModernTaskPost(std::int64_t id, std::string_view tool) -> mcp_http::ServerRequest
{
  JsonValue capabilities = JsonValue::object();
  capabilities["extensions"] = JsonValue::object();
  capabilities["extensions"][std::string(mcp::sdk::kExtensionTasksId)] = JsonValue::object();
  JsonValue meta = JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(kModernVersion);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = std::move(capabilities);
  JsonValue params = JsonValue::object();
  params["name"] = std::string(tool);
  params["arguments"] = JsonValue::object();
  params["_meta"] = std::move(meta);

  mcp::jsonrpc::Request call;
  call.id = id;
  call.method = "tools/call";
  call.params = std::move(params);
  mcp_http::ServerRequest request = makePost(mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {call}));
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(kModernVersion));
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpMethod, "tools/call");
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpName, std::string(tool));
  return request;
}

/// Starts the task work of the stateless tool @p tool.
auto startModernTask(const std::string &url, std::int64_t id, std::string_view tool) -> void
{
  const mcp_http::ServerResponse created = execute(url, makeModernTaskPost(id, tool));
  INFO("the task call: " << describe(created));
  REQUIRE(isSuccessFor(created, id));
}

/// A request of @p server to the peer of the session @p sessionId, which never answers it. The 202
/// for notifications/initialized reaches the peer before the server has handled the notification,
/// and a server sends no request before that: the call waits until the session operates.
auto sendUnansweredRequest(mcp::server::Server &server, const std::string &sessionId) -> std::shared_future<mcp::jsonrpc::Response>
{
  const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + kMustHappen;
  while (server.session()->state() != mcp::lifecycle::session::SessionState::kOperating)
  {
    REQUIRE(std::chrono::steady_clock::now() < deadline);
    std::this_thread::yield();
  }
  mcp::jsonrpc::RequestContext context;
  context.sessionId = sessionId;
  mcp::jsonrpc::Request request;
  request.id = std::string("unanswered");
  request.method = std::string(kUnansweredMethod);
  request.params = JsonValue::object();
  return server.sendRequest(context, std::move(request)).share();
}

/// True when a listener can bind @p port: no server listens on it any more.
auto portRebindable(std::uint16_t port) -> bool
{
  mcp_http::HttpServerOptions options;
  options.endpoint.bindAddress = "127.0.0.1";
  options.endpoint.bindLocalhostOnly = true;
  options.endpoint.port = port;
  mcp_http::HttpServerRuntime probe(options);
  try
  {
    probe.start();
  }
  catch (const std::runtime_error &)
  {
    return false;
  }
  probe.stop();
  return true;
}

/// What a stop() found done when it returned.
struct StopEffects
{
  bool cancelReturned = false;
  bool outboundEnded = false;
  bool portReleased = false;
};

auto observeEffects(const ConcurrentStopRig &rig, const std::shared_future<mcp::jsonrpc::Response> &outbound, std::uint16_t port) -> StopEffects
{
  StopEffects effects;
  effects.cancelReturned = rig.cancelReturned.load();
  effects.outboundEnded = outbound.wait_for(std::chrono::milliseconds {0}) == std::future_status::ready;
  effects.portReleased = portRebindable(port);
  return effects;
}

/// A session runner on @p runtime whose deferred requests end after @p deferredRequestTimeout.
auto makeConcurrentStopRunnerOptions(const std::shared_ptr<mcp::runtime::Runtime> &runtime, std::chrono::milliseconds deferredRequestTimeout)
  -> mcp::server::StreamableHttpServerRunnerOptions
{
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(true);
  options.transportOptions.http.workerThreadCount = 0;
  options.transportOptions.http.deferredRequestTimeout = deferredRequestTimeout;
  options.runtime = runtime;
  return options;
}

/// A runtime that runs the task works and the cancel callback of a case at the same time.
auto makeConcurrentStopRuntime() -> std::shared_ptr<mcp::runtime::Runtime>
{
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = 2;
  options.handlerThreads = 6;
  options.blockingThreads = 2;
  return mcp::runtime::Runtime::create(options);
}

}  // namespace

TEST_CASE(
  "http runner: a stop() from another thread while the first stop() is in progress returns once the run has ended: no outbound request pending, every task cancel "
  "callback returned, the port released",
  "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeConcurrentStopRuntime();
  const auto rig = std::make_shared<ConcurrentStopRig>();
  mcp::server::StreamableHttpServerRunner runner(makeConcurrentStopFactory(rig, runtime), makeConcurrentStopRunnerOptions(runtime, kMustHappen));
  rig->runner.store(&runner);
  runner.start();
  const ReleaseConcurrentStopRig release(rig);
  const std::string url = endpointUrl(runner);
  const std::uint16_t port = runner.localPort();

  // A session whose server has a request to the peer in flight, and a stateless task whose
  // cancel callback holds the first stop() until the case releases it.
  const std::string sessionId = initializeSession(url);
  const std::shared_ptr<mcp::server::Server> sessionServer = rig->lockFirstServer();
  REQUIRE(sessionServer != nullptr);
  const std::shared_future<mcp::jsonrpc::Response> outbound = sendUnansweredRequest(*sessionServer, sessionId);
  startModernTask(url, 2, kCancelHeldTool);
  REQUIRE(rig->heldWorkStarted.waitFor(kMustHappen));
  REQUIRE(outbound.wait_for(std::chrono::milliseconds {0}) == std::future_status::timeout);

  Gate firstReturned;
  std::thread first(
    [&runner, &firstReturned]() -> void
    {
      runner.stop();
      firstReturned.open();
    });
  REQUIRE(rig->cancelEntered.waitFor(kMustHappen));

  Gate secondReturned;
  StopEffects atSecondReturn;
  std::thread second(
    [&runner, &secondReturned, &atSecondReturn, &rig, &outbound, port]() -> void
    {
      runner.stop();
      atSecondReturn = observeEffects(*rig, outbound, port);
      secondReturned.open();
    });
  const bool secondReturnedWhileHeld = secondReturned.waitFor(kEarlyReturnWindow);
  rig->cancelRelease.open();
  if (!firstReturned.waitFor(kMustHappen) || !secondReturned.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("a stop() did not return after the task's cancel callback returned");
  }
  first.join();
  second.join();

  CHECK_FALSE(secondReturnedWhileHeld);
  CHECK(atSecondReturn.cancelReturned);
  CHECK(atSecondReturn.outboundEnded);
  CHECK(atSecondReturn.portReleased);
  CHECK_FALSE(runner.isRunning());
}

TEST_CASE("http runner: destroying the runner on another thread while a stop() is in progress returns once that stop has ended the run", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeConcurrentStopRuntime();
  const auto rig = std::make_shared<ConcurrentStopRig>();
  auto owned = std::make_unique<mcp::server::StreamableHttpServerRunner>(makeConcurrentStopFactory(rig, runtime), makeConcurrentStopRunnerOptions(runtime, kMustHappen));
  mcp::server::StreamableHttpServerRunner *const runner = owned.get();
  rig->runner.store(runner);
  runner->start();
  const ReleaseConcurrentStopRig release(rig);
  const std::string url = endpointUrl(*runner);
  const std::uint16_t port = runner->localPort();

  const std::string sessionId = initializeSession(url);
  const std::shared_ptr<mcp::server::Server> sessionServer = rig->lockFirstServer();
  REQUIRE(sessionServer != nullptr);
  const std::shared_future<mcp::jsonrpc::Response> outbound = sendUnansweredRequest(*sessionServer, sessionId);
  startModernTask(url, 2, kCancelHeldTool);
  REQUIRE(rig->heldWorkStarted.waitFor(kMustHappen));

  Gate firstReturned;
  std::thread first(
    [runner, &firstReturned]() -> void
    {
      runner->stop();
      firstReturned.open();
    });
  REQUIRE(rig->cancelEntered.waitFor(kMustHappen));

  Gate destroyed;
  StopEffects atDestruction;
  std::thread destroyer(
    [&owned, &destroyed, &atDestruction, &rig, &outbound, port]() -> void
    {
      owned.reset();
      atDestruction = observeEffects(*rig, outbound, port);
      destroyed.open();
    });
  if (destroyed.waitFor(kEarlyReturnWindow))
  {
    // The stop() in progress still uses the runner's state, which the destruction let go.
    cm_support::failAndAbandon("the runner's destructor returned while another stop() of the runner was in progress");
  }
  rig->cancelRelease.open();
  if (!firstReturned.waitFor(kMustHappen) || !destroyed.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the stop() or the destruction did not return after the task's cancel callback returned");
  }
  first.join();
  destroyer.join();

  CHECK(atDestruction.cancelReturned);
  CHECK(atDestruction.outboundEnded);
  CHECK(atDestruction.portReleased);
}

TEST_CASE("http runner: a stop() from another thread while a task work's stop() is in progress returns once the run has ended", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeConcurrentStopRuntime();
  const auto rig = std::make_shared<ConcurrentStopRig>();
  mcp::server::StreamableHttpServerRunner runner(makeConcurrentStopFactory(rig, runtime), makeConcurrentStopRunnerOptions(runtime, kMustHappen));
  rig->runner.store(&runner);
  runner.start();
  const ReleaseConcurrentStopRig release(rig);
  const std::string url = endpointUrl(runner);
  const std::uint16_t port = runner.localPort();

  startModernTask(url, 2, kCancelHeldTool);
  REQUIRE(rig->heldWorkStarted.waitFor(kMustHappen));
  startModernTask(url, 3, kStoppingTaskTool);
  REQUIRE(rig->stopperStarted.waitFor(kMustHappen));

  // The task work stops the runner; its stop() is held in the other task's cancel callback.
  rig->stopperGo.open();
  REQUIRE(rig->cancelEntered.waitFor(kMustHappen));

  Gate outsideReturned;
  StopEffects atOutsideReturn;
  std::thread outside(
    [&runner, &outsideReturned, &atOutsideReturn, &rig, port]() -> void
    {
      runner.stop();
      atOutsideReturn.cancelReturned = rig->cancelReturned.load();
      atOutsideReturn.portReleased = portRebindable(port);
      outsideReturned.open();
    });
  const bool outsideReturnedWhileHeld = outsideReturned.waitFor(kEarlyReturnWindow);
  rig->cancelRelease.open();
  if (!rig->stopperReturned.waitFor(kMustHappen) || !outsideReturned.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("a stop() did not return after the task's cancel callback returned");
  }
  outside.join();

  CHECK_FALSE(outsideReturnedWhileHeld);
  CHECK(atOutsideReturn.cancelReturned);
  CHECK(atOutsideReturn.portReleased);
  CHECK_FALSE(runner.isRunning());
}

TEST_CASE("http runner: stop() does not wait for the answer of a legacy handler whose future is pending, and the peer gets an error answer at once", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeConcurrentStopRuntime();
  const auto rig = std::make_shared<ConcurrentStopRig>();
  mcp::server::StreamableHttpServerRunner runner(makeConcurrentStopFactory(rig, runtime), makeConcurrentStopRunnerOptions(runtime, kPendingFutureDeadline));
  rig->runner.store(&runner);
  runner.start();
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);

  const std::string body = R"({"jsonrpc":"2.0","id":4,"method":")" + std::string(kPendingFutureMethod) + R"(","params":{}})";
  Exchange pending(url, makePost(body, sessionId));
  REQUIRE(rig->pendingEntered.waitFor(kMustHappen));

  const auto started = std::chrono::steady_clock::now();
  runner.stop();
  const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
  rig->pendingAnswer->set_value(mcp::jsonrpc::Response {mcp::jsonrpc::SuccessResponse {}});

  REQUIRE(pending.waitFor(kMustHappen));
  const mcp_http::ServerResponse response = pending.get();
  INFO("stop() took " << took.count() << " ms; the pending request: " << describe(response));
  CHECK(took < kMustHappen);
  CHECK(isAnswerFor(response, 4));
  CHECK(isErrorResponse(response));
}

// ---- stop() made inside the work of the runner's servers -------------------------

namespace
{

constexpr std::string_view kFirstStopperTool = "first-stopper";
constexpr std::string_view kSecondStopperTool = "second-stopper";
/// Ends the wait for the answer of a request whose own handler stopped the runner.
constexpr auto kInsideStopDeferredDeadline = std::chrono::milliseconds {1000};

/// The runner the tools of makeInsideStopFactory stop, and the order of their stop()
/// calls: the first stopper calls stop() once the case opens firstGo; the second stopper
/// calls it once a stop() is under way (isRunning() is false), so its call finds that
/// stop in progress. The second stopper is a tool, kDropperTool (which destroys the runner
/// instead) or, once factoryStops is set, the next call of the server factory.
struct InsideStopRig
{
  std::atomic<mcp::server::StreamableHttpServerRunner *> runner {nullptr};
  Gate firstEntered;
  Gate secondEntered;
  Gate firstGo;
  Gate firstStopReturned;
  Gate secondStopReturned;
  /// Whether a stop() was under way when the second stopper called stop().
  std::atomic<bool> secondFoundStopUnderWay {false};
  /// Whether the second stopper's stop() had returned when the first stopper's returned.
  std::atomic<bool> secondReturnedBeforeFirst {false};
  /// The next call of the server factory is the second stopper.
  std::atomic<bool> factoryStops {false};

  std::mutex mutex;
  /// The runner's only owner in the cases where kDropperTool destroys it.
  std::unique_ptr<mcp::server::StreamableHttpServerRunner> owner;

  /// Waits (at most kMustHappen) until a stop() of the runner is under way.
  [[nodiscard]] auto awaitStopUnderWay() const -> bool
  {
    const auto deadline = std::chrono::steady_clock::now() + kMustHappen;
    while (runner.load()->isRunning())
    {
      if (std::chrono::steady_clock::now() >= deadline)
      {
        return false;
      }
      std::this_thread::yield();
    }
    return true;
  }

  /// Destroys the runner that owner holds, if it still holds one.
  auto dropOwner() -> void
  {
    std::unique_ptr<mcp::server::StreamableHttpServerRunner> dropped;
    {
      const std::scoped_lock lock(mutex);
      dropped = std::move(owner);
    }
    dropped.reset();
  }

  /// The work of the second stopper: stop() once a stop() is under way.
  auto stopSecond() -> void
  {
    secondEntered.open();
    secondFoundStopUnderWay.store(awaitStopUnderWay());
    runner.load()->stop();
    secondStopReturned.open();
  }
};

constexpr std::string_view kDropperTool = "dropper";

/// Opens firstGo, so a case that fails half way still lets the first stopper go on.
/// Declare it after the runner.
class ReleaseInsideStopRig
{
public:
  explicit ReleaseInsideStopRig(std::shared_ptr<InsideStopRig> rig)
    : rig_(std::move(rig))
  {
  }

  ~ReleaseInsideStopRig()
  {
    rig_->firstGo.open();
    rig_->dropOwner();
  }

  ReleaseInsideStopRig(const ReleaseInsideStopRig &) = delete;
  ReleaseInsideStopRig(ReleaseInsideStopRig &&) = delete;
  auto operator=(const ReleaseInsideStopRig &) -> ReleaseInsideStopRig & = delete;
  auto operator=(ReleaseInsideStopRig &&) -> ReleaseInsideStopRig & = delete;

private:
  std::shared_ptr<InsideStopRig> rig_;
};

/// What runs the stoppers: the tool handler, or the task work of a task tool
/// (taskSupport "required").
enum class StopperWork : std::uint8_t
{
  kToolHandler,
  kTaskWork,
};

/// A runtime that runs both stoppers at the same time.
auto makeInsideStopRuntime() -> std::shared_ptr<mcp::runtime::Runtime>
{
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = 2;
  options.handlerThreads = 6;
  options.blockingThreads = 2;
  return mcp::runtime::Runtime::create(options);
}

auto makeInsideStopRunnerOptions(const std::shared_ptr<mcp::runtime::Runtime> &runtime, std::chrono::milliseconds deferredRequestTimeout)
  -> mcp::server::StreamableHttpServerRunnerOptions
{
  mcp::server::StreamableHttpServerRunnerOptions options = makeClosingRunnerOptions(runtime);
  options.transportOptions.http.deferredRequestTimeout = deferredRequestTimeout;
  return options;
}

/// Servers on @p runtime with kFirstStopperTool and kSecondStopperTool, run by @p work.
auto makeInsideStopFactory(const std::shared_ptr<InsideStopRig> &rig, const std::shared_ptr<mcp::runtime::Runtime> &runtime, StopperWork work) -> mcp::server::ServerFactory
{
  return [rig, runtime, work]() -> std::shared_ptr<mcp::server::Server>
  {
    if (rig->factoryStops.exchange(false))
    {
      rig->stopSecond();
    }

    mcp::lifecycle::session::TasksCapability tasks;
    tasks.toolsCall = true;
    mcp::server::ServerConfiguration configuration;
    configuration.runtime = runtime;
    configuration.capabilities =
      mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, tasks, std::nullopt);
    auto server = mcp::server::Server::create(std::move(configuration));

    const auto define = [work](std::string_view name) -> mcp::server::ToolDefinition
    {
      mcp::server::ToolDefinition definition = makeToolDefinition(std::string(name));
      if (work == StopperWork::kTaskWork)
      {
        definition.execution = JsonValue::object();
        (*definition.execution)["taskSupport"] = "required";
      }
      return definition;
    };

    server->registerTool(define(kFirstStopperTool),
                         [rig](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           rig->firstEntered.open();
                           static_cast<void>(rig->firstGo.waitFor(kMustHappen));
                           rig->runner.load()->stop();
                           rig->secondReturnedBeforeFirst.store(rig->secondStopReturned.waitFor(std::chrono::milliseconds {0}));
                           rig->firstStopReturned.open();
                           return mcp::server::CallToolResult::text("first stopped");
                         });

    server->registerTool(define(kSecondStopperTool),
                         [rig](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           rig->stopSecond();
                           return mcp::server::CallToolResult::text("second stopped");
                         });

    server->registerTool(define(kDropperTool),
                         [rig](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           rig->secondEntered.open();
                           rig->secondFoundStopUnderWay.store(rig->awaitStopUnderWay());
                           rig->dropOwner();
                           rig->secondStopReturned.open();
                           return mcp::server::CallToolResult::text("dropped");
                         });
    return server;
  };
}

}  // namespace

TEST_CASE("http runner: the task works of two sessions that each call stop() both return, the second stop() at once", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeInsideStopRuntime();
  const auto rig = std::make_shared<InsideStopRig>();
  mcp::server::StreamableHttpServerRunner runner(makeInsideStopFactory(rig, runtime, StopperWork::kTaskWork), makeInsideStopRunnerOptions(runtime, kInsideStopDeferredDeadline));
  rig->runner.store(&runner);
  runner.start();
  const ReleaseInsideStopRig release(rig);
  const std::string url = endpointUrl(runner);
  const std::uint16_t port = runner.localPort();
  const std::string first = initializeSession(url);
  const std::string second = initializeSession(url);
  startTaskWork(url, first, 2, kFirstStopperTool);
  startTaskWork(url, second, 3, kSecondStopperTool);
  REQUIRE(rig->firstEntered.waitFor(kMustHappen));
  REQUIRE(rig->secondEntered.waitFor(kMustHappen));

  // The first task work stops the runner. That stop waits for the second task work,
  // whose stop() comes while the first one is in progress.
  rig->firstGo.open();
  if (!rig->firstStopReturned.waitFor(kMustHappen) || !rig->secondStopReturned.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the stop() calls made by the task works of two sessions did not both return");
  }
  CHECK(rig->secondFoundStopUnderWay.load());
  CHECK(rig->secondReturnedBeforeFirst.load());
  // The run has ended: no thread waits in a stop() and the port is released.
  CHECK_FALSE(runner.isRunning());
  CHECK(portRebindable(port));
}

TEST_CASE("http runner: the tool handlers of two sessions that each call stop() both return, and each client gets one answer", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeInsideStopRuntime();
  const auto rig = std::make_shared<InsideStopRig>();
  mcp::server::StreamableHttpServerRunner runner(makeInsideStopFactory(rig, runtime, StopperWork::kToolHandler), makeInsideStopRunnerOptions(runtime, kInsideStopDeferredDeadline));
  rig->runner.store(&runner);
  runner.start();
  const ReleaseInsideStopRig release(rig);
  const std::string url = endpointUrl(runner);
  const std::uint16_t port = runner.localPort();
  const std::string firstSession = initializeSession(url);
  const std::string secondSession = initializeSession(url);
  Exchange firstCall(url, makePost(makeToolCallJson(2, kFirstStopperTool), firstSession));
  Exchange secondCall(url, makePost(makeToolCallJson(3, kSecondStopperTool), secondSession));
  REQUIRE(rig->firstEntered.waitFor(kMustHappen));
  REQUIRE(rig->secondEntered.waitFor(kMustHappen));

  // The first handler stops the runner. That stop waits for the second handler, whose
  // stop() comes while the first one is in progress.
  rig->firstGo.open();
  if (!rig->firstStopReturned.waitFor(kMustHappen) || !rig->secondStopReturned.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the stop() calls made by the tool handlers of two sessions did not both return");
  }
  CHECK(rig->secondFoundStopUnderWay.load());
  CHECK(rig->secondReturnedBeforeFirst.load());

  // The second handler's answer reaches its client. The first handler's own request is
  // answered by its deadline: the stop() that handler made waits for that answer.
  REQUIRE(firstCall.waitFor(kMustHappen));
  REQUIRE(secondCall.waitFor(kMustHappen));
  const mcp_http::ServerResponse firstResponse = firstCall.get();
  const mcp_http::ServerResponse secondResponse = secondCall.get();
  INFO("first: " << describe(firstResponse) << "; second: " << describe(secondResponse));
  CHECK(isSuccessFor(secondResponse, 3));
  CHECK(secondResponse.body.find("second stopped") != std::string::npos);
  CHECK(firstResponse.statusCode == 503);
  CHECK(firstResponse.body == "Request processing timed out.");
  CHECK_FALSE(runner.isRunning());
  CHECK(portRebindable(port));
}

TEST_CASE("http runner: a tool handler's stop() and the stop() the server factory makes for another session's initialize both return, and the run ends", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeInsideStopRuntime();
  const auto rig = std::make_shared<InsideStopRig>();
  mcp::server::StreamableHttpServerRunner runner(makeInsideStopFactory(rig, runtime, StopperWork::kToolHandler), makeInsideStopRunnerOptions(runtime, kInsideStopDeferredDeadline));
  rig->runner.store(&runner);
  runner.start();
  const ReleaseInsideStopRig release(rig);
  const std::string url = endpointUrl(runner);
  const std::uint16_t port = runner.localPort();
  const std::string firstSession = initializeSession(url);

  // The factory call for the second session's initialize waits, on that request's HTTP
  // frame, until a stop() is under way, and then stops the runner too.
  rig->factoryStops.store(true);
  Exchange secondInitialize(url, makePost(makeInitializeJson(5)));
  REQUIRE(rig->secondEntered.waitFor(kMustHappen));
  Exchange firstCall(url, makePost(makeToolCallJson(2, kFirstStopperTool), firstSession));
  REQUIRE(rig->firstEntered.waitFor(kMustHappen));

  rig->firstGo.open();
  if (!rig->firstStopReturned.waitFor(kMustHappen) || !rig->secondStopReturned.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the stop() calls made by a tool handler and by the server factory did not both return");
  }
  CHECK(rig->secondFoundStopUnderWay.load());
  CHECK(rig->secondReturnedBeforeFirst.load());

  REQUIRE(firstCall.waitFor(kMustHappen));
  REQUIRE(secondInitialize.waitFor(kMustHappen));
  CHECK_FALSE(runner.isRunning());
  CHECK(portRebindable(port));
}

TEST_CASE("http runner: a tool handler that destroys the runner while another session's tool handler stops it returns, and each client gets one answer", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeInsideStopRuntime();
  const auto rig = std::make_shared<InsideStopRig>();
  rig->owner = std::make_unique<mcp::server::StreamableHttpServerRunner>(makeInsideStopFactory(rig, runtime, StopperWork::kToolHandler),
                                                                         makeInsideStopRunnerOptions(runtime, kInsideStopDeferredDeadline));
  mcp::server::StreamableHttpServerRunner *const runner = rig->owner.get();
  rig->runner.store(runner);
  runner->start();
  const ReleaseInsideStopRig release(rig);
  const std::string url = endpointUrl(*runner);
  const std::uint16_t port = runner->localPort();
  const std::string firstSession = initializeSession(url);
  const std::string secondSession = initializeSession(url);
  Exchange firstCall(url, makePost(makeToolCallJson(2, kFirstStopperTool), firstSession));
  Exchange dropCall(url, makePost(makeToolCallJson(3, kDropperTool), secondSession));
  REQUIRE(rig->firstEntered.waitFor(kMustHappen));
  REQUIRE(rig->secondEntered.waitFor(kMustHappen));

  // The first handler stops the runner; that stop waits for the second handler, which
  // destroys the runner while the stop is in progress.
  rig->firstGo.open();
  if (!rig->firstStopReturned.waitFor(kMustHappen) || !rig->secondStopReturned.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("a tool handler's stop() and another session's tool handler that destroyed the runner did not both return");
  }
  CHECK(rig->secondFoundStopUnderWay.load());

  REQUIRE(firstCall.waitFor(kMustHappen));
  REQUIRE(dropCall.waitFor(kMustHappen));
  const mcp_http::ServerResponse firstResponse = firstCall.get();
  const mcp_http::ServerResponse dropResponse = dropCall.get();
  INFO("first: " << describe(firstResponse) << "; drop: " << describe(dropResponse));
  CHECK(isSuccessFor(dropResponse, 3));
  CHECK(dropResponse.body.find("dropped") != std::string::npos);
  CHECK(firstResponse.statusCode == 503);
  CHECK(portRebindable(port));
}

TEST_CASE("http runner: an external stop() that a tool handler's stop() comes during returns once that handler returned, and the client gets the tool's result",
          "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeInsideStopRuntime();
  const auto rig = std::make_shared<InsideStopRig>();
  // No deadline answers the request: only the handler's answer ends the wait for it.
  mcp::server::StreamableHttpServerRunner runner(makeInsideStopFactory(rig, runtime, StopperWork::kToolHandler),
                                                 makeInsideStopRunnerOptions(runtime, std::chrono::milliseconds {0}));
  rig->runner.store(&runner);
  runner.start();
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);
  Exchange call(url, makePost(makeToolCallJson(2, kSecondStopperTool), sessionId));
  REQUIRE(rig->secondEntered.waitFor(kMustHappen));

  // The external stop() is the first; the handler's stop() comes while it is in progress.
  std::atomic<bool> handlerStopReturnedFirst {false};
  if (!cm_support::completesWithin(kMustHappen,
                                   [&runner, &handlerStopReturnedFirst, rig]() -> void
                                   {
                                     runner.stop();
                                     handlerStopReturnedFirst.store(rig->secondStopReturned.waitFor(std::chrono::milliseconds {0}));
                                   }))
  {
    cm_support::failAndAbandon("an external stop() that a tool handler's stop() came during did not return");
  }
  CHECK(rig->secondFoundStopUnderWay.load());
  CHECK(handlerStopReturnedFirst.load());

  REQUIRE(call.waitFor(kMustHappen));
  const mcp_http::ServerResponse response = call.get();
  INFO("the tool call: " << describe(response));
  CHECK(isSuccessFor(response, 2));
  CHECK(response.body.find("second stopped") != std::string::npos);
}

// ---- Thread budget ------------------------------------------------------------------

namespace
{

/// Waits until a task posted to @p executor has run.
auto runOnce(const boost::asio::any_io_executor &executor) -> void
{
  const auto ran = std::make_shared<std::promise<void>>();
  std::future<void> done = ran->get_future();
  boost::asio::post(executor, [ran]() -> void { ran->set_value(); });
  REQUIRE(done.wait_for(kMustHappen) == std::future_status::ready);
}

/// A runtime whose threads all exist: each of its executors has run a task.
auto makeBudgetRuntime() -> std::shared_ptr<mcp::runtime::Runtime>
{
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = 2;
  options.handlerThreads = 2;
  options.blockingThreads = 2;
  std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(options);
  runOnce(runtime->ioExecutor());
  runOnce(runtime->handlerExecutor());
  runOnce(runtime->blockingExecutor());
  return runtime;
}

/// Holds every thread of runtime::Runtime::shared() until destroyed: each of its
/// executors gets more waiting tasks than it has threads, so work posted there
/// later does not run before the case ends. A case that completes while it is
/// held used no thread of the shared runtime, whether or not an earlier case
/// created that runtime.
class SharedRuntimeHeld
{
public:
  SharedRuntimeHeld()
  {
    const std::shared_ptr<mcp::runtime::Runtime> shared = mcp::runtime::Runtime::shared();
    const std::size_t waiters = 2 * static_cast<std::size_t>(std::max(std::thread::hardware_concurrency(), 1U)) + mcp::runtime::RuntimeOptions::kDefaultBlockingThreads;
    for (const boost::asio::any_io_executor &executor : {shared->ioExecutor(), shared->handlerExecutor(), shared->blockingExecutor()})
    {
      for (std::size_t index = 0; index < waiters; ++index)
      {
        boost::asio::post(executor, [release = release_]() -> void { static_cast<void>(release->waitFor(kHandlerBackstop)); });
      }
    }
  }

  ~SharedRuntimeHeld() { release_->open(); }

  SharedRuntimeHeld(const SharedRuntimeHeld &) = delete;
  SharedRuntimeHeld(SharedRuntimeHeld &&) = delete;
  auto operator=(const SharedRuntimeHeld &) -> SharedRuntimeHeld & = delete;
  auto operator=(SharedRuntimeHeld &&) -> SharedRuntimeHeld & = delete;

private:
  std::shared_ptr<Gate> release_ = std::make_shared<Gate>();
};

/// Creates, starts and uses one runner on @p runtime - a session, one request,
/// task work, and the session's DELETE while that work runs - and destroys it
/// once the closed session's server is gone; @p observe runs after each step.
auto useOneRunner(const std::shared_ptr<mcp::runtime::Runtime> &runtime, const std::function<void(std::string_view step)> &observe) -> void
{
  const auto rig = std::make_shared<ClosingRig>();
  auto runner = std::make_unique<mcp::server::StreamableHttpServerRunner>(makeClosingFactory(rig, runtime), makeClosingRunnerOptions(runtime));
  const ReleaseClosingRig release(rig);
  observe("created");
  runner->start();
  observe("started");
  const std::string url = endpointUrl(*runner);
  const std::string sessionId = initializeSession(url);
  REQUIRE(isSuccessFor(execute(url, makePost(makePingJson(2), sessionId)), 2));
  observe("answered a request");
  startTaskWork(url, sessionId, 3, kHeldTaskTool);
  REQUIRE(rig->waitFor(&ClosingRig::workStarted, 1));
  observe("started task work");
  REQUIRE(execute(url, makeDelete(sessionId)).statusCode == kHttpNoContent);
  observe("deleted its session while the task work runs");
  rig->heldRelease.open();
  REQUIRE(rig->waitFor(&ClosingRig::workFinished, 1));
  REQUIRE(rig->waitFor(&ClosingRig::liveServers, 0));
  observe("let go of the closed session's server once its task work ended");
  runner.reset();
  observe("destroyed");
}

}  // namespace

TEST_CASE("http runner: 20 runners created, started, used and destroyed on one runtime leave the process thread count unchanged", "[concurrency][gap]")
{
  if (cm_support::processThreadCount() < 0)
  {
    SKIP("the thread count of the process is not measured on this platform");
  }

  const SharedRuntimeHeld sharedRuntimeHeld;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeBudgetRuntime();
  const long before = cm_support::processThreadCountOnceSettled();

  constexpr int kRunners = 20;
  std::vector<std::string> changes;
  for (int index = 1; index <= kRunners; ++index)
  {
    useOneRunner(runtime,
                 [&changes, before, index](std::string_view step) -> void
                 {
                   const long count = cm_support::processThreadCount();
                   if (count != before)
                   {
                     changes.push_back("runner " + std::to_string(index) + " " + std::string(step) + ": " + std::to_string(count - before) + " threads");
                   }
                 });
  }

  std::string report;
  for (const std::string &change : changes)
  {
    report += change + "\n";
  }
  INFO("thread count changes against " << before << ":\n" << report);
  CHECK(changes.empty());
}

TEST_CASE("http runner: a started idle runner adds no thread to a running runtime", "[concurrency][gap]")
{
  if (cm_support::processThreadCount() < 0)
  {
    SKIP("the thread count of the process is not measured on this platform");
  }

  const SharedRuntimeHeld sharedRuntimeHeld;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeBudgetRuntime();
  const long before = cm_support::processThreadCountOnceSettled();

  const auto rig = std::make_shared<ClosingRig>();
  mcp::server::StreamableHttpServerRunner runner(makeClosingFactory(rig, runtime), makeClosingRunnerOptions(runtime));
  runner.start();
  INFO("threads before: " << before << ", with the started runner: " << cm_support::processThreadCount());
  CHECK(cm_support::processThreadCount() == before);
  runner.stop();
  CHECK(cm_support::processThreadCount() == before);
}

// ---- stop() from application code the transport calls, start() during a stop, a dead runtime -----

namespace
{

constexpr std::string_view kAppHeldTool = "app-held";
constexpr std::string_view kAppStarterTool = "app-starter";
constexpr std::string_view kAppPendingMethod = "test/app-pending-future";
constexpr std::string_view kThrowingRoutePath = "/mcp/throwing-route";
constexpr std::string_view kThrowingRouteMessage = "the route handler failed";
constexpr std::string_view kDeferredTimeoutReport = "Deferred request was not resumed before deferredRequestTimeout";

/// What the servers of makeAppStopFactory and the error reporter of a case share with it.
struct AppStopRig
{
  std::atomic<mcp::server::StreamableHttpServerRunner *> runner {nullptr};
  /// kAppHeldTool calls entered so far; each waits for heldRelease.
  std::atomic<int> heldEntered {0};
  Gate heldRelease;
  /// The next factory call waits for factoryRelease.
  std::atomic<bool> blockFactory {false};
  Gate factoryEntered;
  Gate factoryRelease;
  /// kAppPendingMethod calls entered so far; each returns the future of a promise kept here.
  std::atomic<int> pendingEntered {0};
  std::mutex mutex;
  std::vector<std::shared_ptr<std::promise<mcp::jsonrpc::Response>>> pendingAnswers;
  /// kAppStarterTool: whether its start() threw std::logic_error, and whether a stop() was under
  /// way when it called start().
  Gate starterEntered;
  std::atomic<bool> starterFoundStopUnderWay {false};
  std::atomic<bool> starterStartRefused {false};
  Gate starterReturned;
  /// The error reporter's stop().
  std::atomic<bool> reporterStops {false};
  Gate reporterEntered;
  std::atomic<bool> reporterFoundStopUnderWay {false};
  Gate reporterStopReturned;

  /// Waits (at most kMustHappen) until @p counter reached @p count.
  [[nodiscard]] static auto awaitCount(const std::atomic<int> &counter, int count) -> bool
  {
    const auto deadline = std::chrono::steady_clock::now() + kMustHappen;
    while (counter.load() < count)
    {
      if (std::chrono::steady_clock::now() >= deadline)
      {
        return false;
      }
      std::this_thread::yield();
    }
    return true;
  }

  /// Waits (at most kMustHappen) until a stop() of the runner is under way.
  [[nodiscard]] auto awaitStopUnderWay() const -> bool
  {
    const auto deadline = std::chrono::steady_clock::now() + kMustHappen;
    while (runner.load()->isRunning())
    {
      if (std::chrono::steady_clock::now() >= deadline)
      {
        return false;
      }
      std::this_thread::yield();
    }
    return true;
  }

  /// The error reporter's work, once: stop() as soon as a stop() is under way.
  auto stopFromReporter() -> void
  {
    if (!reporterStops.exchange(false))
    {
      return;
    }
    reporterFoundStopUnderWay.store(awaitStopUnderWay());
    reporterEntered.open();
    runner.load()->stop();
    reporterStopReturned.open();
  }

  auto answerPending() -> void
  {
    std::vector<std::shared_ptr<std::promise<mcp::jsonrpc::Response>>> answers;
    {
      const std::scoped_lock lock(mutex);
      answers.swap(pendingAnswers);
    }
    for (const auto &answer : answers)
    {
      answer->set_value(mcp::jsonrpc::Response {mcp::jsonrpc::SuccessResponse {}});
    }
  }
};

/// Releases every wait of the rig, so a case that fails half way still lets the runner stop.
/// Declare it after the runner.
class ReleaseAppStopRig
{
public:
  explicit ReleaseAppStopRig(std::shared_ptr<AppStopRig> rig)
    : rig_(std::move(rig))
  {
  }

  ~ReleaseAppStopRig()
  {
    rig_->heldRelease.open();
    rig_->factoryRelease.open();
    rig_->answerPending();
  }

  ReleaseAppStopRig(const ReleaseAppStopRig &) = delete;
  ReleaseAppStopRig(ReleaseAppStopRig &&) = delete;
  auto operator=(const ReleaseAppStopRig &) -> ReleaseAppStopRig & = delete;
  auto operator=(ReleaseAppStopRig &&) -> ReleaseAppStopRig & = delete;

private:
  std::shared_ptr<AppStopRig> rig_;
};

/// Servers on @p runtime with kAppHeldTool, kAppStarterTool and the legacy kAppPendingMethod.
auto makeAppStopFactory(const std::shared_ptr<AppStopRig> &rig, const std::shared_ptr<mcp::runtime::Runtime> &runtime) -> mcp::server::ServerFactory
{
  return [rig, runtime]() -> std::shared_ptr<mcp::server::Server>
  {
    if (rig->blockFactory.exchange(false))
    {
      rig->factoryEntered.open();
      static_cast<void>(rig->factoryRelease.waitFor(kHandlerBackstop));
    }
    mcp::server::ServerConfiguration configuration;
    configuration.runtime = runtime;
    configuration.capabilities =
      mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
    auto server = mcp::server::Server::create(std::move(configuration));
    server->registerTool(makeToolDefinition(std::string(kAppHeldTool)),
                         [rig](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           rig->heldEntered.fetch_add(1);
                           static_cast<void>(rig->heldRelease.waitFor(kHandlerBackstop));
                           return mcp::server::CallToolResult::text("held");
                         });
    server->registerTool(makeToolDefinition(std::string(kAppStarterTool)),
                         [rig](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           rig->starterEntered.open();
                           rig->starterFoundStopUnderWay.store(rig->awaitStopUnderWay());
                           try
                           {
                             rig->runner.load()->start();
                           }
                           catch (const std::logic_error &)
                           {
                             rig->starterStartRefused.store(true);
                           }
                           rig->starterReturned.open();
                           return mcp::server::CallToolResult::text("started");
                         });
    server->registerRequestHandler(std::string(kAppPendingMethod),
                                   [rig](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> std::future<mcp::jsonrpc::Response>
                                   {
                                     const auto answer = std::make_shared<std::promise<mcp::jsonrpc::Response>>();
                                     std::future<mcp::jsonrpc::Response> pending = answer->get_future();
                                     {
                                       const std::scoped_lock lock(rig->mutex);
                                       rig->pendingAnswers.push_back(answer);
                                     }
                                     rig->pendingEntered.fetch_add(1);
                                     return pending;
                                   });
    return server;
  };
}

auto makeAppStopRuntime(std::size_t ioThreads) -> std::shared_ptr<mcp::runtime::Runtime>
{
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = ioThreads;
  options.handlerThreads = 6;
  options.blockingThreads = 2;
  return mcp::runtime::Runtime::create(options);
}

/// Session runner options on @p runtime whose error reporter hands every report to @p rig: a
/// report of the throwing route or of a deferred request's timeout makes it stop the runner.
auto makeAppStopRunnerOptions(const std::shared_ptr<mcp::runtime::Runtime> &runtime, const std::shared_ptr<AppStopRig> &rig, std::chrono::milliseconds deferredRequestTimeout)
  -> mcp::server::StreamableHttpServerRunnerOptions
{
  mcp::server::StreamableHttpServerRunnerOptions options = makeClosingRunnerOptions(runtime);
  options.transportOptions.http.deferredRequestTimeout = deferredRequestTimeout;
  mcp_http::HttpRoute route;
  route.path = std::string(kThrowingRoutePath);
  route.servedBeforeAuthorization = true;
  route.handler = [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse { throw std::runtime_error(std::string(kThrowingRouteMessage)); };
  options.routes.push_back(std::move(route));
  options.transportOptions.http.errorReporter = [rig](const mcp::sdk::ErrorEvent &event) -> void
  {
    const std::string_view message = event.message();
    if (message.find(kThrowingRouteMessage) != std::string_view::npos || message.find(kDeferredTimeoutReport) != std::string_view::npos)
    {
      rig->stopFromReporter();
    }
  };
  return options;
}

auto makeRouteGet() -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kGet;
  request.path = std::string(kThrowingRoutePath);
  return request;
}

auto makePendingJson(std::int64_t id) -> std::string
{
  return R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":")" + std::string(kAppPendingMethod) + R"(","params":{}})";
}

}  // namespace

// The runtime reports a route handler's exception on the thread that ran the handler, which
// still holds the runtime's handler frame but no longer the runner's own: that report is made
// from inside the runner's work, and the stop in progress waits for the frame it holds.
TEST_CASE("http runner: an error reporter that stops the runner for a route handler's exception while another stop() waits for a tool handler returns, and the run ends",
          "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeAppStopRuntime(2);
  const auto rig = std::make_shared<AppStopRig>();
  mcp::server::StreamableHttpServerRunner runner(makeAppStopFactory(rig, runtime), makeAppStopRunnerOptions(runtime, rig, kMustHappen));
  rig->runner.store(&runner);
  runner.start();
  const ReleaseAppStopRig release(rig);
  const std::string url = endpointUrl(runner);
  const std::uint16_t port = runner.localPort();
  const std::string sessionId = initializeSession(url);

  Exchange held(url, makePost(makeToolCallJson(2, kAppHeldTool), sessionId));
  REQUIRE(AppStopRig::awaitCount(rig->heldEntered, 1));

  // The external stop() waits for the tool handler; the route's error report comes meanwhile.
  Gate firstReturned;
  std::thread first(
    [&runner, &firstReturned]() -> void
    {
      runner.stop();
      firstReturned.open();
    });
  rig->reporterStops.store(true);
  const bool stopUnderWay = rig->awaitStopUnderWay();
  Exchange route(url, makeRouteGet());
  const bool reported = rig->reporterEntered.waitFor(kMustHappen);
  rig->heldRelease.open();
  if (!firstReturned.waitFor(kMustHappen) || !rig->reporterStopReturned.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the external stop() and the error reporter's stop() did not both return");
  }
  first.join();

  REQUIRE(stopUnderWay);
  REQUIRE(reported);
  CHECK(rig->reporterFoundStopUnderWay.load());
  CHECK_FALSE(runner.isRunning());
  CHECK(portRebindable(port));
  REQUIRE(held.waitFor(kMustHappen));
  const mcp_http::ServerResponse heldResponse = held.get();
  INFO("the held tool call: " << describe(heldResponse));
  CHECK(isSuccessFor(heldResponse, 2));
  REQUIRE(route.waitFor(kMustHappen));
  CHECK(route.get().statusCode == 500);
}

// A stateless server the runner creates while its stop() is in progress gets the whole beginning
// of that stop, as the servers of its snapshot do: a request that waited for it is answered at
// once instead of by deferredRequestTimeout.
TEST_CASE("http runner: a stateless server created while stop() runs answers a request at once, and stop() does not wait for the deferred-request timeout", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeAppStopRuntime(2);
  const auto rig = std::make_shared<AppStopRig>();
  mcp::server::StreamableHttpServerRunner runner(makeAppStopFactory(rig, runtime), makeAppStopRunnerOptions(runtime, rig, kPendingFutureDeadline));
  rig->runner.store(&runner);
  runner.start();
  const ReleaseAppStopRig release(rig);
  const std::string url = endpointUrl(runner);
  // The session takes the server start() built, so the stateless request calls the factory.
  const std::string sessionId = initializeSession(url);

  Exchange sessionPending(url, makePost(makePendingJson(2), sessionId));
  REQUIRE(AppStopRig::awaitCount(rig->pendingEntered, 1));
  rig->blockFactory.store(true);
  Exchange statelessPending(url, makeModernPost(3, std::string(kAppPendingMethod)));
  REQUIRE(rig->factoryEntered.waitFor(kMustHappen));

  const auto started = std::chrono::steady_clock::now();
  std::atomic<long long> stopTookMs {-1};
  std::thread stopper(
    [&runner, &stopTookMs, started]() -> void
    {
      runner.stop();
      stopTookMs.store(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
    });
  // The session's pending request is answered once the stop has taken its snapshot of the
  // servers; the stateless server does not exist yet.
  const bool snapshotTaken = sessionPending.waitFor(kMustHappen);
  rig->factoryRelease.open();
  const bool statelessAnswered = statelessPending.waitFor(kPendingFutureDeadline + kMustHappen);
  stopper.join();

  REQUIRE(snapshotTaken);
  REQUIRE(statelessAnswered);
  const mcp_http::ServerResponse sessionResponse = sessionPending.get();
  const mcp_http::ServerResponse statelessResponse = statelessPending.get();
  INFO("stop() took " << stopTookMs.load() << " ms; the session's request: " << describe(sessionResponse) << "; the stateless request: " << describe(statelessResponse));
  CHECK(isErrorResponse(sessionResponse));
  CHECK(stopTookMs.load() < kMustHappen.count());
  CHECK(isErrorResponse(statelessResponse));
  CHECK(statelessResponse.body.find("Server is shutting down.") != std::string::npos);
}

// A stop() of the runner made from inside the factory while it creates the stateless server ends
// the run before the creation ends. The server that creation makes then is not published: it
// goes through the beginning of that stop and stops, so after start() a stateless request is
// served by a new server instead of being answered "Server is shutting down.".
TEST_CASE("http runner: after a stop() made inside the factory that creates the stateless server and a start(), a stateless request is served by a new server",
          "[concurrency][gap]")
{
  const auto hooks = std::make_shared<Hooks>();
  const auto target = std::make_shared<std::atomic<mcp::server::StreamableHttpServerRunner *>>(nullptr);
  mcp::server::ServerFactory factory = [hooks, target]() -> std::shared_ptr<mcp::server::Server>
  {
    if (++hooks->factoryCalls == 2)
    {
      target->load()->stop();
    }
    return makeServer(hooks);
  };
  mcp::server::StreamableHttpServerRunner runner(std::move(factory), makeRunnerOptions(/*requireSessionId=*/true));
  target->store(&runner);
  runner.start();
  // The session takes the server start() built, so the stateless request calls the factory.
  static_cast<void>(initializeSession(endpointUrl(runner)));
  REQUIRE(hooks->factoryCalls.load() == 1);

  {
    // The stop ends the run and with it the connection of this request.
    Exchange creator(endpointUrl(runner), makeModernPost(50, "tools/call", std::string(kRecordTool)));
    REQUIRE(creator.waitFor(kMustHappen));
  }
  REQUIRE(hooks->factoryCalls.load() == 2);
  REQUIRE_FALSE(runner.isRunning());

  runner.start();
  const mcp_http::ServerResponse response = execute(endpointUrl(runner), makeModernPost(51, "tools/call", std::string(kRecordTool)));
  INFO("the stateless request after the restart: " << describe(response));
  CHECK(isSuccessFor(response, 51));
  const std::vector<std::string> expected {std::string(kRecordTool)};
  CHECK(hooks->recorded() == expected);
  runner.stop();
}

// The same for the legacy single server (requireSessionId=false): a stop() of the runner made from
// inside the factory while it creates that server ends the run before the creation ends. The
// server that creation makes then is not published: it goes through the beginning of that stop
// and stops, so after start() an initialize is served by a new server instead of being answered
// "Server is shutting down.".
TEST_CASE("http runner: after a stop() made inside the factory that creates the single server and a start(), an initialize is served by a new server", "[concurrency][gap]")
{
  const auto hooks = std::make_shared<Hooks>();
  const auto target = std::make_shared<std::atomic<mcp::server::StreamableHttpServerRunner *>>(nullptr);
  mcp::server::ServerFactory factory = [hooks, target]() -> std::shared_ptr<mcp::server::Server>
  {
    if (++hooks->factoryCalls == 2)
    {
      target->load()->stop();
    }
    return makeServer(hooks);
  };
  mcp::server::StreamableHttpServerRunner runner(std::move(factory), makeRunnerOptions(/*requireSessionId=*/false));
  target->store(&runner);
  runner.start();
  // The stateless server takes the server start() built, so the initialize calls the factory.
  REQUIRE(isSuccessFor(execute(endpointUrl(runner), makeModernPost(50, "tools/call", std::string(kRecordTool))), 50));
  REQUIRE(hooks->factoryCalls.load() == 1);

  {
    // The stop ends the run and with it the connection of this request.
    Exchange creator(endpointUrl(runner), makePost(makeInitializeJson(51)));
    REQUIRE(creator.waitFor(kMustHappen));
  }
  REQUIRE(hooks->factoryCalls.load() == 2);
  REQUIRE_FALSE(runner.isRunning());

  runner.start();
  const std::string url = endpointUrl(runner);
  const mcp_http::ServerResponse initialized = execute(url, makePost(makeInitializeJson(52)));
  INFO("the initialize after the restart: " << describe(initialized));
  CHECK(isSuccessFor(initialized, 52));
  CHECK(execute(url, makePost(makeInitializedJson())).statusCode == kHttpAccepted);
  CHECK(isSuccessFor(execute(url, makePost(makeToolCallJson(53, kRecordTool))), 53));
  const std::vector<std::string> expected {std::string(kRecordTool), std::string(kRecordTool)};
  CHECK(hooks->recorded() == expected);
  runner.stop();
}

// The handler of the request that starts the creation of the stateless server stops the runner
// while the creator still hands the new server the notifications deferred behind the creation.
// The creator then keeps the server as stopping instead of publishing it, and stops it without
// waiting for its router work: that work is the handler, whose stop() waits for the creator's
// HTTP request to return. The deferred notifications give the handler's stop() the time to begin
// before the creator is done with them.
TEST_CASE("http runner: a stop() made by the handler of the request that creates the stateless server, before that server is published, returns", "[concurrency][gap]")
{
  static constexpr std::string_view kStopRunnerTool = "stop-runner";
  static constexpr int kDeferredNotifications = 512;
  const auto hooks = std::make_shared<Hooks>();
  hooks->blockedFactoryCall.store(2);
  const auto target = std::make_shared<std::atomic<mcp::server::StreamableHttpServerRunner *>>(nullptr);
  const auto stopEntered = std::make_shared<Gate>();
  const auto stopReturned = std::make_shared<Gate>();
  mcp::server::ServerFactory factory = [base = makeFactory(hooks), target, stopEntered, stopReturned]() -> std::shared_ptr<mcp::server::Server>
  {
    std::shared_ptr<mcp::server::Server> server = base();
    server->registerTool(makeToolDefinition(std::string(kStopRunnerTool)),
                         [target, stopEntered, stopReturned](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           stopEntered->open();
                           target->load()->stop();
                           stopReturned->open();
                           return mcp::server::CallToolResult::text("stopped");
                         });
    return server;
  };
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(/*requireSessionId=*/true);
  // The handler's stop() returns once this deadline has answered the handler's own request.
  options.transportOptions.http.deferredRequestTimeout = std::chrono::milliseconds {500};
  mcp::server::StreamableHttpServerRunner runner(std::move(factory), std::move(options));
  target->store(&runner);
  runner.start();
  const ReleaseOnExit release(hooks);
  const std::string url = endpointUrl(runner);
  // The session takes the server start() built, so the stateless request calls the factory.
  static_cast<void>(initializeSession(url));

  Exchange creator(url, makeModernPost(60, "tools/call", std::string(kStopRunnerTool)));
  REQUIRE(hooks->factoryEntered.waitFor(kMustHappen));
  {
    const mcp_http::HttpClientRuntime client(makeClientOptions(url));
    for (int sent = 0; sent < kDeferredNotifications; ++sent)
    {
      REQUIRE(client.execute(makeModernNotificationPost(kFollowerNoteMethod)).statusCode == kHttpAccepted);
    }
  }
  hooks->factoryRelease.open();
  REQUIRE(stopEntered->waitFor(kMustHappen));
  if (!stopReturned->waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the stop() made by the handler of the request that creates the stateless server did not return");
  }
  REQUIRE(creator.waitFor(kMustHappen));
  CHECK_FALSE(runner.isRunning());
}

TEST_CASE("http runner: start() from another thread while a stop() is in progress returns once that stop has ended the run, and the runner then serves", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeAppStopRuntime(2);
  const auto rig = std::make_shared<AppStopRig>();
  mcp::server::StreamableHttpServerRunner runner(makeAppStopFactory(rig, runtime), makeAppStopRunnerOptions(runtime, rig, kMustHappen));
  rig->runner.store(&runner);
  runner.start();
  const ReleaseAppStopRig release(rig);
  const std::string sessionId = initializeSession(endpointUrl(runner));
  Exchange held(endpointUrl(runner), makePost(makeToolCallJson(2, kAppHeldTool), sessionId));
  REQUIRE(AppStopRig::awaitCount(rig->heldEntered, 1));

  Gate stopReturned;
  std::thread stopper(
    [&runner, &stopReturned]() -> void
    {
      runner.stop();
      stopReturned.open();
    });
  const bool stopUnderWay = rig->awaitStopUnderWay();
  Gate startReturned;
  std::atomic<bool> stopDoneAtStartReturn {false};
  std::exception_ptr startFailure;
  std::thread starter(
    [&runner, &startReturned, &stopReturned, &stopDoneAtStartReturn, &startFailure]() -> void
    {
      try
      {
        runner.start();
      }
      catch (...)
      {
        startFailure = std::current_exception();
      }
      // start() returns once the stop has ended the run; the stopping thread opens its gate a
      // moment after its stop() has returned.
      stopDoneAtStartReturn.store(stopReturned.waitFor(kMustHappen));
      startReturned.open();
    });
  const bool startReturnedWhileHeld = startReturned.waitFor(kEarlyReturnWindow);
  rig->heldRelease.open();
  if (!stopReturned.waitFor(kMustHappen) || !startReturned.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the stop() or the start() made while it was in progress did not return");
  }
  stopper.join();
  starter.join();

  REQUIRE(stopUnderWay);
  CHECK_FALSE(startReturnedWhileHeld);
  CHECK(startFailure == nullptr);
  CHECK(stopDoneAtStartReturn.load());
  REQUIRE(runner.isRunning());
  // The new run serves: a session of it answers a request.
  const std::string url = endpointUrl(runner);
  const std::string restarted = initializeSession(url);
  CHECK(isSuccessFor(execute(url, makePost(makePingJson(3), restarted)), 3));
  runner.stop();
  CHECK_FALSE(runner.isRunning());
}

TEST_CASE("http runner: start() from a tool handler while a stop() of the runner is in progress throws std::logic_error", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeAppStopRuntime(2);
  const auto rig = std::make_shared<AppStopRig>();
  mcp::server::StreamableHttpServerRunner runner(makeAppStopFactory(rig, runtime), makeAppStopRunnerOptions(runtime, rig, kMustHappen));
  rig->runner.store(&runner);
  runner.start();
  const ReleaseAppStopRig release(rig);
  const std::string url = endpointUrl(runner);
  const std::string sessionId = initializeSession(url);
  Exchange held(url, makePost(makeToolCallJson(2, kAppHeldTool), sessionId));
  REQUIRE(AppStopRig::awaitCount(rig->heldEntered, 1));
  Exchange starter(url, makePost(makeToolCallJson(3, kAppStarterTool), sessionId));
  REQUIRE(rig->starterEntered.waitFor(kMustHappen));

  // The stop() waits for both tool handlers; the starter calls start() meanwhile.
  Gate stopReturned;
  std::thread stopper(
    [&runner, &stopReturned]() -> void
    {
      runner.stop();
      stopReturned.open();
    });
  const bool starterReturned = rig->starterReturned.waitFor(kMustHappen);
  rig->heldRelease.open();
  if (!stopReturned.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the stop() did not return after the tool handlers returned");
  }
  stopper.join();

  REQUIRE(starterReturned);
  CHECK(rig->starterFoundStopUnderWay.load());
  CHECK(rig->starterStartRefused.load());
  CHECK_FALSE(runner.isRunning());
  REQUIRE(starter.waitFor(kMustHappen));
  CHECK(isSuccessFor(starter.get(), 3));
}

// The runtime reports a deferred request's timeout on the I/O thread of the request's
// connection, outside every frame. With a single I/O thread the stop in progress needs that
// thread to deliver the answers it waits for, so the reporter's stop() must not wait for it.
TEST_CASE("http runner: an error reporter on the runtime's only I/O thread that stops the runner while another stop() is in progress returns, and the run ends",
          "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeAppStopRuntime(1);
  const auto rig = std::make_shared<AppStopRig>();
  constexpr auto kHeldDeferredDeadline = std::chrono::milliseconds {1000};
  mcp::server::StreamableHttpServerRunner runner(makeAppStopFactory(rig, runtime), makeAppStopRunnerOptions(runtime, rig, kHeldDeferredDeadline));
  rig->runner.store(&runner);
  runner.start();
  const ReleaseAppStopRig release(rig);
  const std::string url = endpointUrl(runner);
  const std::uint16_t port = runner.localPort();
  const std::string sessionId = initializeSession(url);

  // Two held tool calls: the first one's timeout is reported first, on the I/O thread; the
  // second one's answer is delivered on that thread after the case releases the handlers.
  rig->reporterStops.store(true);
  Exchange firstHeld(url, makePost(makeToolCallJson(2, kAppHeldTool), sessionId));
  REQUIRE(AppStopRig::awaitCount(rig->heldEntered, 1));
  Exchange secondHeld(url, makePost(makeToolCallJson(3, kAppHeldTool), sessionId));
  REQUIRE(AppStopRig::awaitCount(rig->heldEntered, 2));

  Gate firstReturned;
  std::thread first(
    [&runner, &firstReturned]() -> void
    {
      runner.stop();
      firstReturned.open();
    });
  const bool reported = rig->reporterEntered.waitFor(kMustHappen);
  rig->heldRelease.open();
  if (!firstReturned.waitFor(kMustHappen) || !rig->reporterStopReturned.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the external stop() and the stop() of the error reporter on the I/O thread did not both return");
  }
  first.join();

  REQUIRE(reported);
  CHECK(rig->reporterFoundStopUnderWay.load());
  CHECK_FALSE(runner.isRunning());
  CHECK(portRebindable(port));
  CHECK(firstHeld.waitFor(kMustHappen));
  CHECK(secondHeld.waitFor(kMustHappen));
}

TEST_CASE("http runner: stop() and the destructor on a runtime that was shut down return, release the port and end the requests in flight", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeAppStopRuntime(2);
  const auto rig = std::make_shared<AppStopRig>();
  auto owned = std::make_unique<mcp::server::StreamableHttpServerRunner>(makeAppStopFactory(rig, runtime), makeAppStopRunnerOptions(runtime, rig, kMustHappen));
  rig->runner.store(owned.get());
  owned->start();
  const ReleaseAppStopRig release(rig);
  const std::string url = endpointUrl(*owned);
  const std::uint16_t port = owned->localPort();
  const std::string sessionId = initializeSession(url);
  REQUIRE(isSuccessFor(execute(url, makePost(makePingJson(2), sessionId)), 2));

  bool viaDestructor = false;
  std::optional<Exchange> inFlight;
  SECTION("stop(), the runner idle") {}
  SECTION("the destructor, the runner idle")
  {
    viaDestructor = true;
  }
  SECTION("stop(), a tool call in flight when the runtime was shut down")
  {
    inFlight.emplace(url, makePost(makeToolCallJson(3, kAppHeldTool), sessionId));
    REQUIRE(AppStopRig::awaitCount(rig->heldEntered, 1));
  }

  // The tool handler returns while the shutdown joins the runtime's threads.
  std::thread shutdown([&runtime]() -> void { runtime->shutdown(); });
  const auto deadline = std::chrono::steady_clock::now() + kMustHappen;
  while (!runtime->isShutdown() && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::yield();
  }
  rig->heldRelease.open();
  shutdown.join();
  REQUIRE(runtime->isShutdown());

  const bool returned = cm_support::completesWithin(kMustHappen,
                                                    [&owned, viaDestructor]() -> void
                                                    {
                                                      if (viaDestructor)
                                                      {
                                                        owned.reset();
                                                      }
                                                      else
                                                      {
                                                        owned->stop();
                                                      }
                                                    });
  if (!returned)
  {
    cm_support::failAndAbandon("the runner's stop() or destructor on a shut-down runtime did not return");
  }
  CHECK(portRebindable(port));
  if (owned != nullptr)
  {
    CHECK_FALSE(owned->isRunning());
  }
  if (inFlight.has_value())
  {
    // The connection of the tool call ends without an answer: nothing answers it any more.
    REQUIRE(inFlight->waitFor(kMustHappen));
    CHECK_THROWS(inFlight->get());
  }
}

namespace
{

/// Waits (at most kMustHappen) until @p runtime is shut down.
auto awaitShutDown(const mcp::runtime::Runtime &runtime) -> bool
{
  const auto deadline = std::chrono::steady_clock::now() + kMustHappen;
  while (!runtime.isShutdown())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

}  // namespace

namespace
{

/// How the call that unrelated work made on the runner ended.
enum class UnrelatedCallOutcome : std::uint8_t
{
  kReturned,
  kRuntimeError,
  kOtherError,
};

struct UnrelatedCall
{
  Gate entered;
  Gate returned;
  std::atomic<UnrelatedCallOutcome> outcome {UnrelatedCallOutcome::kReturned};
};

}  // namespace

// Work unrelated to the runner on a handler thread of its runtime - neither the runner's work nor
// an I/O thread - may stop or start the runner while another stop() is in progress, and then
// waits for that stop(). Once the runtime is shut down, that stop() waits until the runtime's
// threads are joined, this one among them, so the call on it must not wait for it.
TEST_CASE(
  "http runner: a stop() or start() that unrelated work on a handler thread of the runtime makes while another stop() is in progress returns once the runtime is "
  "shut down, and the other stop() and the shutdown return",
  "[concurrency][gap]")
{
  bool viaStart = false;
  SECTION("stop()") {}
  SECTION("start(), which throws std::runtime_error")
  {
    viaStart = true;
  }
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeAppStopRuntime(2);
  const auto rig = std::make_shared<AppStopRig>();
  mcp::server::StreamableHttpServerRunner runner(makeAppStopFactory(rig, runtime), makeAppStopRunnerOptions(runtime, rig, kMustHappen));
  rig->runner.store(&runner);
  runner.start();
  const ReleaseAppStopRig release(rig);
  const std::string url = endpointUrl(runner);
  const std::uint16_t port = runner.localPort();
  const std::string sessionId = initializeSession(url);
  Exchange held(url, makePost(makeToolCallJson(2, kAppHeldTool), sessionId));
  REQUIRE(AppStopRig::awaitCount(rig->heldEntered, 1));

  // The stop() that ends the run waits for the tool handler.
  Gate stopReturned;
  std::thread stopper(
    [&runner, &stopReturned]() -> void
    {
      runner.stop();
      stopReturned.open();
    });
  const bool stopUnderWay = rig->awaitStopUnderWay();

  const auto unrelated = std::make_shared<UnrelatedCall>();
  mcp::server::StreamableHttpServerRunner *const target = &runner;
  boost::asio::post(runtime->handlerExecutor(),
                    [target, unrelated, viaStart]() -> void
                    {
                      unrelated->entered.open();
                      try
                      {
                        if (viaStart)
                        {
                          target->start();
                        }
                        else
                        {
                          target->stop();
                        }
                      }
                      catch (const std::runtime_error &)
                      {
                        unrelated->outcome.store(UnrelatedCallOutcome::kRuntimeError);
                      }
                      catch (...)
                      {
                        unrelated->outcome.store(UnrelatedCallOutcome::kOtherError);
                      }
                      unrelated->returned.open();
                    });
  const bool entered = unrelated->entered.waitFor(kMustHappen);
  // The call waits for the stop() in progress, which waits for the tool handler.
  const bool returnedWhileHeld = unrelated->returned.waitFor(kEarlyReturnWindow);
  // The application shuts the runtime down; the shutdown joins the runtime's threads, the one of
  // the unrelated work among them.
  Gate shutdownReturned;
  std::thread shutdown(
    [&runtime, &shutdownReturned]() -> void
    {
      runtime->shutdown();
      shutdownReturned.open();
    });
  const bool shutDown = awaitShutDown(*runtime);
  rig->heldRelease.open();
  if (!stopReturned.waitFor(kMustHappen) || !shutdownReturned.waitFor(kMustHappen) || !unrelated->returned.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the stop(), the shutdown and the call of the unrelated work on the runtime's thread did not all return");
  }
  stopper.join();
  shutdown.join();

  REQUIRE(stopUnderWay);
  REQUIRE(entered);
  REQUIRE(shutDown);
  CHECK_FALSE(returnedWhileHeld);
  CHECK(unrelated->outcome.load() == (viaStart ? UnrelatedCallOutcome::kRuntimeError : UnrelatedCallOutcome::kReturned));
  CHECK_FALSE(runner.isRunning());
  CHECK(portRebindable(port));
  // The connection of the tool call ends without an answer: nothing answers it any more.
  REQUIRE(held.waitFor(kMustHappen));
  CHECK_THROWS(held.get());
}

namespace
{

/// What the application's object that holds a runner's last handle does with the runner inside
/// the delivery of the runtime's shutdown.
enum class DeliveryCall : std::uint8_t
{
  kDestroy,
  kStop,
  kStart,
};

/// The application's object that holds the last handle of a runner, and what became of the call it
/// makes on the runner inside the delivery of the runtime's shutdown.
struct RunnerHolder
{
  std::unique_ptr<mcp::server::StreamableHttpServerRunner> runner;
  Gate entered;
  Gate returned;
  std::atomic<bool> foundStopUnderWay {false};
  std::atomic<UnrelatedCallOutcome> outcome {UnrelatedCallOutcome::kReturned};
};

}  // namespace

// Runtime::shutdown() ends the outbound requests in flight on the thread that calls it, and runs
// their completions there. Here such a completion belongs to the application's object that holds
// the runner's last handle: it destroys, stops or starts the runner while another stop() of it is
// in progress. That stop waits for a tool handler and, once it finds the runtime shut down, for
// the shutdown, so the call made inside the shutdown must not wait for that stop.
TEST_CASE(
  "http runner: the destructor, stop() or start() called inside the runtime's shutdown while another stop() is in progress returns, and the other stop() and the shutdown "
  "return",
  "[concurrency][gap]")
{
  DeliveryCall call = DeliveryCall::kDestroy;
  SECTION("the destructor") {}
  SECTION("stop()")
  {
    call = DeliveryCall::kStop;
  }
  SECTION("start(), which throws std::runtime_error")
  {
    call = DeliveryCall::kStart;
  }

  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeAppStopRuntime(2);
  const auto rig = std::make_shared<AppStopRig>();
  const auto holder = std::make_shared<RunnerHolder>();
  holder->runner = std::make_unique<mcp::server::StreamableHttpServerRunner>(makeAppStopFactory(rig, runtime), makeAppStopRunnerOptions(runtime, rig, kMustHappen));
  mcp::server::StreamableHttpServerRunner *const target = holder->runner.get();
  rig->runner.store(target);
  target->start();
  const ReleaseAppStopRig release(rig);
  const std::string url = endpointUrl(*target);
  const std::uint16_t port = target->localPort();
  const std::string sessionId = initializeSession(url);
  Exchange held(url, makePost(makeToolCallJson(2, kAppHeldTool), sessionId));
  REQUIRE(AppStopRig::awaitCount(rig->heldEntered, 1));

  // A request of a router on the runtime that nothing answers: the shutdown ends it and runs its
  // completion on the thread inside shutdown().
  mcp::jsonrpc::RouterOptions routerOptions;
  routerOptions.runtime = runtime;
  mcp::jsonrpc::Router router(routerOptions);
  router.setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
  mcp::jsonrpc::Request unanswered;
  unanswered.id = std::int64_t {60};
  unanswered.method = "test/unanswered";
  router.asyncSendRequest(mcp::jsonrpc::RequestContext {},
                          std::move(unanswered),
                          mcp::jsonrpc::OutboundRequestOptions {},
                          mcp::detail::Completion<mcp::jsonrpc::Response>(
                            [holder, rig, call](mcp::detail::Completion<mcp::jsonrpc::Response>::Result /*result*/) -> void
                            {
                              holder->entered.open();
                              // The other stop() begins while this thread is inside the shutdown.
                              holder->foundStopUnderWay.store(rig->awaitStopUnderWay());
                              try
                              {
                                switch (call)
                                {
                                  case DeliveryCall::kDestroy:
                                    holder->runner.reset();
                                    break;
                                  case DeliveryCall::kStop:
                                    holder->runner->stop();
                                    break;
                                  case DeliveryCall::kStart:
                                    holder->runner->start();
                                    break;
                                }
                              }
                              catch (const std::runtime_error &)
                              {
                                holder->outcome.store(UnrelatedCallOutcome::kRuntimeError);
                              }
                              catch (...)
                              {
                                holder->outcome.store(UnrelatedCallOutcome::kOtherError);
                              }
                              holder->returned.open();
                            }));

  Gate shutdownReturned;
  std::thread shutdown(
    [&runtime, &shutdownReturned]() -> void
    {
      runtime->shutdown();
      shutdownReturned.open();
    });
  if (!holder->entered.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the runtime's shutdown did not run the completion of the request it ended");
  }
  // The stop() that ends the run waits for the tool handler.
  Gate stopReturned;
  std::thread stopper(
    [target, &stopReturned]() -> void
    {
      target->stop();
      stopReturned.open();
    });
  if (!holder->returned.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the call on the runner inside the runtime's shutdown waited for the stop() in progress, which waits for that shutdown");
  }
  rig->heldRelease.open();
  if (!stopReturned.waitFor(kMustHappen) || !shutdownReturned.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the stop() in progress and the runtime's shutdown did not both return");
  }
  stopper.join();
  shutdown.join();

  CHECK(holder->foundStopUnderWay.load());
  CHECK(holder->outcome.load() == (call == DeliveryCall::kStart ? UnrelatedCallOutcome::kRuntimeError : UnrelatedCallOutcome::kReturned));
  CHECK(portRebindable(port));
  // The connection of the tool call ends without an answer: nothing answers it any more.
  REQUIRE(held.waitFor(kMustHappen));
  CHECK_THROWS(held.get());
}

// A connection of a runtime that is shut down stays parked in the runtime's context, which
// nothing runs any more. Once the runner is stopped and every handle released, the runtime goes,
// and with its context the connection, and every descriptor they held is closed.
TEST_CASE("http runner: a runtime shut down while a connection is open goes, with its descriptors, once the runner is stopped and every handle is released", "[concurrency][gap]")
{
  const std::optional<std::vector<int>> descriptorsBefore = cm_support::processOpenDescriptors();
  if (!descriptorsBefore.has_value())
  {
    SKIP("the open descriptors of the process are not listed on this platform");
  }
  bool toolCallInFlight = false;
  SECTION("an idle connection") {}
  SECTION("a tool call in flight when the runtime was shut down")
  {
    toolCallInFlight = true;
  }
  std::weak_ptr<mcp::runtime::Runtime> runtimeAlive;
  {
    std::shared_ptr<mcp::runtime::Runtime> runtime = makeAppStopRuntime(2);
    runtimeAlive = runtime;
    const auto rig = std::make_shared<AppStopRig>();
    auto owned = std::make_unique<mcp::server::StreamableHttpServerRunner>(makeAppStopFactory(rig, runtime), makeAppStopRunnerOptions(runtime, rig, kMustHappen));
    rig->runner.store(owned.get());
    owned->start();
    const ReleaseAppStopRig release(rig);
    const std::string url = endpointUrl(*owned);
    const std::string sessionId = initializeSession(url);

    boost::asio::io_context clientContext {1};
    boost::asio::ip::tcp::socket idle {clientContext};
    std::optional<Exchange> inFlight;
    if (toolCallInFlight)
    {
      inFlight.emplace(url, makePost(makeToolCallJson(2, kAppHeldTool), sessionId));
      REQUIRE(AppStopRig::awaitCount(rig->heldEntered, 1));
    }
    else
    {
      idle.connect({boost::asio::ip::address_v4::loopback(), owned->localPort()});
      // The runner accepts its connections in order: once a later one is answered, this one is
      // accepted.
      REQUIRE(isSuccessFor(execute(url, makePost(makePingJson(2), sessionId)), 2));
    }

    // The tool handler returns while the shutdown joins the runtime's threads.
    std::thread shutdown([&runtime]() -> void { runtime->shutdown(); });
    const bool shutDown = awaitShutDown(*runtime);
    rig->heldRelease.open();
    shutdown.join();
    REQUIRE(shutDown);
    owned->stop();
    owned.reset();
    runtime.reset();
    if (inFlight.has_value())
    {
      REQUIRE(inFlight->waitFor(kMustHappen));
      inFlight.reset();
    }
  }
  CHECK(runtimeAlive.expired());
  CHECK(cm_support::descriptorsOpenedSince(*descriptorsBefore).empty());
}

// ---- Stateless creation: messages behind a creation in progress ---------------------

namespace
{

/// The start of what the runner reports for a stateless notification it drops because the
/// creation of the stateless server it waited for failed.
constexpr std::string_view kDroppedNotificationReport = "A stateless notification deferred behind the stateless server's creation was dropped";

/// A JSON-RPC error response for request @p id, whatever the HTTP status that carries it.
auto isErrorFor(const mcp_http::ServerResponse &response, std::int64_t id) -> bool
{
  const std::optional<mcp::jsonrpc::Message> message = parseBody(response);
  if (!message.has_value() || !std::holds_alternative<mcp::jsonrpc::ErrorResponse>(*message))
  {
    return false;
  }
  const std::optional<mcp::jsonrpc::RequestId> &errorId = std::get<mcp::jsonrpc::ErrorResponse>(*message).id;
  return errorId.has_value() && *errorId == mcp::jsonrpc::RequestId {id};
}

/// How the creation of the stateless server that a notification started ends.
enum class StatelessCreationOutcome : std::uint8_t
{
  kPublished,
  kFails,
  /// The creation fails, and so does the new one a later notification starts.
  kFailsTwice,
  kRunnerStops,
};

/// The error reports of a runner.
class ReportLog
{
public:
  auto add(std::string_view message) -> void
  {
    const std::scoped_lock lock(mutex_);
    messages_.emplace_back(message);
  }

  [[nodiscard]] auto countStartingWith(std::string_view prefix) -> std::size_t
  {
    const std::scoped_lock lock(mutex_);
    return static_cast<std::size_t>(std::count_if(messages_.begin(), messages_.end(), [prefix](const std::string &message) -> bool { return message.rfind(prefix, 0) == 0; }));
  }

private:
  std::mutex mutex_;
  std::vector<std::string> messages_;
};

/// The runtimes of a runner whose handlers the case drives: a runtime with two I/O threads and a
/// blocking thread, and the runner's, adopted over its executors and the case's handler executor
/// (through @p gate when given).
struct DrivenRuntimes
{
  std::shared_ptr<mcp::runtime::Runtime> io;
  std::shared_ptr<mcp::runtime::Runtime> runner;
};

auto makeDrivenRuntimes(DrivenHandlers &handlers, const std::shared_ptr<SubmissionGate> &gate) -> DrivenRuntimes
{
  mcp::runtime::RuntimeOptions ioOptions;
  ioOptions.ioThreads = 2;
  ioOptions.handlerThreads = 1;
  ioOptions.blockingThreads = 1;
  DrivenRuntimes runtimes;
  runtimes.io = mcp::runtime::Runtime::create(ioOptions);
  runtimes.runner = mcp::runtime::Runtime::adopt(runtimes.io->ioExecutor(), gate != nullptr ? handlers.gatedExecutor(gate) : handlers.executor(), runtimes.io->blockingExecutor());
  return runtimes;
}

/// The options of a runner on @p runtime, whose handlers the case drives: its reports go to
/// @p reports, and a request left in its deferral is answered 503 at its deadline, long after the
/// case expects its answer.
auto makeDrivenRunnerOptions(const std::shared_ptr<mcp::runtime::Runtime> &runtime, const std::shared_ptr<ReportLog> &reports) -> mcp::server::StreamableHttpServerRunnerOptions
{
  mcp::server::StreamableHttpServerRunnerOptions options = makeRunnerOptions(/*requireSessionId=*/true);
  options.transportOptions.http.workerThreadCount = 0;
  options.runtime = runtime;
  options.transportOptions.http.deferredRequestTimeout = 2 * kMustHappen;
  options.transportOptions.http.errorReporter = [reports](const mcp::sdk::ErrorEvent &event) -> void { reports->add(event.message()); };
  return options;
}

/// Waits (at most kMustHappen) until the handlers given to @p handlers so far have run: the
/// driver runs them in their order.
auto awaitHandlersRun(DrivenHandlers &handlers) -> bool
{
  const auto drained = std::make_shared<std::promise<void>>();
  const std::future<void> drainedSeen = drained->get_future();
  boost::asio::post(handlers.executor(), [drained]() -> void { drained->set_value(); });
  return drainedSeen.wait_for(kMustHappen) == std::future_status::ready;
}

/// Lets a SubmissionGate go when the case leaves, so a case that fails half way still lets the
/// runner stop. Declare it after the runner.
class ReleaseGateOnExit
{
public:
  explicit ReleaseGateOnExit(std::shared_ptr<SubmissionGate> gate)
    : gate_(std::move(gate))
  {
  }

  ~ReleaseGateOnExit() { gate_->release(); }

  ReleaseGateOnExit(const ReleaseGateOnExit &) = delete;
  ReleaseGateOnExit(ReleaseGateOnExit &&) = delete;
  auto operator=(const ReleaseGateOnExit &) -> ReleaseGateOnExit & = delete;
  auto operator=(ReleaseGateOnExit &&) -> ReleaseGateOnExit & = delete;

private:
  std::shared_ptr<SubmissionGate> gate_;
};

}  // namespace

// The first notification's handler creates the stateless server on the driver thread, which
// waits in the user's factory. A thread of the case runs the handler of a second notification
// meanwhile: it does not wait for the publication on that thread, the POST is answered 202 at
// once, and the creator hands the notification to the server it publishes. When that creation
// fails, it calls the factory once: the creator's POST is refused (400), the second notification
// is reported and dropped, and a later notification starts a new creation, which publishes the
// server or, failing as well, refuses that notification too. When the runner's stop begins during
// the creation, one rule holds for both notifications: the creation hands neither to the server -
// the creator's POST, still open, is refused (400), the second one, answered 202 already, is
// dropped with the stop - and the stop does not wait for them.
TEST_CASE("http runner: a stateless notification that comes while another one creates the stateless server returns its handler thread at once and reaches the published server",
          "[concurrency][gap]")
{
  StatelessCreationOutcome outcome = StatelessCreationOutcome::kPublished;
  SECTION("the creation publishes the server") {}
  SECTION("the creation fails, and a later notification creates the server")
  {
    outcome = StatelessCreationOutcome::kFails;
  }
  SECTION("the creation fails, and so does the one a later notification starts")
  {
    outcome = StatelessCreationOutcome::kFailsTwice;
  }
  SECTION("the runner stops while the creation runs")
  {
    outcome = StatelessCreationOutcome::kRunnerStops;
  }

  DrivenHandlers handlers;
  const DrivenRuntimes runtimes = makeDrivenRuntimes(handlers, nullptr);
  const auto hooks = std::make_shared<Hooks>();
  hooks->blockedFactoryCall.store(2);
  if (outcome == StatelessCreationOutcome::kFails)
  {
    hooks->failingFactoryCalls.store(1);
  }
  else if (outcome == StatelessCreationOutcome::kFailsTwice)
  {
    hooks->failingFactoryCalls.store(2);
  }
  const auto reports = std::make_shared<ReportLog>();
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), makeDrivenRunnerOptions(runtimes.runner, reports));
  runner.start();
  const ReleaseOnExit release(hooks);
  const std::string url = endpointUrl(runner);
  const std::uint16_t port = runner.localPort();
  // The session takes the server start() built: the stateless server is a factory call.
  static_cast<void>(initializeSession(url));
  REQUIRE(hooks->factoryCalls.load() == 1);

  Exchange creator(url, makeModernNotificationPost(kCreatorNoteMethod));
  REQUIRE(hooks->factoryEntered.waitFor(kMustHappen));
  Exchange follower(url, makeModernNotificationPost(kFollowerNoteMethod));
  // While the driver waits in the factory only the case runs handlers: the next one is the
  // second notification's.
  std::future<bool> ran = std::async(std::launch::async, [&handlers]() -> bool { return handlers.runOne(kMustHappen); });
  const bool returnedDuringCreation = ran.wait_for(kMustHappen) == std::future_status::ready;
  const bool answeredDuringCreation = returnedDuringCreation && follower.waitFor(kMustHappen);
  CHECK(returnedDuringCreation);
  CHECK(answeredDuringCreation);

  std::future<void> stopped;
  bool acceptorClosed = false;
  if (outcome == StatelessCreationOutcome::kRunnerStops)
  {
    // The stop waits for the creator's handler; once it closed the listener it has taken the
    // notifications deferred behind the creation.
    stopped = std::async(std::launch::async, [&runner]() -> void { runner.stop(); });
    acceptorClosed = cm03Eventually([port]() -> bool { return portRebindable(port); });
  }
  hooks->factoryRelease.open();
  REQUIRE(ran.wait_for(kMustHappen) == std::future_status::ready);
  CHECK(ran.get());
  REQUIRE(follower.waitFor(kMustHappen));
  CHECK(follower.get().statusCode == kHttpAccepted);
  REQUIRE(creator.waitFor(kMustHappen));
  const mcp_http::ServerResponse creatorAnswer = creator.get();
  INFO("the creator's notification: " << describe(creatorAnswer));

  if (outcome == StatelessCreationOutcome::kRunnerStops)
  {
    if (stopped.wait_for(kMustHappen) != std::future_status::ready)
    {
      cm_support::failAndAbandon("the runner's stop() did not return once the creation ended");
    }
    CHECK(acceptorClosed);
    CHECK(creatorAnswer.statusCode == kHttpBadRequest);
    // Whatever the handler executor was given before the stop returned has run once this has.
    REQUIRE(awaitHandlersRun(handlers));
    CHECK(hooks->creatorNotes.load() == 0);
    CHECK(hooks->followerNotes.load() == 0);
    CHECK(hooks->factoryCalls.load() == 2);
    CHECK(reports->countStartingWith(kDroppedNotificationReport) == 0U);
    return;
  }

  if (outcome == StatelessCreationOutcome::kFails || outcome == StatelessCreationOutcome::kFailsTwice)
  {
    // The creation called the factory once and failed: the creator's POST was refused, the second
    // notification is reported and dropped, and nothing reaches a server.
    CHECK(creatorAnswer.statusCode == kHttpBadRequest);
    CHECK(hooks->factoryCalls.load() == 2);
    CHECK(cm03Eventually([&reports]() -> bool { return reports->countStartingWith(kDroppedNotificationReport) == 1U; }));
    REQUIRE(awaitHandlersRun(handlers));
    CHECK(hooks->creatorNotes.load() == 0);
    CHECK(hooks->followerNotes.load() == 0);

    // The reservation is free again: a later notification starts a new creation.
    Exchange later(url, makeModernNotificationPost(kLaterNoteMethod));
    REQUIRE(later.waitFor(kMustHappen));
    const mcp_http::ServerResponse laterAnswer = later.get();
    INFO("the later notification: " << describe(laterAnswer));
    CHECK(hooks->factoryCalls.load() == 3);
    if (outcome == StatelessCreationOutcome::kFails)
    {
      CHECK(laterAnswer.statusCode == kHttpAccepted);
      const std::vector<std::string> expected {std::string(kLaterNoteMethod)};
      CHECK(cm03Eventually([&hooks, &expected]() -> bool { return hooks->recorded() == expected; }));
    }
    else
    {
      CHECK(laterAnswer.statusCode == kHttpBadRequest);
      REQUIRE(awaitHandlersRun(handlers));
      CHECK(hooks->recorded().empty());
    }
    CHECK(reports->countStartingWith(kDroppedNotificationReport) == 1U);
    runner.stop();
    return;
  }

  CHECK(cm03Eventually([&hooks]() -> bool { return hooks->followerNotes.load() == 1; }));
  CHECK(reports->countStartingWith(kDroppedNotificationReport) == 0U);
  CHECK(creatorAnswer.statusCode == kHttpAccepted);
  CHECK(hooks->factoryCalls.load() == 2);
  CHECK(cm03Eventually([&hooks]() -> bool { return hooks->creatorNotes.load() == 1; }));
  runner.stop();
}

// The messages deferred behind the creation of the stateless server reach it in the order they
// came, after the notification that started the creation, which came first: the servers run
// their handlers on the handler executor the case drives, so the order the creator hands them on
// in is the order their handlers run in.
TEST_CASE("http runner: requests and notifications deferred behind the stateless server's creation reach the server in the order they came, after the message that started it",
          "[concurrency][gap]")
{
  DrivenHandlers handlers;
  const DrivenRuntimes runtimes = makeDrivenRuntimes(handlers, nullptr);
  const auto hooks = std::make_shared<Hooks>();
  hooks->blockedFactoryCall.store(2);
  hooks->serverRuntime = runtimes.runner;
  const auto reports = std::make_shared<ReportLog>();
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), makeDrivenRunnerOptions(runtimes.runner, reports));
  runner.start();
  const ReleaseOnExit release(hooks);
  const std::string url = endpointUrl(runner);
  static_cast<void>(initializeSession(url));
  REQUIRE(hooks->factoryCalls.load() == 1);

  Exchange creator(url, makeModernNotificationPost(kCreatorNoteMethod));
  REQUIRE(hooks->factoryEntered.waitFor(kMustHappen));
  // While the driver waits in the factory only the case runs handlers: each POST's handler runs
  // here and defers its message behind the creation.
  Exchange first(url, makeModernNotificationPost(kFollowerNoteMethod));
  REQUIRE(handlers.runOne(kMustHappen));
  REQUIRE(first.waitFor(kMustHappen));
  CHECK(first.get().statusCode == kHttpAccepted);
  Exchange request(url, makeModernPost(30, "tools/call", std::string(kRecordTool)));
  REQUIRE(handlers.runOne(kMustHappen));
  Exchange later(url, makeModernNotificationPost(kLaterNoteMethod));
  REQUIRE(handlers.runOne(kMustHappen));
  REQUIRE(later.waitFor(kMustHappen));
  CHECK(later.get().statusCode == kHttpAccepted);
  CHECK_FALSE(request.waitFor(std::chrono::milliseconds {0}));

  hooks->factoryRelease.open();
  REQUIRE(creator.waitFor(kMustHappen));
  CHECK(creator.get().statusCode == kHttpAccepted);
  REQUIRE(request.waitFor(kMustHappen));
  CHECK(isSuccessFor(request.get(), 30));
  CHECK(cm03Eventually([&hooks]() -> bool { return hooks->recorded().size() == 4U; }));
  const std::vector<std::string> expected {std::string(kCreatorNoteMethod), std::string(kFollowerNoteMethod), std::string(kRecordTool), std::string(kLaterNoteMethod)};
  CHECK(hooks->recorded() == expected);
  runner.stop();
}

// A notification sent once the 202 of another one deferred behind the creation arrived reaches
// the server after it, also when it arrives while the creator hands the deferred messages on:
// the server is published only once none is deferred any more, so the later notification is
// deferred behind the earlier one instead of overtaking it. The case holds the creator at its
// first hand-on.
TEST_CASE(
  "http runner: a stateless notification sent after the 202 of one deferred behind the stateless server's creation reaches the server after it, also while the creator hands the "
  "deferred ones on",
  "[concurrency][gap]")
{
  DrivenHandlers handlers;
  const auto gate = std::make_shared<SubmissionGate>();
  const DrivenRuntimes runtimes = makeDrivenRuntimes(handlers, gate);
  const auto hooks = std::make_shared<Hooks>();
  hooks->blockedFactoryCall.store(2);
  const auto reports = std::make_shared<ReportLog>();
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), makeDrivenRunnerOptions(runtimes.runner, reports));
  runner.start();
  const ReleaseOnExit release(hooks);
  const ReleaseGateOnExit releaseGate(gate);
  const std::string url = endpointUrl(runner);
  static_cast<void>(initializeSession(url));
  REQUIRE(hooks->factoryCalls.load() == 1);

  Exchange creator(url, makeModernNotificationPost(kCreatorNoteMethod));
  REQUIRE(hooks->factoryEntered.waitFor(kMustHappen));
  Exchange first(url, makeModernNotificationPost(kFollowerNoteMethod));
  REQUIRE(handlers.runOne(kMustHappen));
  REQUIRE(first.waitFor(kMustHappen));
  CHECK(first.get().statusCode == kHttpAccepted);

  // The creator, on the driver thread, stops at the first message it hands to the server.
  gate->arm(handlers.driverId());
  hooks->factoryRelease.open();
  REQUIRE(gate->awaitHolding(kMustHappen));
  Exchange later(url, makeModernNotificationPost(kLaterNoteMethod));
  REQUIRE(handlers.runOne(kMustHappen));
  REQUIRE(later.waitFor(kMustHappen));
  CHECK(later.get().statusCode == kHttpAccepted);
  gate->release();

  REQUIRE(creator.waitFor(kMustHappen));
  CHECK(creator.get().statusCode == kHttpAccepted);
  CHECK(cm03Eventually([&hooks]() -> bool { return hooks->recorded().size() == 3U; }));
  const std::vector<std::string> expected {std::string(kCreatorNoteMethod), std::string(kFollowerNoteMethod), std::string(kLaterNoteMethod)};
  CHECK(hooks->recorded() == expected);
  runner.stop();
}

namespace
{

/// Creations of the stateless server that fail in a row in the nesting case.
constexpr int kFailedCreations = 16;
/// How far apart on the creator's stack the factory calls of the nesting case may be: a creation
/// made from a loop calls the factory at one depth, a nested one deeper by the frames of a
/// creation each time.
constexpr std::uintptr_t kFactoryFrameSpread = 1024U;

/// The address of the caller's frame: how deep the stack of its thread is.
auto frameAddress() -> std::uintptr_t
{
#if defined(_MSC_VER)
  return reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress());  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
#else
  return reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
#endif
}

/// The failing factory calls of the nesting case: each records the depth of its frame and its
/// thread, waits until the case lets it go, and throws.
class FailingFactoryCalls
{
public:
  /// Records a call; its number, from 1.
  auto enter(std::uintptr_t frame) -> int
  {
    const std::scoped_lock lock(mutex_);
    frames_.push_back(frame);
    threads_.push_back(std::this_thread::get_id());
    changed_.notify_all();
    return static_cast<int>(frames_.size());
  }

  [[nodiscard]] auto awaitEntered(int call) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, kMustHappen, [this, call]() -> bool { return static_cast<int>(frames_.size()) >= call; });
  }

  auto release(int call) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      released_ = std::max(released_, call);
    }
    changed_.notify_all();
  }

  auto awaitReleased(int call) -> void
  {
    std::unique_lock<std::mutex> lock(mutex_);
    static_cast<void>(changed_.wait_for(lock, kHandlerBackstop, [this, call]() -> bool { return released_ >= call; }));
  }

  /// How far apart the deepest and the shallowest call were.
  [[nodiscard]] auto frameSpread() -> std::uintptr_t
  {
    const std::scoped_lock lock(mutex_);
    const auto [lowest, highest] = std::minmax_element(frames_.begin(), frames_.end());
    return frames_.empty() ? 0U : *highest - *lowest;
  }

  [[nodiscard]] auto onOneThread() -> bool
  {
    const std::scoped_lock lock(mutex_);
    return std::all_of(threads_.begin(), threads_.end(), [this](const std::thread::id thread) -> bool { return thread == threads_.front(); });
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<std::uintptr_t> frames_;
  std::vector<std::thread::id> threads_;
  int released_ = 0;
};

/// Lets every failing factory call go when the case leaves. Declare it after the runner.
class ReleaseFactoryCallsOnExit
{
public:
  explicit ReleaseFactoryCallsOnExit(std::shared_ptr<FailingFactoryCalls> calls)
    : calls_(std::move(calls))
  {
  }

  ~ReleaseFactoryCallsOnExit() { calls_->release(std::numeric_limits<int>::max()); }

  ReleaseFactoryCallsOnExit(const ReleaseFactoryCallsOnExit &) = delete;
  ReleaseFactoryCallsOnExit(ReleaseFactoryCallsOnExit &&) = delete;
  auto operator=(const ReleaseFactoryCallsOnExit &) -> ReleaseFactoryCallsOnExit & = delete;
  auto operator=(ReleaseFactoryCallsOnExit &&) -> ReleaseFactoryCallsOnExit & = delete;

private:
  std::shared_ptr<FailingFactoryCalls> calls_;
};

}  // namespace

// Creations of the stateless server that fail in a row are each started by a message that comes
// after the one before has failed, on the thread that runs that message's handler, and each
// calls the factory once: a notification arrives during each creation, and is reported and
// dropped with it, but no creation is made for it. The factory is called at one depth of that
// thread's stack however many fail in a row, and each creator's POST is refused before the next
// factory call.
TEST_CASE("http runner: creations of the stateless server that fail in a row each call the factory once and do not nest on the creator's stack", "[concurrency][gap]")
{
  DrivenHandlers handlers;
  const DrivenRuntimes runtimes = makeDrivenRuntimes(handlers, nullptr);
  const auto hooks = std::make_shared<Hooks>();
  const auto calls = std::make_shared<FailingFactoryCalls>();
  mcp::server::ServerFactory factory = [hooks, calls]() -> std::shared_ptr<mcp::server::Server>
  {
    if (++hooks->factoryCalls == 1)
    {
      return makeServer(hooks);
    }
    calls->awaitReleased(calls->enter(frameAddress()));
    throw std::runtime_error("the stateless server cannot be built");
  };
  const auto reports = std::make_shared<ReportLog>();
  mcp::server::StreamableHttpServerRunner runner(std::move(factory), makeDrivenRunnerOptions(runtimes.runner, reports));
  runner.start();
  const ReleaseFactoryCallsOnExit release(calls);
  const std::string url = endpointUrl(runner);
  static_cast<void>(initializeSession(url));
  REQUIRE(hooks->factoryCalls.load() == 1);

  for (int call = 1; call <= kFailedCreations; ++call)
  {
    // The driver runs the creator's handler, which waits in the factory. Meanwhile only the case
    // runs handlers: a notification is deferred behind the creation.
    Exchange creator(url, makeModernNotificationPost(kCreatorNoteMethod));
    REQUIRE(calls->awaitEntered(call));
    Exchange follower(url, makeModernNotificationPost(kFollowerNoteMethod));
    REQUIRE(handlers.runOne(kMustHappen));
    REQUIRE(follower.waitFor(kMustHappen));
    REQUIRE(follower.get().statusCode == kHttpAccepted);
    calls->release(call);

    REQUIRE(creator.waitFor(kMustHappen));
    CHECK(creator.get().statusCode == kHttpBadRequest);
    CHECK(hooks->factoryCalls.load() == call + 1);
  }

  CHECK(cm03Eventually([&reports]() -> bool { return reports->countStartingWith(kDroppedNotificationReport) == static_cast<std::size_t>(kFailedCreations); }));
  CHECK(calls->onOneThread());
  INFO("the factory calls lay " << calls->frameSpread() << " bytes apart on the creator's stack");
  CHECK(calls->frameSpread() < kFactoryFrameSpread);
  runner.stop();
}

// The reviewer's failing-traffic case, made deterministic: a creation of the stateless server that
// fails calls the factory once, however many messages wait behind it. The request that started it
// is answered with the error before any other factory call, each notification deferred behind it
// is reported once and dropped, and the request deferred behind it gets the error through its
// deferral - once, also when its own deadline answered it 503 first. Nothing reaches a server, and
// the next message that comes starts a new creation.
TEST_CASE(
  "http runner: a failed creation of the stateless server calls the factory once, answers the request that started it at once and settles every message deferred behind it "
  "once",
  "[concurrency][gap]")
{
  static constexpr int kDeferredNotifications = 8;
  static constexpr std::uint16_t kHttpServiceUnavailable = 503;
  bool deadlineFirst = false;
  SECTION("the deferred request still waits when the creation fails") {}
  SECTION("the deferred request's deadline answered it 503 before the creation failed")
  {
    deadlineFirst = true;
  }

  DrivenHandlers handlers;
  const DrivenRuntimes runtimes = makeDrivenRuntimes(handlers, nullptr);
  const auto hooks = std::make_shared<Hooks>();
  hooks->blockedFactoryCall.store(2);
  hooks->failingFactoryCalls.store(1);
  const auto reports = std::make_shared<ReportLog>();
  mcp::server::StreamableHttpServerRunnerOptions options = makeDrivenRunnerOptions(runtimes.runner, reports);
  if (deadlineFirst)
  {
    options.transportOptions.http.deferredRequestTimeout = std::chrono::milliseconds {300};
  }
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), std::move(options));
  runner.start();
  const ReleaseOnExit release(hooks);
  const std::string url = endpointUrl(runner);
  // The session takes the server start() built: the stateless server is a factory call.
  static_cast<void>(initializeSession(url));
  REQUIRE(hooks->factoryCalls.load() == 1);

  // The request that starts the creation: its handler waits in the factory on the driver thread.
  Exchange creator(url, makeModernPost(40, "tools/call", std::string(kRecordTool)));
  REQUIRE(hooks->factoryEntered.waitFor(kMustHappen));
  // Meanwhile only the case runs handlers: each POST's handler defers its message behind the
  // creation.
  for (int sent = 0; sent < kDeferredNotifications; ++sent)
  {
    Exchange notification(url, makeModernNotificationPost(kFollowerNoteMethod));
    REQUIRE(handlers.runOne(kMustHappen));
    REQUIRE(notification.waitFor(kMustHappen));
    REQUIRE(notification.get().statusCode == kHttpAccepted);
  }
  Exchange deferred(url, makeModernPost(41, "tools/call", std::string(kRecordTool)));
  REQUIRE(handlers.runOne(kMustHappen));
  if (deadlineFirst)
  {
    REQUIRE(deferred.waitFor(kMustHappen));
    CHECK(deferred.get().statusCode == kHttpServiceUnavailable);
  }
  else
  {
    CHECK_FALSE(deferred.waitFor(std::chrono::milliseconds {0}));
  }
  REQUIRE(hooks->factoryCalls.load() == 2);

  hooks->factoryRelease.open();
  REQUIRE(creator.waitFor(kMustHappen));
  // No other factory call came before the creator's answer.
  CHECK(hooks->factoryCalls.load() == 2);
  const mcp_http::ServerResponse creatorAnswer = creator.get();
  INFO("the request that started the creation: " << describe(creatorAnswer));
  CHECK(isErrorFor(creatorAnswer, 40));
  if (!deadlineFirst)
  {
    REQUIRE(deferred.waitFor(kMustHappen));
    const mcp_http::ServerResponse deferredAnswer = deferred.get();
    INFO("the deferred request: " << describe(deferredAnswer));
    CHECK(isErrorFor(deferredAnswer, 41));
  }
  CHECK(cm03Eventually([&reports]() -> bool { return reports->countStartingWith(kDroppedNotificationReport) == static_cast<std::size_t>(kDeferredNotifications); }));
  REQUIRE(awaitHandlersRun(handlers));
  CHECK(hooks->followerNotes.load() == 0);
  CHECK(hooks->recorded().empty());

  // The reservation is free: the next message starts a new creation, which publishes the server.
  Exchange later(url, makeModernNotificationPost(kLaterNoteMethod));
  REQUIRE(later.waitFor(kMustHappen));
  CHECK(later.get().statusCode == kHttpAccepted);
  CHECK(hooks->factoryCalls.load() == 3);
  const std::vector<std::string> expected {std::string(kLaterNoteMethod)};
  CHECK(cm03Eventually([&hooks, &expected]() -> bool { return hooks->recorded() == expected; }));
  CHECK(reports->countStartingWith(kDroppedNotificationReport) == static_cast<std::size_t>(kDeferredNotifications));
  runner.stop();
}

// While the user's factory builds the stateless server, the stateless notifications deferred
// behind that creation are bounded: the runner defers at most 1024, answered 202, and refuses
// the next one (400) as it refuses a notification it cannot route. Once the server is published
// the deferred ones reach it, and later notifications are accepted again.
TEST_CASE("http runner: stateless notifications deferred behind the stateless server's creation are bounded and the one past the bound is refused", "[concurrency][gap]")
{
  static constexpr int kDeferredBound = 1024;
  const auto hooks = std::make_shared<Hooks>();
  hooks->blockedFactoryCall.store(2);
  mcp::server::StreamableHttpServerRunner runner(makeFactory(hooks), makeRunnerOptions(/*requireSessionId=*/true));
  runner.start();
  const ReleaseOnExit release(hooks);
  const std::string url = endpointUrl(runner);
  static_cast<void>(initializeSession(url));
  REQUIRE(hooks->factoryCalls.load() == 1);

  Exchange creator(url, makeModernNotificationPost(kCreatorNoteMethod));
  REQUIRE(hooks->factoryEntered.waitFor(kMustHappen));
  const mcp_http::HttpClientRuntime client(makeClientOptions(url));
  int accepted = 0;
  for (int sent = 0; sent < kDeferredBound; ++sent)
  {
    if (client.execute(makeModernNotificationPost(kFollowerNoteMethod)).statusCode == kHttpAccepted)
    {
      ++accepted;
    }
  }
  CHECK(accepted == kDeferredBound);
  const mcp_http::ServerResponse refused = client.execute(makeModernNotificationPost(kFollowerNoteMethod));
  INFO("the notification past the bound: " << describe(refused));
  CHECK(refused.statusCode == kHttpBadRequest);
  CHECK(hooks->followerNotes.load() == 0);

  hooks->factoryRelease.open();
  REQUIRE(creator.waitFor(kMustHappen));
  CHECK(creator.get().statusCode == kHttpAccepted);
  CHECK(cm03Eventually([&hooks]() -> bool { return hooks->followerNotes.load() == kDeferredBound && hooks->creatorNotes.load() == 1; }));
  CHECK(client.execute(makeModernNotificationPost(kFollowerNoteMethod)).statusCode == kHttpAccepted);
  CHECK(cm03Eventually([&hooks]() -> bool { return hooks->followerNotes.load() == kDeferredBound + 1; }));
  runner.stop();
}
