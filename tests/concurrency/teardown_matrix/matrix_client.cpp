// Teardown matrix: client cells (.mydocs/plans/plan-concurrency-model.md, sections 6.5 and 9.2).
//
// Objects. Each is a mcp::client::Client made by Client::create(), with an error reporter.
// - client-stdio: Client::connectStdio(), the real stdio transport and its reader thread. No
//   helper binary can be scripted, so the child process is this test executable itself, run
//   with the hidden case [cm-matrix-stdio-relay]: it connects twice to a loopback port the cell
//   listens on, copies its stdin lines to the first connection and the second connection's lines
//   to its stdout, and exits when its stdin closes. The cell plays the peer line by line.
//   Legacy mode (2025-11-25; the peer answers initialize), except stateless mode (2026-07-28;
//   the peer answers the server/discover probe) for the states subscription-open and
//   discover-probe-pending and the origin subscription-callback.
// - client-http-stateless: Client::connectHttp(StreamableHttpClientOptions, executor) in
//   stateless mode. The peer is a scripted RequestExecutor, not a socket: it answers at once,
//   or holds an exchange open until the client cancels it through ServerRequest::cancellation
//   (as HttpClientRuntime does) or the cell releases it, and serves subscriptions/listen with a
//   live SseStreamChannel. serializeExecutorCalls is false: the plan keeps that serialisation for
//   a user executor (plan 6.8, decision D9), so with the default a held exchange would keep every
//   other exchange out of the executor and the cells would show the configuration, not a defect.
//   The peer is safe for overlapping calls (PeerScript keeps its state under its mutex, each held
//   exchange under its own). HttpClientRuntime's own I/O, and with it G-03, is not covered.
// - client-http-legacy: the same wiring in legacy mode: initialize with MCP-Session-Id, the GET
//   listen loop after notifications/initialized (answered 405 unless the state needs it), the
//   DELETE of Client::stop().
//
// stop: Client::stop() on the origin's thread. drop: the last std::shared_ptr<Client> is released
// on the origin's thread; the cell's own threads use a raw pointer. ~Client stops the client on
// that thread; what the client holds is destroyed once the call the drop was made from has
// returned. A registered handler holds a marker whose destruction shows that; the cell notes a
// drop that returned first and waits for the marker when it releases everything.
// stop() is legal on every thread (plan 6.5), so a throwing stop is a failed effect (b): the
// cell notes the exception and does not call stopReturned(); a test thread then stops the client
// (not judged) to clean up.
//
// Origins (each fires once):
// - external-thread: a test thread.
// - request-handler: the client's handler of the inbound request cm/stop (registerRequestHandler).
// - notification-handler: the handler of the inbound notification cm/stop.
//   Both run on the runtime's handler executor. HTTP: the peer holds the request
//   cm/carrier-origin, sent by a test thread, and answers it with a text/event-stream body that
//   carries cm/stop before the response. In discover-probe-pending the probe's own exchange
//   carries it instead (stateless).
// - response-callback: the callback of sendRequestAsync("cm/async") on the handler executor,
//   fired when the peer answers the held cm/async.
// - subscription-callback: the handler of dispatchSubscriptionListen for a stream notification,
//   on the handler executor.
// - token-provider-or-verifier: accessToken() of the HTTP transport's AccessTokenProvider, on the
//   runtime's blocking executor: the first call after the cell armed the provider, which is the
//   one for cm/token unless another exchange of the client asks first.
// - task-work-function: the sampling handler running as the work of a task-augmented
//   sampling/createMessage from the peer (legacy mode, the handler executor).
// - two-origins-at-once: the external thread and the response callback, released together by a
//   Rendezvous (the two origins where today's stop() is allowed); with drop each releases one of
//   two owners. Which one goes first is not forced: the callback usually wins (it arrives last at
//   the rendezvous and does not block), so a cell whose outcome depends on the order can be
//   intermittent.
//
// Pending states:
// - request-in-flight(-with-timeout): sendRequest("cm/silent"), never answered (kArmedTimeout).
// - subscription-open: dispatchSubscriptionListen, acknowledged and left open.
// - live-sse-open (legacy HTTP): the GET listen exchange held open by the peer.
// - get-listen-backoff (legacy HTTP): the first GET is answered with "retry: 60000" and no event;
//   the listen thread then waits in the transport's reconnect backoff.
// - discover-probe-pending (stateless): a test thread in Client::start() whose probe the peer holds.
// - task-running (legacy): a task-augmented sampling/createMessage whose handler (the work
//   function) runs until the stop is requested.
// - legacy-handler-future-pending: the peer sends the request cm/pending; its handler returns a
//   std::future the cell completes after the stop.
//
// Effect (a). A future the test obtains before the stop is checked when the stop returns. On HTTP
// every request API blocks its caller until the exchange ends (transport send is synchronous), so a
// request in flight has no future yet; the same holds for Client::start() in discover-probe-pending
// and for the HTTP carrier requests. For those calls the cell waits, right after the stop returned
// and before it releases anything, up to kEventualReadyBound for the blocked call to return with a
// ready future, and reports the answer through expectReadyAfterFrame(): the closest deterministic
// form of (a) today.
// Effect (c). Every user callback increments the counter: the error reporters, the handlers, the
// response callback, the subscription handlers, the sampling handler, the token provider, and, on
// HTTP, the peer's RequestExecutor (the client calls it). The stdio relay is a separate process,
// so what it receives is not counted.
//
// Not applicable, in full (the table's reasons are short):
// - progress-callback: lifecycle::session::RequestOptions has no onProgress, and the client passes
//   only timeout and cancelOnTimeout to the router (client_dispatch.cpp:381-383, :550-552).
// - client-http-stateless: the only response stream read live is subscriptions/listen
//   (expectsLongLivedResponse, client.cpp:1533-1536), which is subscription-open; the GET listen
//   loop starts only after notifications/initialized, which stateless mode never sends; a
//   2026-07-28 server asks for sampling through MRTR inputRequests answered on the caller's
//   thread, not by sampling/createMessage, so there is no client-side task.
// - discover-probe-pending: every request and every subscription waits for the probe
//   (claimProbeSlot, client_protocol_mode.cpp:466-530), so no response or subscription callback
//   (nor the two-origins pair, which needs a response callback) can run while it is pending.
// - client-stdio: one protocol mode per cell; task-augmented sampling needs legacy mode
//   (2025-11-25 client capabilities), subscriptions and the probe need stateless mode.
//
// Not covered: HttpClientRuntime (sockets, TLS), the legacy HTTP+SSE fallback, elicitation and
// roots handlers, Client::listen() (dispatchSubscriptionListen is used), MRTR rounds.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <future>
#include <iostream>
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

#include "matrix.hpp"

#include <boost/asio/buffer.hpp>
#include <boost/asio/buffers_iterator.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/streambuf.hpp>
#include <boost/asio/write.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/access_token_provider.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/lifecycle/session/session_options.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/subscription.hpp>
#include <mcp/transport/http/header_utils.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>
#include <mcp/transport/http/sse_stream_channel.hpp>
#include <mcp/transport/http/streamable_http_client.hpp>
#include <mcp/transport/http/streamable_http_client_options.hpp>
#include <mcp/transport/stdio_client_options.hpp>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#elif defined(__APPLE__)
#  include <mach-o/dyld.h>
#else
#  include <filesystem>
#  include <system_error>
#endif

namespace
{

namespace jsonrpc = mcp::jsonrpc;
namespace http = mcp::transport::http;
namespace session = mcp::lifecycle::session;
using cm_matrix::CallbackCounter;
using cm_matrix::Cell;
using cm_matrix::CellOutcome;
using cm_matrix::CellProbe;
using cm_matrix::Clock;
using tcp = boost::asio::ip::tcp;

/// An origin's callback must start within this bound after the cell triggered it; else the cell
/// records why it did not (a setup problem) and stops the client from a test thread to clean up.
constexpr std::chrono::milliseconds kOriginReachBound {3000};
/// Bound for each setup step (peer connected, request seen by the peer, handler entered).
/// 15 s: a loaded CI runner (ctest runs the test binaries in parallel) can need longer than 5 s
/// for a cold stdio relay child to start and answer the initialize handshake.
constexpr std::chrono::milliseconds kSetupBound {15000};
/// A held HTTP exchange gives up after this long, so a forgotten one cannot keep a thread forever.
constexpr std::chrono::milliseconds kParkLimit {2 * cm_matrix::kHangLimit};
/// The timeout Client::start() arms for its server/discover probe (src/client/client_internal.hpp:64).
constexpr std::chrono::milliseconds kDiscoverProbeTimeout {5000};
/// The retry the peer announces on the GET listen stream (get-listen-backoff).
constexpr std::uint32_t kListenRetryMilliseconds = 60000;
constexpr std::int64_t kTaskTtlMilliseconds = 60000;

constexpr std::uint16_t kStatusOk = 200;
constexpr std::uint16_t kStatusAccepted = 202;
constexpr std::uint16_t kStatusMethodNotAllowed = 405;

constexpr std::string_view kSilentMethod = "cm/silent";
constexpr std::string_view kAsyncMethod = "cm/async";
constexpr std::string_view kStopMethod = "cm/stop";
constexpr std::string_view kPendingMethod = "cm/pending";
constexpr std::string_view kMarkerMethod = "cm/marker";
constexpr std::string_view kTokenMethod = "cm/token";
constexpr std::string_view kStateCarrierMethod = "cm/carrier-state";
constexpr std::string_view kOriginCarrierMethod = "cm/carrier-origin";
constexpr std::string_view kStreamMethod = "notifications/test/stream";
constexpr std::string_view kInitializeMethod = "initialize";
constexpr std::string_view kDiscoverMethod = "server/discover";
constexpr std::string_view kCancelledMethod = "notifications/cancelled";
constexpr std::string_view kSamplingMethod = "sampling/createMessage";
constexpr std::string_view kGetLabel = "GET";
constexpr std::string_view kStatePrompt = "state";
constexpr std::string_view kOriginPrompt = "origin";
constexpr std::string_view kSessionId = "cm-matrix-session";
constexpr std::string_view kRelayTag = "[cm-matrix-stdio-relay]";
constexpr const char *kRelayPortVariable = "MCP_CM_MATRIX_RELAY_PORT";

// ------------------------------------------------------------------ small primitives

class Event
{
public:
  auto set() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      set_ = true;
    }
    changed_.notify_all();
  }

  [[nodiscard]] auto isSet() const -> bool
  {
    const std::scoped_lock lock(mutex_);
    return set_;
  }

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit) const -> bool
  {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, limit, [this]() -> bool { return set_; });
  }

private:
  mutable std::mutex mutex_;
  mutable std::condition_variable changed_;
  bool set_ = false;
};

/// Counts the stop origins that started (their callback ran) and finished (returned, threw or gave up).
class OriginTracker
{
public:
  auto entered() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      ++entered_;
    }
    changed_.notify_all();
  }

  auto finished() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      ++finished_;
    }
    changed_.notify_all();
  }

  [[nodiscard]] auto enteredCount() -> std::size_t
  {
    const std::scoped_lock lock(mutex_);
    return entered_;
  }

  [[nodiscard]] auto waitEntered(std::size_t count, std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, limit, [this, count]() -> bool { return entered_ >= count; });
  }

  [[nodiscard]] auto waitFinished(std::size_t count, std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, limit, [this, count]() -> bool { return finished_ >= count; });
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::size_t entered_ = 0;
  std::size_t finished_ = 0;
};

/// The test-owned threads of a cell. Each sets its done event when its work returned.
class TestThreads
{
public:
  TestThreads() = default;
  TestThreads(const TestThreads &) = delete;
  auto operator=(const TestThreads &) -> TestThreads & = delete;
  TestThreads(TestThreads &&) = delete;
  auto operator=(TestThreads &&) -> TestThreads & = delete;
  ~TestThreads() = default;

  auto start(std::string name, std::function<void()> work) -> void
  {
    auto done = std::make_shared<Event>();
    std::thread thread(
      [work = std::move(work), done]() -> void
      {
        try
        {
          work();
        }
        catch (...)  // NOLINT(bugprone-empty-catch) - each work function records its own outcome
        {
        }
        done->set();
      });
    entries_.push_back(Entry {std::move(name), std::move(done), std::move(thread)});
  }

  /// Joins every thread that finishes within `limit`; returns the name of the first that did not
  /// (the caller then abandons the process, so the joinable thread is never destroyed).
  [[nodiscard]] auto joinAll(std::chrono::milliseconds limit) -> std::optional<std::string>
  {
    for (Entry &entry : entries_)
    {
      if (!entry.thread.joinable())
      {
        continue;
      }
      if (!entry.done->waitFor(limit))
      {
        return entry.name;
      }
      entry.thread.join();
    }
    return std::nullopt;
  }

private:
  struct Entry
  {
    std::string name;
    std::shared_ptr<Event> done;
    std::thread thread;
  };

  std::vector<Entry> entries_;
};

/// The completion of a synchronous call made on a test thread: ready once the call returned with a
/// ready future (or threw).
class CallCompletion
{
public:
  [[nodiscard]] auto future() const -> std::shared_future<void> { return future_; }

  auto completeWith(std::future<jsonrpc::Response> response) -> void
  {
    if (response.valid())
    {
      static_cast<void>(response.wait_for(cm_matrix::kHangLimit / 2));
    }
    promise_.set_value();
  }

  auto complete() -> void { promise_.set_value(); }

  auto fail() -> void { promise_.set_exception(std::current_exception()); }

  [[nodiscard]] auto isReady() const -> bool { return future_.wait_for(std::chrono::seconds {0}) == std::future_status::ready; }

private:
  std::promise<void> promise_;
  std::shared_future<void> future_ {promise_.get_future().share()};
};

/// Judges a blocked call for effect (a): once the stop returned and before the cell releases anything,
/// judge() waits up to a deadline for the call; the future registered with expectReadyAfterFrame() is
/// ready only if the call completed by then (the cell keeps this object alive until finish()).
class EventualCheck
{
public:
  explicit EventualCheck(std::shared_ptr<CallCompletion> call)
    : call_(std::move(call))
  {
  }

  [[nodiscard]] auto future() const -> std::shared_future<void> { return future_; }

  auto judge(Clock::time_point deadline) -> void
  {
    if (judged_)
    {
      return;
    }
    judged_ = true;
    if (call_->future().wait_until(deadline) == std::future_status::ready)
    {
      promise_.set_value();
    }
  }

private:
  std::shared_ptr<CallCompletion> call_;
  std::promise<void> promise_;
  std::shared_future<void> future_ {promise_.get_future().share()};
  bool judged_ = false;
};

// ------------------------------------------------------------------ the object's shape

enum class Wire : std::uint8_t
{
  kStdio,
  kHttp,
};

enum class Mode : std::uint8_t
{
  kLegacy,
  kStateless,
};

struct Shape
{
  Wire wire = Wire::kStdio;
  Mode mode = Mode::kLegacy;
};

auto shapeOf(const Cell &cell) -> Shape
{
  if (cell.object == cm_matrix::kObjectClientHttpStateless)
  {
    return Shape {Wire::kHttp, Mode::kStateless};
  }
  if (cell.object == cm_matrix::kObjectClientHttpLegacy)
  {
    return Shape {Wire::kHttp, Mode::kLegacy};
  }
  const bool stateless =
    cell.state == cm_matrix::kStateSubscriptionOpen || cell.state == cm_matrix::kStateDiscoverProbePending || cell.origin == cm_matrix::kOriginSubscriptionCallback;
  return Shape {Wire::kStdio, stateless ? Mode::kStateless : Mode::kLegacy};
}

auto clientApplicability(const Cell &cell) -> std::optional<std::string>
{
  const bool stdio = cell.object == cm_matrix::kObjectClientStdio;
  const bool httpStateless = cell.object == cm_matrix::kObjectClientHttpStateless;
  const bool httpLegacy = cell.object == cm_matrix::kObjectClientHttpLegacy;

  if (cell.state == cm_matrix::kStateDeferredTokenVerificationPending)
  {
    return "a client verifies no tokens; that is the HTTP server's";
  }
  if (cell.state == cm_matrix::kStateTaskAwaitingInput)
  {
    return "a client-side task never asks the server for input";
  }
  if (cell.origin == cm_matrix::kOriginProgressCallback)
  {
    return "Client::sendRequest takes no progress callback (client_dispatch.cpp:381-383)";
  }

  if (stdio)
  {
    if (cell.state == cm_matrix::kStateLiveSseOpen)
    {
      return "stdio has no SSE streams";
    }
    if (cell.state == cm_matrix::kStateGetListenBackoff)
    {
      return "stdio has no GET listen loop";
    }
    if (cell.origin == cm_matrix::kOriginTokenProviderOrVerifier)
    {
      return "stdio has no token provider";
    }
    const bool needsLegacy = cell.state == cm_matrix::kStateTaskRunning || cell.origin == cm_matrix::kOriginTaskWorkFunction;
    const bool needsStateless =
      cell.state == cm_matrix::kStateSubscriptionOpen || cell.state == cm_matrix::kStateDiscoverProbePending || cell.origin == cm_matrix::kOriginSubscriptionCallback;
    if (needsLegacy && needsStateless)
    {
      return "stdio runs one mode per cell: tasks need legacy, this needs stateless";
    }
  }

  if (httpStateless)
  {
    if (cell.state == cm_matrix::kStateLiveSseOpen)
    {
      return "stateless mode reads only the listen stream live: that is subscription-open";
    }
    if (cell.state == cm_matrix::kStateGetListenBackoff)
    {
      return "stateless mode never starts the GET listen loop";
    }
    if (cell.state == cm_matrix::kStateTaskRunning || cell.origin == cm_matrix::kOriginTaskWorkFunction)
    {
      return "stateless servers ask for sampling via MRTR inputRequests: no client task";
    }
  }

  if (httpLegacy)
  {
    if (cell.state == cm_matrix::kStateSubscriptionOpen || cell.origin == cm_matrix::kOriginSubscriptionCallback)
    {
      return "subscriptions/listen is stateless only (client_subscriptions.cpp:270)";
    }
    if (cell.state == cm_matrix::kStateDiscoverProbePending)
    {
      return "legacy mode sends no server/discover probe";
    }
  }

  if (cell.state == cm_matrix::kStateDiscoverProbePending)
  {
    if (cell.origin == cm_matrix::kOriginSubscriptionCallback)
    {
      return "no subscription opens while the probe is pending (client_subscriptions.cpp:268)";
    }
    if (cell.origin == cm_matrix::kOriginResponseCallback)
    {
      return "no request completes while the probe is pending (client_protocol_mode.cpp:466-530)";
    }
    if (cell.origin == cm_matrix::kOriginTwoOriginsAtOnce)
    {
      return "its response callback cannot run while the probe is pending (client_protocol_mode.cpp:466-530)";
    }
  }

  return std::nullopt;
}

// ------------------------------------------------------------------ messages

auto makeSuccess(const jsonrpc::RequestId &id, jsonrpc::JsonValue result = jsonrpc::JsonValue::object()) -> jsonrpc::Response
{
  jsonrpc::SuccessResponse success;
  success.id = id;
  success.result = std::move(result);
  return jsonrpc::Response {std::move(success)};
}

auto responseMessage(const jsonrpc::Response &response) -> jsonrpc::Message
{
  if (std::holds_alternative<jsonrpc::SuccessResponse>(response))
  {
    return jsonrpc::Message {std::get<jsonrpc::SuccessResponse>(response)};
  }
  return jsonrpc::Message {std::get<jsonrpc::ErrorResponse>(response)};
}

auto makeNotification(std::string_view method, jsonrpc::JsonValue params = jsonrpc::JsonValue::object()) -> jsonrpc::Notification
{
  jsonrpc::Notification notification;
  notification.method = std::string(method);
  notification.params = std::move(params);
  return notification;
}

auto makeRequest(jsonrpc::RequestId id, std::string_view method, jsonrpc::JsonValue params = jsonrpc::JsonValue::object()) -> jsonrpc::Request
{
  jsonrpc::Request request;
  request.id = std::move(id);
  request.method = std::string(method);
  request.params = std::move(params);
  return request;
}

auto initializeResult(const jsonrpc::Request &request) -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
  std::string version(mcp::sdk::kProtocolVersion20251125);
  if (request.params.has_value() && request.params->is_object() && request.params->contains("protocolVersion") && (*request.params)["protocolVersion"].is_string())
  {
    version = (*request.params)["protocolVersion"].as<std::string>();
  }
  result["protocolVersion"] = version;
  result["capabilities"] = jsonrpc::JsonValue::object();
  result["serverInfo"] = jsonrpc::JsonValue::object();
  result["serverInfo"]["name"] = "cm-matrix-peer";
  result["serverInfo"]["version"] = "1.0.0";
  return result;
}

auto discoverResult() -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
  result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
  result["supportedVersions"] = jsonrpc::JsonValue::array();
  result["supportedVersions"].push_back(std::string(mcp::sdk::kProtocolVersion20260728));
  jsonrpc::JsonValue capabilities = jsonrpc::JsonValue::object();
  capabilities["tools"] = jsonrpc::JsonValue::object();
  capabilities["tools"]["listChanged"] = true;
  result["capabilities"] = std::move(capabilities);
  return result;
}

auto subscriptionFilter() -> mcp::server::SubscriptionFilter
{
  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  return filter;
}

auto listenParams() -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["notifications"] = mcp::server::subscriptionFilterToJson(subscriptionFilter());
  return params;
}

/// A notification on the subscriptions/listen stream of request @p id.
auto makeStreamNotification(const jsonrpc::RequestId &id, std::string_view method) -> jsonrpc::Notification
{
  jsonrpc::JsonValue meta = jsonrpc::JsonValue::object();
  if (std::holds_alternative<std::int64_t>(id))
  {
    meta[std::string(mcp::sdk::kMetaSubscriptionIdKey)] = std::get<std::int64_t>(id);
  }
  else
  {
    meta[std::string(mcp::sdk::kMetaSubscriptionIdKey)] = std::get<std::string>(id);
  }
  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["_meta"] = std::move(meta);
  if (method == mcp::server::kSubscriptionsAcknowledgedNotificationMethod)
  {
    params["notifications"] = mcp::server::subscriptionFilterToJson(subscriptionFilter());
  }
  return makeNotification(method, std::move(params));
}

/// A task-augmented sampling/createMessage whose only message says @p prompt.
auto makeSamplingRequest(std::string_view id, std::string_view prompt) -> jsonrpc::Request
{
  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["maxTokens"] = 16;
  params["messages"] = jsonrpc::JsonValue::array();
  jsonrpc::JsonValue message = jsonrpc::JsonValue::object();
  message["role"] = "user";
  message["content"] = jsonrpc::JsonValue::object();
  message["content"]["type"] = "text";
  message["content"]["text"] = std::string(prompt);
  params["messages"].push_back(std::move(message));
  params["task"] = jsonrpc::JsonValue::object();
  params["task"]["ttl"] = kTaskTtlMilliseconds;
  return makeRequest(std::string(id), kSamplingMethod, std::move(params));
}

auto samplingPrompt(const jsonrpc::JsonValue &params) -> std::string
{
  if (params.is_object() && params.contains("messages") && params["messages"].is_array() && !params["messages"].empty())
  {
    const jsonrpc::JsonValue &first = params["messages"][0];
    if (first.contains("content") && first["content"].contains("text") && first["content"]["text"].is_string())
    {
      return first["content"]["text"].as<std::string>();
    }
  }
  return {};
}

auto describe(const jsonrpc::Message &message) -> std::string
{
  if (const auto *request = std::get_if<jsonrpc::Request>(&message))
  {
    return "request " + request->method;
  }
  if (const auto *notification = std::get_if<jsonrpc::Notification>(&message))
  {
    return "notification " + notification->method;
  }
  return "response";
}

auto sseEvent(const jsonrpc::Message &message) -> std::string
{
  return "event: message\ndata: " + jsonrpc::serializeMessage(message) + "\n\n";
}

auto jsonResponse(const jsonrpc::Response &response) -> http::ServerResponse
{
  http::ServerResponse reply;
  reply.statusCode = kStatusOk;
  reply.headers.push_back(http::Header {std::string(http::kHeaderContentType), "application/json"});
  reply.body = jsonrpc::serializeMessage(responseMessage(response));
  return reply;
}

auto sseResponse(const std::vector<jsonrpc::Message> &messages) -> http::ServerResponse
{
  http::ServerResponse reply;
  reply.statusCode = kStatusOk;
  reply.headers.push_back(http::Header {std::string(http::kHeaderContentType), "text/event-stream"});
  for (const jsonrpc::Message &message : messages)
  {
    reply.body += sseEvent(message);
  }
  return reply;
}

auto statusResponse(std::uint16_t status) -> http::ServerResponse
{
  http::ServerResponse reply;
  reply.statusCode = status;
  return reply;
}

// ------------------------------------------------------------------ the peer

enum class GetPolicy : std::uint8_t
{
  /// 405: the listen loop ends at once.
  kRefuse,
  /// Every GET is held open until the client cancels it (live-sse-open).
  kHold,
  /// The first GET returns "retry: 60000" and no event, later GETs are held (get-listen-backoff).
  kRetryThenHold,
};

/// An HTTP exchange the peer holds open.
struct HeldExchange
{
  HeldExchange(std::string heldMethod, jsonrpc::RequestId heldId)
    : method(std::move(heldMethod))
    , id(std::move(heldId))
  {
  }

  std::string method;
  jsonrpc::RequestId id;
  std::mutex mutex;
  std::condition_variable changed;
  std::optional<http::ServerResponse> answer;
  bool cancelled = false;
};

class StdioRelay;

/// The scripted server: what it saw, what it holds, and how it answers. Shared by the stdio relay
/// thread, the HTTP executor and the cell.
class PeerScript
{
public:
  // -- configuration, set before the client starts
  auto holdProbe() -> void { holdProbe_.store(true); }
  auto setGetPolicy(GetPolicy policy) -> void { getPolicy_.store(policy); }
  auto setStateCarrierMessages(std::vector<jsonrpc::Message> messages) -> void
  {
    const std::scoped_lock lock(mutex_);
    stateCarrierMessages_ = std::move(messages);
  }

  [[nodiscard]] auto probeHeld() const -> bool { return holdProbe_.load(); }

  // -- traffic
  auto recordRequest(const jsonrpc::Request &request) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      requests_.push_back(Seen {request, false});
    }
    changed_.notify_all();
  }

  auto recordLabel(std::string label) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      labels_.push_back(std::move(label));
    }
    changed_.notify_all();
  }

  [[nodiscard]] auto waitForRequest(std::string_view method, std::chrono::milliseconds limit) -> std::optional<jsonrpc::RequestId>
  {
    std::unique_lock lock(mutex_);
    std::optional<jsonrpc::RequestId> found;
    changed_.wait_for(lock,
                      limit,
                      [this, method, &found]() -> bool
                      {
                        for (const Seen &seen : requests_)
                        {
                          if (seen.request.method == method)
                          {
                            found = seen.request.id;
                            return true;
                          }
                        }
                        return false;
                      });
    return found;
  }

  [[nodiscard]] auto labelCount(std::string_view label) const -> std::size_t
  {
    const std::scoped_lock lock(mutex_);
    std::size_t count = 0;
    for (const std::string &seen : labels_)
    {
      if (seen == label)
      {
        ++count;
      }
    }
    return count;
  }

  [[nodiscard]] auto waitForLabel(std::string_view label, std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock,
                             limit,
                             [this, label]() -> bool
                             {
                               for (const std::string &seen : labels_)
                               {
                                 if (seen == label)
                                 {
                                   return true;
                                 }
                               }
                               return false;
                             });
  }

  /// The unanswered stdio requests of @p method (all methods when empty), marked answered.
  [[nodiscard]] auto takeUnanswered(std::string_view method) -> std::vector<jsonrpc::Request>
  {
    const std::scoped_lock lock(mutex_);
    std::vector<jsonrpc::Request> taken;
    for (Seen &seen : requests_)
    {
      if (!seen.answered && (method.empty() || seen.request.method == method))
      {
        seen.answered = true;
        taken.push_back(seen.request);
      }
    }
    return taken;
  }

  auto markAnswered(const jsonrpc::RequestId &id) -> void
  {
    const std::scoped_lock lock(mutex_);
    for (Seen &seen : requests_)
    {
      if (seen.request.id == id)
      {
        seen.answered = true;
      }
    }
  }

  // -- HTTP held exchanges
  [[nodiscard]] auto waitForHeld(std::string_view method, std::chrono::milliseconds limit) -> std::shared_ptr<HeldExchange>
  {
    std::unique_lock lock(mutex_);
    std::shared_ptr<HeldExchange> found;
    changed_.wait_for(lock,
                      limit,
                      [this, method, &found]() -> bool
                      {
                        for (const std::shared_ptr<HeldExchange> &held : held_)
                        {
                          if (held->method == method)
                          {
                            found = held;
                            return true;
                          }
                        }
                        return false;
                      });
    return found;
  }

  [[nodiscard]] auto isHeld(std::string_view method) const -> bool
  {
    const std::scoped_lock lock(mutex_);
    for (const std::shared_ptr<HeldExchange> &held : held_)
    {
      if (held->method == method)
      {
        return true;
      }
    }
    return false;
  }

  /// Answers the oldest held exchange of @p method with what @p reply builds from its request id.
  auto releaseHeld(std::string_view method, const std::function<http::ServerResponse(const jsonrpc::RequestId &)> &reply) -> bool
  {
    std::shared_ptr<HeldExchange> target;
    {
      const std::scoped_lock lock(mutex_);
      for (const std::shared_ptr<HeldExchange> &held : held_)
      {
        if (held->method == method)
        {
          target = held;
          break;
        }
      }
    }
    if (!target)
    {
      return false;
    }
    {
      const std::scoped_lock lock(target->mutex);
      target->answer = reply(target->id);
    }
    target->changed.notify_all();
    return true;
  }

  /// The late answer of every exchange still held: requests get a success response, a held GET a 405.
  auto releaseAllHeld() -> void
  {
    std::vector<std::shared_ptr<HeldExchange>> held;
    {
      const std::scoped_lock lock(mutex_);
      held = held_;
    }
    for (const std::shared_ptr<HeldExchange> &exchange : held)
    {
      {
        const std::scoped_lock lock(exchange->mutex);
        if (exchange->method == kGetLabel)
        {
          exchange->answer = statusResponse(kStatusMethodNotAllowed);
        }
        else if (exchange->method == kDiscoverMethod)
        {
          exchange->answer = jsonResponse(makeSuccess(exchange->id, discoverResult()));
        }
        else
        {
          exchange->answer = jsonResponse(makeSuccess(exchange->id));
        }
      }
      exchange->changed.notify_all();
    }
  }

  // -- subscriptions/listen streams (HTTP)
  [[nodiscard]] auto listenChannel(const jsonrpc::RequestId &id) const -> std::shared_ptr<http::SseStreamChannel>
  {
    const std::scoped_lock lock(mutex_);
    for (const auto &[listenId, channel] : listens_)
    {
      if (listenId == id)
      {
        return channel;
      }
    }
    return nullptr;
  }

  auto finishListens() -> void
  {
    std::vector<std::pair<jsonrpc::RequestId, std::shared_ptr<http::SseStreamChannel>>> listens;
    {
      const std::scoped_lock lock(mutex_);
      listens = listens_;
    }
    for (const auto &entry : listens)
    {
      entry.second->finish();
    }
  }

  /// The executor: what the server answers to one exchange.
  auto serveHttp(const http::ServerRequest &request) -> http::ServerResponse
  {
    if (request.method == http::ServerRequestMethod::kDelete)
    {
      recordLabel("DELETE");
      return statusResponse(kStatusOk);
    }

    if (request.method == http::ServerRequestMethod::kGet)
    {
      std::size_t getNumber = 0;
      {
        const std::scoped_lock lock(mutex_);
        getNumber = ++gets_;
      }
      recordLabel(std::string(kGetLabel));
      const GetPolicy policy = getPolicy_.load();
      if (policy == GetPolicy::kRefuse)
      {
        return statusResponse(kStatusMethodNotAllowed);
      }
      if (policy == GetPolicy::kRetryThenHold && getNumber == 1)
      {
        http::ServerResponse reply = statusResponse(kStatusOk);
        reply.headers.push_back(http::Header {std::string(http::kHeaderContentType), "text/event-stream"});
        reply.body = "retry: " + std::to_string(kListenRetryMilliseconds) + "\n\n";
        return reply;
      }
      return park(request, std::string(kGetLabel), jsonrpc::RequestId {std::string(kGetLabel)});
    }

    const jsonrpc::Message message = jsonrpc::parseMessage(request.body);
    const auto *rpcRequest = std::get_if<jsonrpc::Request>(&message);
    if (rpcRequest == nullptr)
    {
      recordLabel(describe(message));
      return statusResponse(kStatusAccepted);
    }

    recordRequest(*rpcRequest);
    const std::string &method = rpcRequest->method;
    if (method == kInitializeMethod)
    {
      http::ServerResponse reply = jsonResponse(makeSuccess(rpcRequest->id, initializeResult(*rpcRequest)));
      reply.headers.push_back(http::Header {std::string(http::kHeaderMcpSessionId), std::string(kSessionId)});
      return reply;
    }
    if (method == kDiscoverMethod)
    {
      if (holdProbe_.load())
      {
        return park(request, method, rpcRequest->id);
      }
      return jsonResponse(makeSuccess(rpcRequest->id, discoverResult()));
    }
    if (method == mcp::server::kSubscriptionsListenMethod)
    {
      auto channel = std::make_shared<http::SseStreamChannel>();
      static_cast<void>(channel->write(sseEvent(jsonrpc::Message {makeStreamNotification(rpcRequest->id, mcp::server::kSubscriptionsAcknowledgedNotificationMethod)})));
      {
        const std::scoped_lock lock(mutex_);
        listens_.emplace_back(rpcRequest->id, channel);
      }
      http::ServerResponse reply = statusResponse(kStatusOk);
      reply.headers.push_back(http::Header {std::string(http::kHeaderContentType), "text/event-stream"});
      reply.sse = http::SseStreamResponse {};
      reply.sse->terminateStream = false;
      reply.sse->live = channel;
      return reply;
    }
    if (method == kStateCarrierMethod)
    {
      std::vector<jsonrpc::Message> messages;
      {
        const std::scoped_lock lock(mutex_);
        messages = stateCarrierMessages_;
      }
      messages.push_back(responseMessage(makeSuccess(rpcRequest->id)));
      return sseResponse(messages);
    }
    if (method == kSilentMethod || method == kAsyncMethod || method == kOriginCarrierMethod)
    {
      return park(request, method, rpcRequest->id);
    }
    return jsonResponse(makeSuccess(rpcRequest->id));
  }

private:
  struct Seen
  {
    jsonrpc::Request request;
    bool answered = false;
  };

  /// Holds the exchange until the cell answers it or the client cancels it (the way HttpClientRuntime
  /// observes ServerRequest::cancellation).
  auto park(const http::ServerRequest &request, std::string method, jsonrpc::RequestId id) -> http::ServerResponse
  {
    auto held = std::make_shared<HeldExchange>(std::move(method), std::move(id));
    {
      const std::scoped_lock lock(mutex_);
      held_.push_back(held);
    }
    changed_.notify_all();

    if (request.cancellation)
    {
      request.cancellation->setHook(
        [held]() -> void
        {
          {
            const std::scoped_lock lock(held->mutex);
            held->cancelled = true;
          }
          held->changed.notify_all();
        });
    }

    std::optional<http::ServerResponse> answer;
    bool cancelled = false;
    {
      std::unique_lock lock(held->mutex);
      held->changed.wait_for(lock, kParkLimit, [&held]() -> bool { return held->answer.has_value() || held->cancelled; });
      answer = held->answer;
      cancelled = held->cancelled;
    }

    if (request.cancellation)
    {
      request.cancellation->clearHook();
    }
    {
      const std::scoped_lock lock(mutex_);
      for (auto it = held_.begin(); it != held_.end(); ++it)
      {
        if (*it == held)
        {
          held_.erase(it);
          break;
        }
      }
    }
    changed_.notify_all();

    if (answer.has_value() && !cancelled)
    {
      return std::move(*answer);
    }
    throw std::runtime_error(cancelled ? "cm matrix peer: the client cancelled the exchange" : "cm matrix peer: the exchange was held past the park limit");
  }

  std::atomic<bool> holdProbe_ {false};
  std::atomic<GetPolicy> getPolicy_ {GetPolicy::kRefuse};
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<Seen> requests_;
  std::vector<std::string> labels_;
  std::vector<std::shared_ptr<HeldExchange>> held_;
  std::vector<std::pair<jsonrpc::RequestId, std::shared_ptr<http::SseStreamChannel>>> listens_;
  std::vector<jsonrpc::Message> stateCarrierMessages_;
  std::size_t gets_ = 0;
};

// ------------------------------------------------------------------ the stdio relay (test side)

auto currentExecutablePath() -> std::string
{
#if defined(_WIN32)
  std::string path(32768, '\0');
  const DWORD length = GetModuleFileNameA(nullptr, path.data(), static_cast<DWORD>(path.size()));
  path.resize(length);
  return path;
#elif defined(__APPLE__)
  std::uint32_t size = 0;
  static_cast<void>(_NSGetExecutablePath(nullptr, &size));
  std::string path(size, '\0');
  if (_NSGetExecutablePath(path.data(), &size) != 0)
  {
    return {};
  }
  path.resize(std::strlen(path.c_str()));
  return path;
#else
  std::error_code error;
  const std::filesystem::path path = std::filesystem::read_symlink("/proc/self/exe", error);
  return error ? std::string() : path.string();
#endif
}

/// The cell's side of the stdio peer: accepts the relay child's two connections (its stdin lines
/// arrive on the first, the second feeds its stdout), reads what the client wrote on a thread and
/// answers what the script answers at once.
class StdioRelay
{
public:
  explicit StdioRelay(std::shared_ptr<PeerScript> script)
    : script_(std::move(script))
    , acceptor_(io_, tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0))
    , fromClient_(io_)
    , toClient_(io_)
  {
  }

  StdioRelay(const StdioRelay &) = delete;
  auto operator=(const StdioRelay &) -> StdioRelay & = delete;
  StdioRelay(StdioRelay &&) = delete;
  auto operator=(StdioRelay &&) -> StdioRelay & = delete;
  ~StdioRelay() = default;

  [[nodiscard]] auto port() const -> std::uint16_t { return acceptor_.local_endpoint().port(); }

  /// Starts the thread that accepts the child (bounded) and then reads what the client writes.
  auto start() -> void
  {
    thread_ = std::thread([this]() -> void { run(); });
  }

  [[nodiscard]] auto waitConnected(std::chrono::milliseconds limit) -> bool { return connected_.waitFor(limit); }

  /// Writes one message to the client (the child's stdout); false when the child is gone.
  auto write(const jsonrpc::Message &message) -> bool
  {
    if (!connected_.isSet())
    {
      return false;
    }
    std::string line = jsonrpc::serializeMessage(message);
    line.push_back('\n');
    const std::scoped_lock lock(writeMutex_);
    boost::system::error_code error;
    boost::asio::write(toClient_, boost::asio::buffer(line), error);
    return !error;
  }

  /// Waits until the reader thread ended (the child closed its connection when its stdin closed).
  [[nodiscard]] auto waitFinished(std::chrono::milliseconds limit) -> bool { return finished_.waitFor(limit); }

  auto join() -> void
  {
    if (thread_.joinable())
    {
      thread_.join();
    }
  }

private:
  auto run() -> void
  {
    acceptor_.async_accept(fromClient_,
                           [this](const boost::system::error_code &first) -> void
                           {
                             if (first)
                             {
                               return;
                             }
                             acceptor_.async_accept(toClient_,
                                                    [this](const boost::system::error_code &second) -> void
                                                    {
                                                      if (!second)
                                                      {
                                                        connected_.set();
                                                      }
                                                    });
                           });
    io_.run_for(kSetupBound);
    if (!connected_.isSet())
    {
      finished_.set();
      return;
    }

    boost::asio::streambuf buffer;
    while (true)
    {
      boost::system::error_code error;
      const std::size_t length = boost::asio::read_until(fromClient_, buffer, '\n', error);
      if (error)
      {
        break;
      }
      const auto begin = boost::asio::buffers_begin(buffer.data());
      const std::string line(begin, begin + static_cast<std::ptrdiff_t>(length));
      buffer.consume(length);
      serve(line);
    }
    finished_.set();
  }

  auto serve(const std::string &line) -> void
  {
    jsonrpc::Message message;
    try
    {
      message = jsonrpc::parseMessage(line);
    }
    catch (const std::exception &)
    {
      script_->recordLabel("unparsable line");
      return;
    }

    const auto *request = std::get_if<jsonrpc::Request>(&message);
    if (request == nullptr)
    {
      script_->recordLabel(describe(message));
      return;
    }

    script_->recordRequest(*request);
    if (request->method == kInitializeMethod)
    {
      script_->markAnswered(request->id);
      static_cast<void>(write(responseMessage(makeSuccess(request->id, initializeResult(*request)))));
    }
    else if (request->method == kDiscoverMethod && !script_->probeHeld())
    {
      script_->markAnswered(request->id);
      static_cast<void>(write(responseMessage(makeSuccess(request->id, discoverResult()))));
    }
    else if (request->method == mcp::server::kSubscriptionsListenMethod)
    {
      script_->markAnswered(request->id);
      static_cast<void>(write(jsonrpc::Message {makeStreamNotification(request->id, mcp::server::kSubscriptionsAcknowledgedNotificationMethod)}));
    }
  }

  std::shared_ptr<PeerScript> script_;
  boost::asio::io_context io_;
  tcp::acceptor acceptor_;
  tcp::socket fromClient_;
  tcp::socket toClient_;
  std::mutex writeMutex_;
  Event connected_;
  Event finished_;
  std::thread thread_;
};

// ------------------------------------------------------------------ token provider

/// Fires the origin from the first accessToken() call after arm(), whichever exchange asks.
class MatrixTokenProvider final : public mcp::auth::AccessTokenProvider
{
public:
  MatrixTokenProvider(std::shared_ptr<CallbackCounter> counter, std::function<void()> onArmedCall)
    : counter_(std::move(counter))
    , onArmedCall_(std::move(onArmedCall))
  {
  }

  auto arm() -> void { armed_.store(true); }
  auto disarm() -> void { armed_.store(false); }

  [[nodiscard]] auto accessToken() -> std::optional<std::string> override
  {
    counter_->hit("token provider accessToken");
    if (armed_.exchange(false))
    {
      onArmedCall_();
    }
    return std::string("cm-matrix-token");
  }

  auto handleUnauthorized(const mcp::auth::AccessTokenRejection & /*rejection*/) -> void override { counter_->hit("token provider handleUnauthorized"); }

  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override
  {
    counter_->hit("token provider authorizationContext");
    return std::string("cm-matrix-context");
  }

private:
  std::shared_ptr<CallbackCounter> counter_;
  std::function<void()> onArmedCall_;
  std::atomic<bool> armed_ {false};
};

// ------------------------------------------------------------------ the rig

enum class HandleSlot : std::uint8_t
{
  kPrimary,
  kSecondary,
};

/// The owners of the client. The cell's threads use a raw pointer; "drop" releases these.
class ClientHandles
{
public:
  auto set(std::shared_ptr<mcp::client::Client> client) -> void
  {
    const std::scoped_lock lock(mutex_);
    primary_ = std::move(client);
  }

  auto addSecondOwner() -> void
  {
    const std::scoped_lock lock(mutex_);
    secondary_ = primary_;
  }

  /// Releases one owner outside the lock, so ~Client never runs under it.
  auto release(HandleSlot slot) -> void
  {
    std::shared_ptr<mcp::client::Client> released;
    {
      const std::scoped_lock lock(mutex_);
      released = std::move(slot == HandleSlot::kPrimary ? primary_ : secondary_);
    }
    released.reset();
  }

  auto releaseAll() -> void
  {
    release(HandleSlot::kSecondary);
    release(HandleSlot::kPrimary);
  }

  [[nodiscard]] auto empty() const -> bool
  {
    const std::scoped_lock lock(mutex_);
    return !primary_ && !secondary_;
  }

  /// A shared reference to the client the cell's send threads use (the primary handle - the
  /// client ClientRig::client points at). A send thread outlives the origin's handle drop, so it
  /// holds this reference: the client, and everything a send touches, stays alive across the
  /// thread, and release() only ever drops the handles' own references.
  [[nodiscard]] auto acquireForSend() -> std::shared_ptr<mcp::client::Client>
  {
    const std::scoped_lock lock(mutex_);
    return primary_;
  }

private:
  mutable std::mutex mutex_;
  std::shared_ptr<mcp::client::Client> primary_;
  std::shared_ptr<mcp::client::Client> secondary_;
};

/// Sets its event when destroyed; a handler registered in the client holds it, so the event
/// shows when ~Client destroyed its router.
class DestructionMarker
{
public:
  explicit DestructionMarker(std::shared_ptr<Event> destroyed)
    : destroyed_(std::move(destroyed))
  {
  }

  DestructionMarker(const DestructionMarker &) = delete;
  auto operator=(const DestructionMarker &) -> DestructionMarker & = delete;
  DestructionMarker(DestructionMarker &&) = delete;
  auto operator=(DestructionMarker &&) -> DestructionMarker & = delete;
  ~DestructionMarker() { destroyed_->set(); }

private:
  std::shared_ptr<Event> destroyed_;
};

struct ClientRig
{
  ClientRig(Cell rigCell, CellProbe rigProbe)
    : cell(std::move(rigCell))
    , probe(std::move(rigProbe))
    , shape(shapeOf(cell))
    , script(std::make_shared<PeerScript>())
  {
  }

  Cell cell;
  CellProbe probe;
  Shape shape;
  std::shared_ptr<PeerScript> script;
  std::shared_ptr<StdioRelay> relay;
  std::shared_ptr<MatrixTokenProvider> tokenProvider;
  ClientHandles handles;
  /// Valid until the last handle is released; the cell's threads use it.
  mcp::client::Client *client = nullptr;
  std::shared_ptr<Event> destroyed = std::make_shared<Event>();
  OriginTracker tracker;
  std::shared_ptr<cm_matrix::Rendezvous> rendezvous;
  /// The in-callback origin fires once, and only after the cell armed it.
  std::atomic<bool> callbackOriginArmed {false};
  /// A stop threw or an origin never fired: the client may still run and is stopped to clean up.
  std::atomic<bool> stopFailed {false};
  Event stopRequested;
  Event stateAcknowledged;
  Event originAcknowledged;
  Event pendingHandlerEntered;
  Event stateTaskEntered;
  std::promise<jsonrpc::Response> pendingHandlerPromise;
  std::future<jsonrpc::Response> pendingHandlerFuture {pendingHandlerPromise.get_future()};
  std::atomic<bool> pendingHandlerReleased {false};
  std::optional<jsonrpc::RequestId> originListenId;
  TestThreads threads;
  /// Blocked calls judged for effect (a) right after the stop (see EventualCheck).
  std::vector<std::shared_ptr<EventualCheck>> eventualChecks;
};

/// Registers a blocked call for effect (a); judged right after the stop (see EventualCheck).
auto expectCallReady(ClientRig &rig, std::string label, const std::shared_ptr<CallCompletion> &call) -> void
{
  auto check = std::make_shared<EventualCheck>(call);
  rig.probe.expectReadyAfterFrame(std::move(label), check->future());
  rig.eventualChecks.push_back(std::move(check));
}

auto isStop(const Cell &cell) -> bool
{
  return !cell.drops();
}

/// The stop origin: stop() or drop, then report the return to the probe on this same thread.
auto fireStop(ClientRig &rig, std::string_view origin, HandleSlot slot) -> void
{
  if (rig.rendezvous && !rig.rendezvous->arriveAndWait(kOriginReachBound))
  {
    rig.probe.setupProblem("the two stop origins did not meet within " + std::to_string(kOriginReachBound.count()) + " ms; " + std::string(origin) + " did not fire");
    rig.stopFailed.store(true);
    rig.tracker.finished();
    return;
  }

  rig.stopRequested.set();
  const Clock::time_point started = Clock::now();
  if (rig.cell.drops())
  {
    rig.handles.release(slot);
    rig.probe.stopReturned(origin, started);
    if (rig.handles.empty() && !rig.destroyed->isSet())
    {
      rig.probe.note("the drop on " + std::string(origin) + " returned before what the client holds was destroyed (the call it was made from still runs)");
    }
  }
  else
  {
    try
    {
      rig.client->stop();
      rig.probe.stopReturned(origin, started);
    }
    catch (const std::exception &error)
    {
      rig.stopFailed.store(true);
      rig.probe.setupProblem("(b) Client::stop() on " + std::string(origin) + " threw: " + error.what());
    }
  }
  rig.tracker.finished();
}

/// An in-callback origin: fires once, after the cell armed it.
auto fireArmedOrigin(ClientRig &rig, std::string_view origin, HandleSlot slot) -> void
{
  if (!rig.callbackOriginArmed.exchange(false))
  {
    return;
  }
  rig.tracker.entered();
  fireStop(rig, origin, slot);
}

auto makeCounterReporter(const std::shared_ptr<CallbackCounter> &counter, std::string prefix) -> mcp::sdk::ErrorReporter
{
  return [counter, prefix = std::move(prefix)](const mcp::sdk::ErrorEvent &event) -> void { counter->hit(prefix + std::string(event.component())); };
}

/// Registers every handler of the cell on the client; each increments the counter on entry.
auto registerCallbacks(const std::shared_ptr<ClientRig> &rig) -> void
{
  const std::shared_ptr<CallbackCounter> counter = rig->probe.counter();
  mcp::client::Client &client = *rig->client;

  client.registerRequestHandler(std::string(kStopMethod),
                                [counter, rig](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                {
                                  counter->hit("request handler cm/stop");
                                  if (rig->cell.origin == cm_matrix::kOriginRequestHandler)
                                  {
                                    fireArmedOrigin(*rig, cm_matrix::kOriginRequestHandler, HandleSlot::kPrimary);
                                  }
                                  std::promise<jsonrpc::Response> promise;
                                  promise.set_value(makeSuccess(request.id));
                                  return promise.get_future();
                                });

  client.registerNotificationHandler(std::string(kStopMethod),
                                     [counter, rig](const jsonrpc::RequestContext &, const jsonrpc::Notification &) -> void
                                     {
                                       counter->hit("notification handler cm/stop");
                                       if (rig->cell.origin == cm_matrix::kOriginNotificationHandler)
                                       {
                                         fireArmedOrigin(*rig, cm_matrix::kOriginNotificationHandler, HandleSlot::kPrimary);
                                       }
                                     });

  client.registerRequestHandler(std::string(kPendingMethod),
                                [counter, rig](const jsonrpc::RequestContext &, const jsonrpc::Request &) -> std::future<jsonrpc::Response>
                                {
                                  counter->hit("request handler cm/pending");
                                  rig->pendingHandlerEntered.set();
                                  return std::move(rig->pendingHandlerFuture);
                                });

  client.registerNotificationHandler(std::string(kMarkerMethod),
                                     [counter, marker = std::make_shared<DestructionMarker>(rig->destroyed)](const jsonrpc::RequestContext &, const jsonrpc::Notification &) -> void
                                     {
                                       static_cast<void>(marker);
                                       counter->hit("notification handler cm/marker");
                                     });

  const bool tasks = rig->cell.state == cm_matrix::kStateTaskRunning || rig->cell.origin == cm_matrix::kOriginTaskWorkFunction;
  if (tasks)
  {
    session::TasksCapability tasksCapability;
    tasksCapability.samplingCreateMessage = true;
    mcp::client::ClientInitializeConfiguration configuration;
    configuration.protocolVersion = std::string(mcp::sdk::kProtocolVersion20251125);
    configuration.capabilities = session::ClientCapabilities(std::nullopt, session::SamplingCapability {}, std::nullopt, tasksCapability, std::nullopt);
    client.setInitializeConfiguration(std::move(configuration));
    client.setSamplingCreateMessageHandler(
      [counter, rig](const mcp::client::SamplingCreateMessageContext &, const jsonrpc::JsonValue &params) -> std::optional<jsonrpc::JsonValue>
      {
        counter->hit("sampling handler (task work function)");
        const std::string prompt = samplingPrompt(params);
        if (prompt == kOriginPrompt)
        {
          fireArmedOrigin(*rig, cm_matrix::kOriginTaskWorkFunction, HandleSlot::kPrimary);
        }
        else if (prompt == kStatePrompt)
        {
          // The running task: user code that returns once the stop is requested.
          rig->stateTaskEntered.set();
          static_cast<void>(rig->stopRequested.waitFor(cm_matrix::kHangLimit));
        }
        return std::nullopt;
      });
  }
  else if (rig->shape.mode == Mode::kLegacy)
  {
    mcp::client::ClientInitializeConfiguration configuration;
    configuration.protocolVersion = std::string(mcp::sdk::kProtocolVersion20251125);
    client.setInitializeConfiguration(std::move(configuration));
  }
}

auto subscriptionHandler(const std::shared_ptr<ClientRig> &rig, bool origin) -> jsonrpc::NotificationHandler
{
  const std::shared_ptr<CallbackCounter> counter = rig->probe.counter();
  return [counter, rig, origin](const jsonrpc::RequestContext &, const jsonrpc::Notification &notification) -> void
  {
    counter->hit(origin ? "subscription handler (origin)" : "subscription handler (state)");
    if (notification.method == mcp::server::kSubscriptionsAcknowledgedNotificationMethod)
    {
      (origin ? rig->originAcknowledged : rig->stateAcknowledged).set();
      return;
    }
    if (origin && notification.method == kStreamMethod)
    {
      fireArmedOrigin(*rig, cm_matrix::kOriginSubscriptionCallback, HandleSlot::kPrimary);
    }
  };
}

/// Creates, wires and connects the client; the peer is ready for start().
auto buildClient(const std::shared_ptr<ClientRig> &rig) -> bool
{
  const std::shared_ptr<CallbackCounter> counter = rig->probe.counter();
  session::SessionOptions sessionOptions;
  sessionOptions.errorReporter = makeCounterReporter(counter, "client error reporter: ");
  std::shared_ptr<mcp::client::Client> client = mcp::client::Client::create(std::move(sessionOptions));
  if (!client)
  {
    rig->probe.setupProblem("Client::create returned null");
    return false;
  }
  rig->client = client.get();
  rig->handles.set(std::move(client));
  registerCallbacks(rig);

  if (rig->shape.mode == Mode::kStateless)
  {
    rig->client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  }

  if (rig->shape.wire == Wire::kStdio)
  {
    const std::string executable = currentExecutablePath();
    if (executable.empty())
    {
      rig->probe.setupProblem("cannot find this executable's path for the stdio relay child");
      return false;
    }
    rig->relay = std::make_shared<StdioRelay>(rig->script);
    mcp::transport::StdioClientOptions options;
    options.executablePath = executable;
    options.arguments = {std::string(kRelayTag), "--out", "%stderr"};
    options.environment = {std::string(kRelayPortVariable) + "=" + std::to_string(rig->relay->port())};
    rig->client->connectStdio(options);
    rig->relay->start();
    return true;
  }

  http::StreamableHttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:8080/mcp";
  options.enableGetListen = rig->shape.mode == Mode::kLegacy;
  options.errorReporter = makeCounterReporter(counter, "HTTP transport error reporter: ");
  if (rig->cell.origin == cm_matrix::kOriginTokenProviderOrVerifier)
  {
    // The provider must not be the rig's last strong reference: the rig holds the
    // provider and the client's transport options hold it too, so a strong rig
    // capture closes a cycle that survives the cell and the process exit
    // (LeakSanitizer). The lambda locks weakly: the origin fires only while the
    // rig is alive, and the rig is alive for the whole cell.
    const std::weak_ptr<ClientRig> rigWeak = rig;
    rig->tokenProvider = std::make_shared<MatrixTokenProvider>(counter,
                                                               [rigWeak]() -> void
                                                               {
                                                                 const std::shared_ptr<ClientRig> cell = rigWeak.lock();
                                                                 if (!cell)
                                                                 {
                                                                   return;
                                                                 }
                                                                 cell->tracker.entered();
                                                                 fireStop(*cell, cm_matrix::kOriginTokenProviderOrVerifier, HandleSlot::kPrimary);
                                                               });
    options.accessTokenProvider = rig->tokenProvider;
  }
  if (rig->cell.state == cm_matrix::kStateLiveSseOpen)
  {
    rig->script->setGetPolicy(GetPolicy::kHold);
  }
  else if (rig->cell.state == cm_matrix::kStateGetListenBackoff)
  {
    rig->script->setGetPolicy(GetPolicy::kRetryThenHold);
  }
  // Overlapping exchanges: a user executor keeps serialisation by decision D9 (see the header).
  options.serializeExecutorCalls = false;
  const std::shared_ptr<PeerScript> script = rig->script;
  rig->client->connectHttp(std::move(options),
                           [script, counter](const http::ServerRequest &request) -> http::ServerResponse
                           {
                             counter->hit(request.method == http::ServerRequestMethod::kPost    ? "peer executor POST"
                                            : request.method == http::ServerRequestMethod::kGet ? "peer executor GET"
                                                                                                : "peer executor DELETE");
                             return script->serveHttp(request);
                           });
  return true;
}

/// Starts the client and completes the handshake (legacy initialize, or the stateless probe that
/// start() itself sends). Not for discover-probe-pending, whose start() runs on its own thread.
auto startClient(const std::shared_ptr<ClientRig> &rig) -> bool
{
  rig->client->start();
  if (rig->relay && !rig->relay->waitConnected(kSetupBound))
  {
    rig->probe.setupProblem("the stdio relay child did not connect");
    return false;
  }
  if (rig->shape.mode == Mode::kStateless)
  {
    if (rig->client->activeProtocolMode() != mcp::client::ClientProtocolMode::kStateless)
    {
      rig->probe.setupProblem("the stateless client did not adopt the peer's server/discover answer");
      return false;
    }
    return true;
  }

  std::future<jsonrpc::Response> initialized = rig->client->initialize();
  if (initialized.wait_for(kSetupBound) != std::future_status::ready || !std::holds_alternative<jsonrpc::SuccessResponse>(initialized.get()))
  {
    rig->probe.setupProblem("initialize did not succeed");
    return false;
  }
  if (!rig->script->waitForLabel("notification notifications/initialized", kSetupBound))
  {
    rig->probe.setupProblem("the peer did not receive notifications/initialized");
    return false;
  }
  return true;
}

/// Delivers server-to-client messages: written to the child's stdout on stdio; on HTTP carried by the
/// response of the held @p carrierMethod exchange, before its response.
auto deliverByCarrier(ClientRig &rig, std::string_view carrierMethod, std::vector<jsonrpc::Message> messages) -> bool
{
  if (rig.shape.wire == Wire::kStdio)
  {
    bool written = true;
    for (const jsonrpc::Message &message : messages)
    {
      written = rig.relay->write(message) && written;
    }
    return written;
  }

  return rig.script->releaseHeld(carrierMethod,
                                 [&messages, carrierMethod](const jsonrpc::RequestId &id) -> http::ServerResponse
                                 {
                                   std::vector<jsonrpc::Message> body = messages;
                                   body.push_back(responseMessage(makeSuccess(id, carrierMethod == kDiscoverMethod ? discoverResult() : jsonrpc::JsonValue::object())));
                                   return sseResponse(body);
                                 });
}

/// Answers the held request @p method (stdio: writes the response; HTTP: releases the exchange).
auto answerHeld(ClientRig &rig, std::string_view method) -> bool
{
  if (rig.shape.wire == Wire::kStdio)
  {
    bool written = false;
    for (const jsonrpc::Request &request : rig.script->takeUnanswered(method))
    {
      written = rig.relay->write(responseMessage(makeSuccess(request.id))) || written;
    }
    return written;
  }
  return rig.script->releaseHeld(method, [](const jsonrpc::RequestId &id) -> http::ServerResponse { return jsonResponse(makeSuccess(id)); });
}

/// Sends @p method on a test thread; the returned completion is ready once the call returned with a
/// ready future (it blocks on HTTP until the exchange ends).
auto sendOnThread(const std::shared_ptr<ClientRig> &rig, std::string name, std::string_view method, session::RequestOptions options = {}) -> std::shared_ptr<CallCompletion>
{
  auto completion = std::make_shared<CallCompletion>();
  // The send thread outlives the handle drop the origin may trigger mid-send: it holds the
  // client by shared ownership, so sendRequest never touches a client the drop freed.
  const std::shared_ptr<mcp::client::Client> client = rig->handles.acquireForSend();
  rig->threads.start(std::move(name),
                     [client, completion, method = std::string(method), options]() -> void
                     {
                       try
                       {
                         completion->completeWith(client->sendRequest(method, jsonrpc::JsonValue::object(), options));
                       }
                       catch (...)
                       {
                         completion->fail();
                       }
                     });
  return completion;
}

/// Waits until the peer saw (stdio) or holds (HTTP) a request of @p method.
auto peerHas(ClientRig &rig, std::string_view method, std::chrono::milliseconds limit) -> bool
{
  if (rig.shape.wire == Wire::kStdio)
  {
    return rig.script->waitForRequest(method, limit).has_value();
  }
  return rig.script->waitForHeld(method, limit) != nullptr;
}

auto heldBlurb(ClientRig &rig) -> std::string
{
  if (rig.shape.wire != Wire::kHttp)
  {
    return rig.cell.state == cm_matrix::kStateLegacyHandlerFuturePending ? " (the stdio reader thread is still waiting for the pending handler's future)" : std::string();
  }
  std::string held;
  for (const std::string_view method : {kSilentMethod, kAsyncMethod, kOriginCarrierMethod, kDiscoverMethod, kGetLabel})
  {
    if (rig.script->isHeld(method))
    {
      held += (held.empty() ? "" : ", ") + std::string(method);
    }
  }
  return held.empty() ? std::string() : " (the peer holds " + held + ")";
}

struct CellPlan
{
  std::optional<Clock::time_point> timeoutDue;
  std::optional<std::shared_future<jsonrpc::Response>> silentFuture;
  std::shared_ptr<CallCompletion> silentCall;
  std::optional<std::shared_future<jsonrpc::Response>> stateListen;
  std::shared_ptr<CallCompletion> probeStart;
  std::shared_ptr<CallCompletion> stateCarrier;
  std::shared_ptr<CallCompletion> originCarrier;
  std::shared_ptr<CallCompletion> tokenCall;
  std::shared_ptr<CallCompletion> asyncCall;
  std::optional<std::shared_future<jsonrpc::Response>> originListen;
  bool originReady = false;
};

/// Sets up the pending state; false (with a setup problem) when it could not be reached.
auto setUpState(const std::shared_ptr<ClientRig> &rig, CellPlan &plan) -> bool
{
  ClientRig &cell = *rig;
  const std::string &state = cell.cell.state;

  if (state == cm_matrix::kStateRequestInFlight || state == cm_matrix::kStateRequestInFlightWithTimeout)
  {
    session::RequestOptions options;
    if (state == cm_matrix::kStateRequestInFlightWithTimeout)
    {
      options.timeout = cm_matrix::kArmedTimeout;
      plan.timeoutDue = Clock::now() + cm_matrix::kArmedTimeout;
    }
    if (cell.shape.wire == Wire::kStdio)
    {
      plan.silentFuture = cell.client->sendRequest(std::string(kSilentMethod), jsonrpc::JsonValue::object(), options).share();
      cell.probe.expectReadyAtStop("request to the silent peer", *plan.silentFuture);
    }
    else
    {
      plan.silentCall = sendOnThread(rig, "silent request", kSilentMethod, options);
      expectCallReady(cell, "synchronous request to the silent peer (blocks its caller on HTTP)", plan.silentCall);
    }
    // On stdio sendRequest() returned after writing the request; on HTTP the call is in the executor.
    if (cell.shape.wire == Wire::kHttp && !peerHas(cell, kSilentMethod, kSetupBound))
    {
      cell.probe.setupProblem("the request to the silent peer did not reach the peer");
      return false;
    }
    return true;
  }

  if (state == cm_matrix::kStateSubscriptionOpen)
  {
    auto dispatched = cell.client->dispatchSubscriptionListen(listenParams(), {}, subscriptionHandler(rig, false));
    plan.stateListen = dispatched.second.share();
    cell.probe.expectReadyAtStop("subscriptions/listen stream", *plan.stateListen);
    if (!cell.stateAcknowledged.waitFor(kSetupBound))
    {
      cell.probe.setupProblem("the subscription was not acknowledged");
      return false;
    }
    return true;
  }

  if (state == cm_matrix::kStateLiveSseOpen)
  {
    if (!cell.script->waitForHeld(kGetLabel, kSetupBound))
    {
      cell.probe.setupProblem("the GET listen exchange did not reach the peer");
      return false;
    }
    return true;
  }

  if (state == cm_matrix::kStateGetListenBackoff)
  {
    if (!cell.script->waitForLabel(kGetLabel, kSetupBound))
    {
      cell.probe.setupProblem("the GET listen exchange did not reach the peer");
      return false;
    }
    return true;
  }

  if (state == cm_matrix::kStateDiscoverProbePending)
  {
    return true;  // set up by runClientCell: start() runs on its own thread
  }

  if (state == cm_matrix::kStateTaskRunning)
  {
    const std::vector<jsonrpc::Message> messages = {jsonrpc::Message {makeSamplingRequest("cm-task-state", kStatePrompt)}};
    if (cell.shape.wire == Wire::kStdio)
    {
      static_cast<void>(deliverByCarrier(cell, {}, messages));
    }
    else
    {
      cell.script->setStateCarrierMessages(messages);
      plan.stateCarrier = sendOnThread(rig, "state carrier", kStateCarrierMethod);
    }
    if (!cell.stateTaskEntered.waitFor(kSetupBound))
    {
      cell.probe.setupProblem("the work function of the running task did not start");
      return false;
    }
    // The inbound dispatch that created the task must be over (its CreateTaskResult answered), so
    // only the task is pending when the origin fires.
    const bool answered =
      cell.shape.wire == Wire::kStdio ? cell.script->waitForLabel("response", kSetupBound) : plan.stateCarrier->future().wait_for(kSetupBound) == std::future_status::ready;
    if (!answered)
    {
      cell.probe.setupProblem("the request that created the running task was not answered");
      return false;
    }
    return true;
  }

  if (state == cm_matrix::kStateLegacyHandlerFuturePending)
  {
    const std::vector<jsonrpc::Message> messages = {jsonrpc::Message {makeRequest(std::string("cm-pending"), kPendingMethod)}};
    if (cell.shape.wire == Wire::kStdio)
    {
      static_cast<void>(deliverByCarrier(cell, {}, messages));
    }
    else
    {
      cell.script->setStateCarrierMessages(messages);
      plan.stateCarrier = sendOnThread(rig, "state carrier", kStateCarrierMethod);
      expectCallReady(cell, "request whose response stream carried the pending inbound request", plan.stateCarrier);
    }
    if (!cell.pendingHandlerEntered.waitFor(kSetupBound))
    {
      cell.probe.setupProblem("the handler of the pending inbound request did not run");
      return false;
    }
    return true;
  }

  return true;  // idle
}

/// The machinery the origin needs before it fires. Sets plan.originReady when it is in place.
auto setUpOrigin(const std::shared_ptr<ClientRig> &rig, CellPlan &plan) -> void
{
  ClientRig &cell = *rig;
  const std::string &origin = cell.cell.origin;
  const bool probePending = cell.cell.state == cm_matrix::kStateDiscoverProbePending;

  if (origin == cm_matrix::kOriginExternalThread || origin == cm_matrix::kOriginTokenProviderOrVerifier)
  {
    plan.originReady = true;
    return;
  }

  if (origin == cm_matrix::kOriginRequestHandler || origin == cm_matrix::kOriginNotificationHandler || origin == cm_matrix::kOriginTaskWorkFunction)
  {
    if (cell.shape.wire == Wire::kStdio || probePending)
    {
      plan.originReady = true;  // stdio writes the message; the held probe carries it on HTTP
      return;
    }
    plan.originCarrier = sendOnThread(rig, "origin carrier", kOriginCarrierMethod);
    expectCallReady(cell, "request whose response stream carried the origin's message", plan.originCarrier);
    if (!cell.script->waitForHeld(kOriginCarrierMethod, kOriginReachBound))
    {
      cell.probe.setupProblem("the carrier request cm/carrier-origin of the " + origin + " did not reach the peer within " + std::to_string(kOriginReachBound.count()) + " ms"
                              + heldBlurb(cell));
      return;
    }
    plan.originReady = true;
    return;
  }

  if (origin == cm_matrix::kOriginResponseCallback || origin == cm_matrix::kOriginTwoOriginsAtOnce)
  {
    const std::shared_ptr<CallbackCounter> counter = cell.probe.counter();
    const HandleSlot slot = origin == cm_matrix::kOriginTwoOriginsAtOnce && cell.cell.drops() ? HandleSlot::kSecondary : HandleSlot::kPrimary;
    const session::ResponseCallback callback = [counter, rig, slot](const jsonrpc::Response &) -> void
    {
      counter->hit("response callback cm/async");
      fireArmedOrigin(*rig, cm_matrix::kOriginResponseCallback, slot);
    };
    plan.asyncCall = std::make_shared<CallCompletion>();
    // The async send thread outlives the handle drop the origin may trigger: it holds the
    // client by shared ownership, so sendRequestAsync never touches a client the drop freed.
    const std::shared_ptr<mcp::client::Client> client = rig->handles.acquireForSend();
    rig->threads.start("sendRequestAsync",
                       [client, callback, completion = plan.asyncCall]() -> void
                       {
                         try
                         {
                           client->sendRequestAsync(std::string(kAsyncMethod), jsonrpc::JsonValue::object(), callback);
                           completion->complete();
                         }
                         catch (...)
                         {
                           completion->fail();
                         }
                       });
    if (!peerHas(cell, kAsyncMethod, kOriginReachBound))
    {
      cell.probe.setupProblem("the request cm/async of the response callback did not reach the peer within " + std::to_string(kOriginReachBound.count()) + " ms" + heldBlurb(cell));
      return;
    }
    plan.originReady = true;
    return;
  }

  if (origin == cm_matrix::kOriginSubscriptionCallback)
  {
    auto dispatched = cell.client->dispatchSubscriptionListen(listenParams(), {}, subscriptionHandler(rig, true));
    cell.originListenId = dispatched.first;
    plan.originListen = dispatched.second.share();
    cell.probe.expectReadyAtStop("subscriptions/listen stream whose handler stops", *plan.originListen);
    if (!cell.originAcknowledged.waitFor(kOriginReachBound))
    {
      cell.probe.setupProblem("the subscription of the subscription callback was not acknowledged within " + std::to_string(kOriginReachBound.count()) + " ms" + heldBlurb(cell));
      return;
    }
    plan.originReady = true;
  }
}

/// The state must still hold when the origin fires.
auto checkStateHolds(ClientRig &cell, const CellPlan &plan) -> void
{
  const auto readyNow = [](const std::shared_future<jsonrpc::Response> &future) -> bool { return future.wait_for(std::chrono::seconds {0}) == std::future_status::ready; };
  if (plan.silentFuture.has_value() && readyNow(*plan.silentFuture))
  {
    cell.probe.setupProblem("the request to the silent peer completed before the stop");
  }
  if (plan.silentCall && plan.silentCall->isReady())
  {
    cell.probe.setupProblem("the request to the silent peer returned before the stop");
  }
  if (plan.timeoutDue.has_value() && cell.script->labelCount("notification notifications/cancelled") > 0)
  {
    cell.probe.setupProblem("the armed timeout fired before the stop (the peer received notifications/cancelled)");
  }
  if (plan.stateListen.has_value() && readyNow(*plan.stateListen))
  {
    cell.probe.setupProblem("the subscription ended before the stop");
  }
  if (plan.probeStart && plan.probeStart->isReady())
  {
    cell.probe.setupProblem("Client::start() returned before the stop: the probe is not pending");
  }
  if (cell.cell.state == cm_matrix::kStateLiveSseOpen && !cell.script->isHeld(kGetLabel))
  {
    cell.probe.setupProblem("the GET listen exchange is not open");
  }
  if (cell.cell.state == cm_matrix::kStateGetListenBackoff && (cell.script->labelCount(kGetLabel) != 1 || cell.script->isHeld(kGetLabel)))
  {
    cell.probe.setupProblem("the listen loop is not in its reconnect backoff (GETs seen: " + std::to_string(cell.script->labelCount(kGetLabel)) + ")");
  }
  if (cell.cell.state == cm_matrix::kStateTaskRunning && cell.stopRequested.isSet())
  {
    cell.probe.setupProblem("the work function of the running task returned before the stop");
  }
}

/// Fires the in-callback origin (the external one runs separately).
auto triggerOrigin(const std::shared_ptr<ClientRig> &rig, CellPlan &plan) -> void
{
  ClientRig &cell = *rig;
  const std::string &origin = cell.cell.origin;
  const bool probePending = cell.cell.state == cm_matrix::kStateDiscoverProbePending;
  const std::string_view carrier = probePending ? kDiscoverMethod : kOriginCarrierMethod;

  if (origin == cm_matrix::kOriginRequestHandler)
  {
    static_cast<void>(deliverByCarrier(cell, carrier, {jsonrpc::Message {makeRequest(std::string("cm-stop"), kStopMethod)}}));
  }
  else if (origin == cm_matrix::kOriginNotificationHandler)
  {
    static_cast<void>(deliverByCarrier(cell, carrier, {jsonrpc::Message {makeNotification(kStopMethod)}}));
  }
  else if (origin == cm_matrix::kOriginTaskWorkFunction)
  {
    static_cast<void>(deliverByCarrier(cell, carrier, {jsonrpc::Message {makeSamplingRequest("cm-task-origin", kOriginPrompt)}}));
  }
  else if (origin == cm_matrix::kOriginResponseCallback || origin == cm_matrix::kOriginTwoOriginsAtOnce)
  {
    static_cast<void>(answerHeld(cell, kAsyncMethod));
  }
  else if (origin == cm_matrix::kOriginSubscriptionCallback && cell.originListenId.has_value())
  {
    const jsonrpc::Notification notification = makeStreamNotification(*cell.originListenId, kStreamMethod);
    if (cell.shape.wire == Wire::kStdio)
    {
      static_cast<void>(cell.relay->write(jsonrpc::Message {notification}));
    }
    else if (const std::shared_ptr<http::SseStreamChannel> channel = cell.script->listenChannel(*cell.originListenId))
    {
      static_cast<void>(channel->write(sseEvent(jsonrpc::Message {notification})));
    }
  }
  else if (origin == cm_matrix::kOriginTokenProviderOrVerifier)
  {
    cell.tokenProvider->arm();
    if (probePending)
    {
      return;  // armed before start(): the probe's own exchange asks for the token
    }
    plan.tokenCall = sendOnThread(rig, "token request", kTokenMethod);
    expectCallReady(cell, "request whose token provider stops", plan.tokenCall);
  }
}

/// Stops the client from a test thread (not judged): after a stop that threw or an origin that never fired.
auto cleanupStop(ClientRig &cell) -> void
{
  mcp::client::Client *const client = cell.client;
  const bool returned = cm_support::completesWithin(cm_matrix::kHangLimit,
                                                    [client]() -> void
                                                    {
                                                      try
                                                      {
                                                        client->stop();
                                                      }
                                                      catch (...)  // NOLINT(bugprone-empty-catch) - a cleanup stop is not judged
                                                      {
                                                      }
                                                    });
  if (!returned)
  {
    cm_matrix::abandonHang(cell.cell, "the cleanup stop on a test thread did not return");
  }
}

auto runClientCell(const Cell &cell) -> CellOutcome
{
  if (const std::optional<std::string> reason = clientApplicability(cell); reason.has_value())
  {
    return cm_matrix::notImplemented(cell, "not applicable: " + *reason);
  }

  const bool twoOrigins = cell.origin == cm_matrix::kOriginTwoOriginsAtOnce;
  // Two origins that drop each release one of two owners; only the last release destroys the client, so only it is judged.
  const CellProbe probe(cell, twoOrigins ? 2U : 1U, twoOrigins && cell.drops() ? cm_matrix::StopJudgement::kLastReturn : cm_matrix::StopJudgement::kEachReturn);
  // A pure drop does not settle the client under safe ownership, so effect (a) and (c) are not
  // judged for drop cells; the cell is judged on safety instead (CellProbe::markPureDrop).
  if (cell.drops())
  {
    probe.markPureDrop();
  }

  const auto rig = std::make_shared<ClientRig>(cell, probe);
  CellPlan plan;
  const bool probePending = cell.state == cm_matrix::kStateDiscoverProbePending;
  const bool tokenDuringProbe = probePending && cell.origin == cm_matrix::kOriginTokenProviderOrVerifier;
  std::optional<Clock::time_point> probeDue;

  bool ready = false;
  try
  {
    ready = buildClient(rig);
    if (ready && probePending)
    {
      rig->script->holdProbe();
      if (tokenDuringProbe)
      {
        triggerOrigin(rig, plan);  // arms the provider: the probe's own exchange asks it for a token
      }
      probeDue = Clock::now() + kDiscoverProbeTimeout;
      plan.probeStart = std::make_shared<CallCompletion>();
      // The start thread outlives the handle drop the origin may trigger mid-probe: it holds
      // the client by shared ownership, so start() never touches a client the drop freed.
      const std::shared_ptr<mcp::client::Client> client = rig->handles.acquireForSend();
      rig->threads.start("Client::start (probe pending)",
                         [client, completion = plan.probeStart]() -> void
                         {
                           try
                           {
                             client->start();
                             completion->complete();
                           }
                           catch (...)
                           {
                             completion->fail();
                           }
                         });
      expectCallReady(*rig, "Client::start() whose server/discover probe the peer holds", plan.probeStart);
      if (rig->relay && !rig->relay->waitConnected(kSetupBound))
      {
        probe.setupProblem("the stdio relay child did not connect");
        ready = false;
      }
      else if (!tokenDuringProbe && !peerHas(*rig, kDiscoverMethod, kSetupBound))
      {
        probe.setupProblem("the server/discover probe did not reach the peer");
        ready = false;
      }
    }
    else if (ready)
    {
      ready = startClient(rig);
    }

    if (ready)
    {
      ready = setUpState(rig, plan);
    }
    if (ready)
    {
      setUpOrigin(rig, plan);
      ready = plan.originReady;
    }

    if (twoOrigins)
    {
      rig->rendezvous = std::make_shared<cm_matrix::Rendezvous>(2U);
      if (cell.drops())
      {
        rig->handles.addSecondOwner();
      }
    }

    if (ready && !tokenDuringProbe)
    {
      checkStateHolds(*rig, plan);
    }
  }
  catch (const std::exception &error)
  {
    probe.setupProblem(std::string("setting up the cell threw: ") + error.what());
    ready = false;
  }

  // The stop origin.
  if (!ready)
  {
    rig->stopFailed.store(true);
  }
  else if (cell.origin == cm_matrix::kOriginExternalThread)
  {
    rig->tracker.entered();
    const bool returned = cm_support::completesWithin(cm_matrix::kHangLimit, [rig]() -> void { fireStop(*rig, cm_matrix::kOriginExternalThread, HandleSlot::kPrimary); });
    if (!returned)
    {
      cm_matrix::abandonHang(cell, "the stop on the external thread did not return");
    }
  }
  else if (cell.origin == cm_matrix::kOriginTokenProviderOrVerifier && probePending)
  {
    if (!rig->tracker.waitEntered(1U, kOriginReachBound))
    {
      probe.setupProblem("the token provider was not asked for the probe's token within " + std::to_string(kOriginReachBound.count()) + " ms");
      rig->stopFailed.store(true);
    }
    else if (!rig->tracker.waitFinished(1U, cm_matrix::kHangLimit))
    {
      cm_matrix::abandonHang(cell, "the stop in the token provider did not return");
    }
  }
  else
  {
    if (cell.origin != cm_matrix::kOriginTokenProviderOrVerifier)
    {
      rig->callbackOriginArmed.store(true);
    }
    std::thread external;
    if (twoOrigins)
    {
      external = std::thread(
        [rig]() -> void
        {
          rig->tracker.entered();
          fireStop(*rig, cm_matrix::kOriginExternalThread, HandleSlot::kPrimary);
        });
    }
    try
    {
      triggerOrigin(rig, plan);
    }
    catch (const std::exception &error)
    {
      probe.setupProblem(std::string("triggering the origin threw: ") + error.what());
    }

    const std::size_t origins = twoOrigins ? 2U : 1U;
    if (!rig->tracker.waitEntered(origins, kOriginReachBound))
    {
      // The callback never ran: disarm it so it cannot fire during the cleanup.
      rig->callbackOriginArmed.store(false);
      probe.setupProblem("the " + cell.origin + " did not run within " + std::to_string(kOriginReachBound.count()) + " ms after it was triggered" + heldBlurb(*rig));
      rig->stopFailed.store(true);
      if (rig->tokenProvider)
      {
        rig->tokenProvider->disarm();
      }
    }
    if (!rig->tracker.waitFinished(rig->tracker.enteredCount(), cm_matrix::kHangLimit))
    {
      cm_matrix::abandonHang(cell, "the stop did not return on every origin");
    }
    if (external.joinable())
    {
      external.join();
    }
  }

  // Effect (a) for the blocked calls: judged now, before anything pending is released. A pure
  // drop does not settle the client (the in-flight call stays pending until settle/stop/peer),
  // so the blocked calls are not judged for drop cells.
  if (!cell.drops())
  {
    const Clock::time_point eventualDeadline = Clock::now() + cm_matrix::kEventualReadyBound;
    for (const std::shared_ptr<EventualCheck> &check : rig->eventualChecks)
    {
      check->judge(eventualDeadline);
    }
  }

  // Release what was pending (before a cleanup stop: a stdio reader parked on it would keep that stop waiting).
  if (!rig->pendingHandlerReleased.exchange(true))
  {
    rig->pendingHandlerPromise.set_value(makeSuccess(std::string("cm-pending")));
  }

  // A client still running (a stop threw, an origin never fired) is stopped from a test thread.
  if (rig->client != nullptr && isStop(cell) && rig->stopFailed.load())
  {
    cleanupStop(*rig);
  }
  else if (cell.drops() && rig->stopFailed.load() && !rig->handles.empty())
  {
    const bool released = cm_support::completesWithin(cm_matrix::kHangLimit, [rig]() -> void { rig->handles.releaseAll(); });
    if (!released)
    {
      cm_matrix::abandonHang(cell, "releasing the client after an origin that never fired did not return");
    }
  }

  // Let it quiesce: past every armed timer (the request timeout, the probe's timeout).
  Clock::time_point quietUntil = Clock::now();
  if (plan.timeoutDue.has_value())
  {
    quietUntil = std::max(quietUntil, *plan.timeoutDue + cm_matrix::kQuiesceWindow);
  }
  if (probeDue.has_value())
  {
    quietUntil = std::max(quietUntil, *probeDue + cm_matrix::kQuiesceWindow);
  }
  probe.quiesceUntil(quietUntil);

  // The silent peer answers late: nothing may start.
  if (rig->shape.wire == Wire::kHttp)
  {
    rig->script->releaseAllHeld();
    rig->script->finishListens();
  }
  else if (rig->relay)
  {
    for (const jsonrpc::Request &request : rig->script->takeUnanswered({}))
    {
      static_cast<void>(rig->relay->write(responseMessage(makeSuccess(request.id, request.method == kDiscoverMethod ? discoverResult() : jsonrpc::JsonValue::object()))));
    }
  }

  if (const std::optional<std::string> stuck = rig->threads.joinAll(cm_matrix::kHangLimit); stuck.has_value())
  {
    cm_matrix::abandonHang(cell, "the test thread \"" + *stuck + "\" did not return after the stop");
  }

  // Release everything.
  if (isStop(cell))
  {
    const bool destroyed = cm_support::completesWithin(cm_matrix::kHangLimit, [rig]() -> void { rig->handles.releaseAll(); });
    if (!destroyed)
    {
      cm_matrix::abandonHang(cell, "destroying the client after the stop did not return");
    }
  }
  // What the client holds goes once the last call that was made for it has returned.
  if (!rig->destroyed->waitFor(cm_matrix::kHangLimit))
  {
    probe.setupProblem("the client was not destroyed after every handle was released");
  }
  if (rig->relay)
  {
    if (!rig->relay->waitFinished(cm_matrix::kHangLimit))
    {
      cm_matrix::abandonHang(cell, "the stdio relay child did not close its connection after the client was destroyed");
    }
    rig->relay->join();
  }
  probe.released();

  return probe.finish();
}

[[maybe_unused]] const bool kClientStdioRegistered = cm_matrix::registerObject(std::string(cm_matrix::kObjectClientStdio), &clientApplicability, &runClientCell);
[[maybe_unused]] const bool kClientHttpStatelessRegistered = cm_matrix::registerObject(std::string(cm_matrix::kObjectClientHttpStateless), &clientApplicability, &runClientCell);
[[maybe_unused]] const bool kClientHttpLegacyRegistered = cm_matrix::registerObject(std::string(cm_matrix::kObjectClientHttpLegacy), &clientApplicability, &runClientCell);

// ------------------------------------------------------------------ the stdio relay (child side)

/// Body of the relay child: stdin lines go to the first connection, the second connection's lines to
/// stdout. Ends the process when stdin or the connection closes (std::_Exit: no reporter output).
[[noreturn]] auto runStdioRelayChild() -> void
{
  const char *const port = std::getenv(kRelayPortVariable);  // NOLINT(concurrency-mt-unsafe): read before any thread starts
  if (port == nullptr)
  {
    std::cerr << "cm matrix stdio relay: " << kRelayPortVariable << " is not set\n";
    std::_Exit(2);
  }

  boost::asio::io_context io;
  const tcp::endpoint endpoint(boost::asio::ip::address_v4::loopback(), static_cast<std::uint16_t>(std::strtoul(port, nullptr, 10)));
  tcp::socket toPeer(io);
  tcp::socket fromPeer(io);
  boost::system::error_code error;
  toPeer.connect(endpoint, error);
  if (!error)
  {
    fromPeer.connect(endpoint, error);
  }
  if (error)
  {
    std::cerr << "cm matrix stdio relay: cannot connect: " << error.message() << '\n';
    std::_Exit(2);
  }

  std::thread stdinPump(
    [&toPeer]() -> void
    {
      std::string line;
      while (std::getline(std::cin, line))
      {
        line.push_back('\n');
        boost::system::error_code writeError;
        boost::asio::write(toPeer, boost::asio::buffer(line), writeError);
        if (writeError)
        {
          break;
        }
      }
      std::_Exit(0);
    });

  boost::asio::streambuf buffer;
  while (true)
  {
    const std::size_t length = boost::asio::read_until(fromPeer, buffer, '\n', error);
    if (error)
    {
      std::_Exit(0);
    }
    const auto begin = boost::asio::buffers_begin(buffer.data());
    const std::string line(begin, begin + static_cast<std::ptrdiff_t>(length));
    buffer.consume(length);
    std::cout << line;
    std::cout.flush();
  }
}

}  // namespace

TEST_CASE("teardown matrix: stdio peer relay of the client cells", "[.][cm-matrix-stdio-relay]")
{
  runStdioRelayChild();
}
