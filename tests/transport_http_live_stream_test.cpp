#include <array>
#include <atomic>
#include <cctype>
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
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <boost/asio/buffer.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/write.hpp>
#include <boost/system/error_code.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <mcp/http/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/transport/all.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)

namespace
{

namespace mcp_http = mcp::transport::http;

constexpr std::string_view kListenStreamId = "listen-stream-1";
constexpr std::string_view kAcknowledgedMethod = "notifications/subscriptions/acknowledged";
/// A server notification without required params (schema-valid as is).
constexpr std::string_view kPushedNotificationMethod = "notifications/tools/list_changed";
constexpr std::string_view kTerminationError = "SSE stream terminated before delivering the JSON-RPC response.";
constexpr std::chrono::seconds kWaitLimit {10};

/// Messages delivered through the live message handler, with bounded waits.
class MessageLog
{
public:
  auto record(const mcp::jsonrpc::Message &message) -> void
  {
    const std::scoped_lock lock(mutex_);
    messages_.push_back(message);
    changed_.notify_all();
  }

  [[nodiscard]] auto waitForCount(std::size_t count) -> bool
  {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, kWaitLimit, [this, count]() -> bool { return messages_.size() >= count; });
  }

  [[nodiscard]] auto snapshot() const -> std::vector<mcp::jsonrpc::Message>
  {
    const std::scoped_lock lock(mutex_);
    return messages_;
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<mcp::jsonrpc::Message> messages_;
};

/// One-shot event with a bounded wait.
class Signal
{
public:
  auto set() -> void
  {
    const std::scoped_lock lock(mutex_);
    set_ = true;
    changed_.notify_all();
  }

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit = kWaitLimit) -> bool
  {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, limit, [this]() -> bool { return set_; });
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool set_ = false;
};

/// Runs an action when the scope ends. Declared after a send() future, it
/// unblocks that send() before the future's destructor waits for it, so a
/// failing check can never hang the test.
class ScopeExit
{
public:
  explicit ScopeExit(std::function<void()> action)
    : action_(std::move(action))
  {
  }

  ~ScopeExit() { action_(); }

  ScopeExit(const ScopeExit &) = delete;
  ScopeExit(ScopeExit &&) = delete;
  auto operator=(const ScopeExit &) -> ScopeExit & = delete;
  auto operator=(ScopeExit &&) -> ScopeExit & = delete;

private:
  std::function<void()> action_;
};

/// Forwards to the server's live tail and reports when the HTTP session
/// closes it (stream ended, client gone, or runtime stopped).
class CloseObservingSource final : public mcp_http::SseStreamSource
{
public:
  CloseObservingSource(std::shared_ptr<mcp_http::SseStreamSource> inner, std::shared_ptr<Signal> closed)
    : inner_(std::move(inner))
    , closed_(std::move(closed))
  {
  }

  auto read(std::chrono::milliseconds maxWait) -> std::optional<std::string> override { return inner_->read(maxWait); }

  auto setAvailabilityCallback(std::function<void()> callback) -> void override { inner_->setAvailabilityCallback(std::move(callback)); }

  auto close() -> void override
  {
    inner_->close();
    closed_->set();
  }

  [[nodiscard]] auto isClosed() const -> bool override { return inner_->isClosed(); }

private:
  std::shared_ptr<mcp_http::SseStreamSource> inner_;
  std::shared_ptr<Signal> closed_;
};

auto makeModernRequest(std::int64_t id, std::string method) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::move(method);

  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();

  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["_meta"] = std::move(meta);
  if (request.method == "subscriptions/listen")
  {
    params["notifications"] = mcp::jsonrpc::JsonValue::object();
  }

  request.params = std::move(params);
  return mcp::jsonrpc::Message {request};
}

auto makeLegacyRequest(std::int64_t id, std::string method) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::move(method);
  return mcp::jsonrpc::Message {request};
}

auto makeNotification(std::string_view method) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Notification notification;
  notification.method = std::string(method);
  return mcp::jsonrpc::Message {notification};
}

auto makeSuccess(std::int64_t id) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::SuccessResponse response;
  response.id = id;
  response.result = mcp::jsonrpc::JsonValue::object();
  return mcp::jsonrpc::Message {response};
}

auto isNotification(const mcp::jsonrpc::Message &message, std::string_view method) -> bool
{
  return std::holds_alternative<mcp::jsonrpc::Notification>(message) && std::get<mcp::jsonrpc::Notification>(message).method == method;
}

auto isSuccessFor(const std::optional<mcp::jsonrpc::Response> &response, std::int64_t id) -> bool
{
  return response.has_value() && std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*response)
    && std::get<mcp::jsonrpc::SuccessResponse>(*response).id == mcp::jsonrpc::RequestId {id};
}

/// `subscriptions/listen` opens the addressable stream kListenStreamId with
/// an acknowledgment and no response (the stream stays open); any other
/// request is answered on an SSE stream the handler asks to keep open after
/// its response.
auto installRequestHandler(mcp_http::StreamableHttpServer &server) -> void
{
  server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.useSse = true;
      result.terminateSseAfterResponse = false;
      if (request.method == "subscriptions/listen")
      {
        result.streamId = std::string(kListenStreamId);
        result.preResponseMessages.push_back(makeNotification(kAcknowledgedMethod));
        return result;
      }

      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      result.response = mcp::jsonrpc::Response {response};
      return result;
    });
}

auto makeClientOptions(std::string endpointUrl, const std::shared_ptr<MessageLog> &log) -> mcp_http::StreamableHttpClientOptions
{
  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = std::move(endpointUrl);
  options.enableLegacyHttpSseFallback = false;
  options.headerState->setProtocolVersion(mcp::sdk::kProtocolVersion20260728);
  options.liveMessageHandler = [log](const mcp::jsonrpc::Message &message) -> void { log->record(message); };
  return options;
}

/// A raw POST as the client transport builds it; modern requests carry the
/// 2026-07-28 version and routing headers.
auto makeRawPost(const mcp::jsonrpc::Message &message, std::string_view mcpMethod, bool modern) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kPost;
  request.path = "/mcp";
  request.body = mcp::jsonrpc::serializeMessage(message);
  mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
  mcp_http::setHeader(request.headers, mcp_http::kHeaderAccept, "application/json, text/event-stream");
  if (modern)
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(mcp::sdk::kProtocolVersion20260728));
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpMethod, std::string(mcpMethod));
  }

  return request;
}

auto makeRuntimeOptions() -> mcp_http::HttpServerOptions
{
  mcp_http::HttpServerOptions options;
  options.endpoint.bindAddress = "127.0.0.1";
  options.endpoint.port = 0;
  options.workerThreadCount = 2;
  return options;
}

/// StreamableHttpServer behind a real HttpServerRuntime on 127.0.0.1, and an
/// HttpClientRuntime for it.
class NetworkFixture
{
public:
  NetworkFixture()
    : runtime(makeRuntimeOptions())
  {
    installRequestHandler(server);
    runtime.setRequestHandler(
      [this](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
      {
        mcp_http::ServerResponse response = server.handleRequest(request);
        if (response.sse.has_value() && response.sse->live)
        {
          response.sse->live = std::make_shared<CloseObservingSource>(response.sse->live, liveClosedByServer);
        }

        return response;
      });
    runtime.start();
    endpointUrl = "http://127.0.0.1:" + std::to_string(runtime.localPort()) + "/mcp";

    mcp_http::HttpClientOptions clientOptions;
    clientOptions.endpointUrl = endpointUrl;
    httpClient = std::make_shared<mcp_http::HttpClientRuntime>(std::move(clientOptions));
  }

  ~NetworkFixture() { runtime.stop(); }

  NetworkFixture(const NetworkFixture &) = delete;
  NetworkFixture(NetworkFixture &&) = delete;
  auto operator=(const NetworkFixture &) -> NetworkFixture & = delete;
  auto operator=(NetworkFixture &&) -> NetworkFixture & = delete;

  [[nodiscard]] auto executor() const -> mcp_http::StreamableHttpClient::RequestExecutor
  {
    return [client = httpClient](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return client->execute(request); };
  }

  mcp_http::StreamableHttpServer server;
  mcp_http::HttpServerRuntime runtime;
  std::string endpointUrl;
  std::shared_ptr<mcp_http::HttpClientRuntime> httpClient;
  /// Set once the HTTP session closed the live tail of a listen stream.
  std::shared_ptr<Signal> liveClosedByServer = std::make_shared<Signal>();
};

auto startListen(mcp_http::StreamableHttpClient &client, std::int64_t id) -> std::future<mcp_http::StreamableHttpSendResult>
{
  return std::async(std::launch::async, [&client, id]() -> mcp_http::StreamableHttpSendResult { return client.send(makeModernRequest(id, "subscriptions/listen")); });
}

auto isPending(std::future<mcp_http::StreamableHttpSendResult> &future) -> bool
{
  return future.wait_for(std::chrono::seconds {0}) == std::future_status::timeout;
}

/// The acknowledgment arrives live, a notification pushed later arrives live
/// while send() still waits, and the final response makes send() return it.
auto exerciseListenRoundTrip(mcp_http::StreamableHttpServer &server, mcp_http::StreamableHttpClient &client, const std::shared_ptr<MessageLog> &log) -> void
{
  std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, 1);
  const ScopeExit unblock([&client]() -> void { client.closeLiveStreams(); });

  REQUIRE(log->waitForCount(1));
  REQUIRE(isNotification(log->snapshot().at(0), kAcknowledgedMethod));
  REQUIRE(isPending(sent));

  REQUIRE(server.enqueueServerMessageToStream(std::string(kListenStreamId), makeNotification(kPushedNotificationMethod)));
  REQUIRE(log->waitForCount(2));
  REQUIRE(isNotification(log->snapshot().at(1), kPushedNotificationMethod));
  REQUIRE(isPending(sent));

  REQUIRE(server.enqueueServerMessageToStream(std::string(kListenStreamId), makeSuccess(1)));
  REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
  const mcp_http::StreamableHttpSendResult result = sent.get();
  REQUIRE(isSuccessFor(result.response, 1));
  // Live-delivered messages are not repeated in the result.
  REQUIRE(result.messages.empty());
  REQUIRE(log->snapshot().size() == 2);

  // The response ended the stream.
  REQUIRE_FALSE(server.enqueueServerMessageToStream(std::string(kListenStreamId), makeNotification(kPushedNotificationMethod)));
}

}  // namespace

TEST_CASE("Live listen stream delivers acknowledgment, notification and response in process", "[transport][http][live]")
{
  mcp_http::StreamableHttpServer server;
  installRequestHandler(server);
  const auto log = std::make_shared<MessageLog>();
  mcp_http::StreamableHttpClient client(makeClientOptions("http://localhost/mcp", log),
                                        [&server](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return server.handleRequest(request); });

  exerciseListenRoundTrip(server, client, log);
}

TEST_CASE("Live listen stream delivers acknowledgment, notification and response over HTTP", "[transport][http][live]")
{
  NetworkFixture fixture;
  const auto log = std::make_shared<MessageLog>();
  mcp_http::StreamableHttpClient client(makeClientOptions(fixture.endpointUrl, log), fixture.executor());

  exerciseListenRoundTrip(fixture.server, client, log);

  // The completed stream was written to its end and closed by the session.
  REQUIRE(fixture.liveClosedByServer->waitFor());
}

TEST_CASE("Live listen stream reassembles events split across reads", "[transport][http][live]")
{
  const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
  const auto log = std::make_shared<MessageLog>();
  mcp_http::StreamableHttpClient client(makeClientOptions("http://localhost/mcp", log),
                                        [channel](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                        {
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                          mcp_http::SseStreamResponse sse;
                                          sse.live = channel;
                                          response.sse = std::move(sse);
                                          return response;
                                        });

  std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, 7);
  const ScopeExit unblock([&client]() -> void { client.closeLiveStreams(); });

  REQUIRE(channel->write("data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/tools/list_"));
  REQUIRE(channel->write("changed\"}\r\n"));
  REQUIRE(channel->write("\r\ndata: "));
  REQUIRE(log->waitForCount(1));
  REQUIRE(isNotification(log->snapshot().at(0), kPushedNotificationMethod));
  REQUIRE(isPending(sent));

  REQUIRE(channel->write("{\"jsonrpc\":\"2.0\",\"id\":7,\"result\":{}}\n\n"));
  REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
  const mcp_http::StreamableHttpSendResult result = sent.get();
  REQUIRE(isSuccessFor(result.response, 7));
  REQUIRE(result.messages.empty());
  REQUIRE(log->snapshot().size() == 1);
  // The client is done with the stream once its response arrived.
  REQUIRE(channel->isClosed());
}

TEST_CASE("terminateStream ends a blocked live send in process and over HTTP", "[transport][http][live]")
{
  SECTION("in process")
  {
    mcp_http::StreamableHttpServer server;
    installRequestHandler(server);
    const auto log = std::make_shared<MessageLog>();
    mcp_http::StreamableHttpClient client(makeClientOptions("http://localhost/mcp", log),
                                          [&server](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return server.handleRequest(request); });

    std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, 1);
    const ScopeExit unblock([&client]() -> void { client.closeLiveStreams(); });
    REQUIRE(log->waitForCount(1));

    REQUIRE(server.terminateStream(std::string(kListenStreamId)));
    REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
    REQUIRE_THROWS_WITH(sent.get(), Catch::Matchers::Equals(std::string(kTerminationError)));
    REQUIRE_FALSE(server.enqueueServerMessageToStream(std::string(kListenStreamId), makeNotification(kPushedNotificationMethod)));
    REQUIRE_FALSE(server.terminateStream(std::string(kListenStreamId)));
  }

  SECTION("over HTTP")
  {
    NetworkFixture fixture;
    const auto log = std::make_shared<MessageLog>();
    mcp_http::StreamableHttpClient client(makeClientOptions(fixture.endpointUrl, log), fixture.executor());

    std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, 1);
    const ScopeExit unblock([&client]() -> void { client.closeLiveStreams(); });
    REQUIRE(log->waitForCount(1));

    REQUIRE(fixture.server.terminateStream(std::string(kListenStreamId)));
    REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
    REQUIRE_THROWS_WITH(sent.get(), Catch::Matchers::Equals(std::string(kTerminationError)));
    REQUIRE_FALSE(fixture.server.enqueueServerMessageToStream(std::string(kListenStreamId), makeNotification(kPushedNotificationMethod)));
    REQUIRE(fixture.liveClosedByServer->waitFor());
  }
}

TEST_CASE("closeLiveStreams unblocks a live send and the server sees the stream closed", "[transport][http][live]")
{
  SECTION("in process")
  {
    mcp_http::StreamableHttpServer server;
    installRequestHandler(server);
    const auto log = std::make_shared<MessageLog>();
    mcp_http::StreamableHttpClient client(makeClientOptions("http://localhost/mcp", log),
                                          [&server](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return server.handleRequest(request); });

    std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, 1);
    const ScopeExit unblock([&client]() -> void { client.closeLiveStreams(); });
    REQUIRE(log->waitForCount(1));

    client.closeLiveStreams();
    REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
    REQUIRE_THROWS_WITH(sent.get(), Catch::Matchers::Equals(std::string(kTerminationError)));
    // The reader went away: the subscription registry would read this as a
    // client disconnect.
    REQUIRE_FALSE(server.enqueueServerMessageToStream(std::string(kListenStreamId), makeNotification(kPushedNotificationMethod)));
  }

  SECTION("over HTTP")
  {
    NetworkFixture fixture;
    const auto log = std::make_shared<MessageLog>();
    mcp_http::StreamableHttpClient client(makeClientOptions(fixture.endpointUrl, log), fixture.executor());

    std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, 1);
    const ScopeExit unblock([&client]() -> void { client.closeLiveStreams(); });
    REQUIRE(log->waitForCount(1));

    client.closeLiveStreams();
    REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
    REQUIRE_THROWS_WITH(sent.get(), Catch::Matchers::Equals(std::string(kTerminationError)));

    // The idle server session notices the closed connection without a write.
    REQUIRE(fixture.liveClosedByServer->waitFor());
    REQUIRE_FALSE(fixture.server.enqueueServerMessageToStream(std::string(kListenStreamId), makeNotification(kPushedNotificationMethod)));
  }
}

TEST_CASE("HttpServerRuntime stop ends an open live stream promptly", "[transport][http][live]")
{
  NetworkFixture fixture;
  const auto log = std::make_shared<MessageLog>();
  mcp_http::StreamableHttpClient client(makeClientOptions(fixture.endpointUrl, log), fixture.executor());

  std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, 1);
  const ScopeExit unblock([&client]() -> void { client.closeLiveStreams(); });
  REQUIRE(log->waitForCount(1));

  std::future<void> stopped = std::async(std::launch::async, [&fixture]() -> void { fixture.runtime.stop(); });
  REQUIRE(stopped.wait_for(kWaitLimit) == std::future_status::ready);
  REQUIRE_FALSE(fixture.runtime.isRunning());

  REQUIRE(fixture.liveClosedByServer->waitFor());
  REQUIRE_FALSE(fixture.server.enqueueServerMessageToStream(std::string(kListenStreamId), makeNotification(kPushedNotificationMethod)));

  REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
  REQUIRE_THROWS_WITH(sent.get(), Catch::Matchers::Equals(std::string(kTerminationError)));
}

TEST_CASE("Responses other than open listen streams are returned whole", "[transport][http][live]")
{
  SECTION("in process")
  {
    mcp_http::StreamableHttpServer server;
    installRequestHandler(server);

    // A modern request whose stream already carries its response.
    const mcp_http::ServerResponse modern = server.handleRequest(makeRawPost(makeModernRequest(2, "work"), "work", /*modern=*/true));
    REQUIRE(modern.statusCode == 200);
    REQUIRE(modern.sse.has_value());
    REQUIRE(modern.sse->live == nullptr);
    REQUIRE(modern.body.find("\"id\":2") != std::string::npos);

    // A legacy stream kept open after its response keeps its resumable,
    // non-live shape.
    const mcp_http::ServerResponse legacy = server.handleRequest(makeRawPost(makeLegacyRequest(3, "work"), "work", /*modern=*/false));
    REQUIRE(legacy.statusCode == 200);
    REQUIRE(legacy.sse.has_value());
    REQUIRE_FALSE(legacy.sse->terminateStream);
    REQUIRE(legacy.sse->live == nullptr);
    REQUIRE(legacy.body.find("\"id\":3") != std::string::npos);
  }

  SECTION("over HTTP")
  {
    NetworkFixture fixture;

    // Even when asked to stream, a Content-Length response is read whole.
    mcp_http::ServerRequest modernRequest = makeRawPost(makeModernRequest(2, "work"), "work", /*modern=*/true);
    modernRequest.streamResponse = true;
    const mcp_http::ServerResponse modern = fixture.httpClient->execute(modernRequest);
    REQUIRE(modern.statusCode == 200);
    REQUIRE_FALSE(modern.sse.has_value());
    REQUIRE(modern.body.find("\"id\":2") != std::string::npos);

    const mcp_http::ServerResponse legacy = fixture.httpClient->execute(makeRawPost(makeLegacyRequest(3, "work"), "work", /*modern=*/false));
    REQUIRE(legacy.statusCode == 200);
    REQUIRE_FALSE(legacy.sse.has_value());
    REQUIRE(legacy.body.find("\"id\":3") != std::string::npos);

    // A non-listen modern send() returns its response without live delivery.
    const auto log = std::make_shared<MessageLog>();
    mcp_http::StreamableHttpClient client(makeClientOptions(fixture.endpointUrl, log), fixture.executor());
    const mcp_http::StreamableHttpSendResult result = client.send(makeModernRequest(4, "work"));
    REQUIRE(isSuccessFor(result.response, 4));
    REQUIRE(log->snapshot().empty());
  }
}

TEST_CASE("Modern request refused with an HTTP error status returns its JSON-RPC error", "[transport][http][live]")
{
  mcp_http::StreamableHttpServer server;
  installRequestHandler(server);
  const auto log = std::make_shared<MessageLog>();
  mcp_http::StreamableHttpClient client(makeClientOptions("http://localhost/mcp", log),
                                        [&server](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return server.handleRequest(request); });

  // The body lacks the `_meta` protocol version its MCP-Protocol-Version
  // header declares: HTTP 400 with HeaderMismatch for this request id.
  const mcp_http::StreamableHttpSendResult refused = client.send(makeLegacyRequest(5, "work"));
  REQUIRE(refused.statusCode == 400);
  REQUIRE(refused.response.has_value());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(*refused.response));
  const auto &error = std::get<mcp::jsonrpc::ErrorResponse>(*refused.response);
  REQUIRE(error.id == std::optional<mcp::jsonrpc::RequestId> {mcp::jsonrpc::RequestId {std::int64_t {5}}});
  REQUIRE(error.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));

  // An error status whose body is not this request's JSON-RPC error still
  // fails the send.
  mcp_http::StreamableHttpClient mismatched(makeClientOptions("http://localhost/mcp", log),
                                            [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                            {
                                              mcp_http::ServerResponse response;
                                              response.statusCode = 400;
                                              mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                                              response.body = R"({"jsonrpc":"2.0","id":99,"error":{"code":-32600,"message":"other request"}})";
                                              return response;
                                            });
  REQUIRE_THROWS_WITH(mismatched.send(makeModernRequest(6, "work")), Catch::Matchers::ContainsSubstring("HTTP 400"));
}

// ---------------------------------------------------------------------------
// Bounded live streams (TSK-18 transport): buffer limits, stream duration,
// client flow control. Small configured limits, never large data.
// ---------------------------------------------------------------------------

namespace
{

auto openListen(mcp_http::StreamableHttpServer &server) -> std::shared_ptr<mcp_http::SseStreamSource>
{
  const mcp_http::ServerResponse response = server.handleRequest(makeRawPost(makeModernRequest(1, "subscriptions/listen"), "subscriptions/listen", /*modern=*/true));
  REQUIRE(response.statusCode == 200);
  REQUIRE(response.sse.has_value());
  REQUIRE(response.sse->live != nullptr);
  return response.sse->live;
}

/// A notification whose encoded SSE event is a little over @p payloadBytes.
auto paddedNotification(std::size_t payloadBytes) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Notification notification;
  notification.method = std::string(kPushedNotificationMethod);
  notification.params = mcp::jsonrpc::JsonValue::object();
  (*notification.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*notification.params)["_meta"]["com.example/padding"] = std::string(payloadBytes, 'x');
  return mcp::jsonrpc::Message {notification};
}

}  // namespace

TEST_CASE("A live stream whose reader falls behind is closed at the configured buffer limits", "[transport][http][live][TSK-N-182]")
{
  const std::string listenId(kListenStreamId);

  // Event limit: four unread events fit, the fifth closes the stream.
  mcp_http::StreamableHttpServerOptions eventLimited;
  eventLimited.http.limits.maxSseBufferedMessages = 4;
  mcp_http::StreamableHttpServer byEvents(eventLimited);
  installRequestHandler(byEvents);
  const std::shared_ptr<mcp_http::SseStreamSource> eventsTail = openListen(byEvents);
  for (int pushed = 0; pushed < 4; ++pushed)
  {
    REQUIRE(byEvents.enqueueServerMessageToStream(listenId, makeNotification(kPushedNotificationMethod)));
  }
  REQUIRE_FALSE(byEvents.enqueueServerMessageToStream(listenId, makeNotification(kPushedNotificationMethod)));
  REQUIRE(byEvents.streamCount() == 0);
  REQUIRE_FALSE(eventsTail->read(std::chrono::milliseconds {0}).has_value());
  REQUIRE_FALSE(byEvents.enqueueServerMessageToStream(listenId, makeNotification(kPushedNotificationMethod)));

  // Byte limit: 64 KiB holds three events of 20 KiB, not a fourth (the limit
  // stays above one maximum-size message of 32 KiB).
  mcp_http::StreamableHttpServerOptions byteLimited;
  byteLimited.http.limits.maxMessageSizeBytes = 32U * 1024U;
  byteLimited.http.limits.maxSseBufferedBytes = 64U * 1024U;
  mcp_http::StreamableHttpServer byBytes(byteLimited);
  installRequestHandler(byBytes);
  const std::shared_ptr<mcp_http::SseStreamSource> bytesTail = openListen(byBytes);
  for (int pushed = 0; pushed < 3; ++pushed)
  {
    REQUIRE(byBytes.enqueueServerMessageToStream(listenId, paddedNotification(20U * 1024U)));
  }
  REQUIRE_FALSE(byBytes.enqueueServerMessageToStream(listenId, paddedNotification(20U * 1024U)));
  REQUIRE(byBytes.streamCount() == 0);
  REQUIRE_FALSE(bytesTail->read(std::chrono::milliseconds {0}).has_value());
}

TEST_CASE("A live stream older than maxSseStreamDuration takes no more messages", "[transport][http][live][TSK-N-184]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.limits.maxSseStreamDuration = std::chrono::milliseconds {20};
  mcp_http::StreamableHttpServer server(options);
  installRequestHandler(server);
  const std::shared_ptr<mcp_http::SseStreamSource> tail = openListen(server);

  std::this_thread::sleep_for(std::chrono::milliseconds {60});
  REQUIRE_FALSE(server.enqueueServerMessageToStream(std::string(kListenStreamId), makeNotification(kPushedNotificationMethod)));
  REQUIRE(server.streamCount() == 0);
  // The reader sees the end of the stream, with nothing pushed.
  REQUIRE_FALSE(tail->read(std::chrono::milliseconds {0}).has_value());
}

TEST_CASE("The HTTP runtime ends a live response at maxSseStreamDuration", "[transport][http][live][TSK-N-185]")
{
  mcp_http::StreamableHttpServerOptions transportOptions;
  transportOptions.http.limits.maxSseStreamDuration = std::chrono::milliseconds {300};
  mcp_http::StreamableHttpServer server(transportOptions);
  installRequestHandler(server);
  mcp_http::HttpServerOptions runtimeOptions = makeRuntimeOptions();
  runtimeOptions.limits.maxSseStreamDuration = std::chrono::milliseconds {300};
  mcp_http::HttpServerRuntime runtime(runtimeOptions);
  runtime.setRequestHandler([&server](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return server.handleRequest(request); });
  runtime.start();
  const ScopeExit stopRuntime([&runtime]() -> void { runtime.stop(); });

  mcp_http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runtime.localPort()) + "/mcp";
  const mcp_http::HttpClientRuntime client(clientOptions);
  mcp_http::ServerRequest listen = makeRawPost(makeModernRequest(1, "subscriptions/listen"), "subscriptions/listen", /*modern=*/true);
  listen.streamResponse = true;
  const auto started = std::chrono::steady_clock::now();
  const mcp_http::ServerResponse response = client.execute(listen);
  REQUIRE(response.sse.has_value());
  REQUIRE(response.sse->live != nullptr);

  // Nothing is pushed: the response still ends, at the limit.
  bool ended = false;
  while (!ended && std::chrono::steady_clock::now() - started < std::chrono::seconds {3})
  {
    ended = !response.sse->live->read(std::chrono::milliseconds {50}).has_value();
  }
  REQUIRE(ended);
  REQUIRE(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds {250});
  // The server freed the stream when the runtime ended the response, before
  // anything else touched it.
  REQUIRE(server.streamCount() == 0);
  REQUIRE_FALSE(server.enqueueServerMessageToStream(std::string(kListenStreamId), makeNotification(kPushedNotificationMethod)));
}

namespace
{

constexpr std::size_t kFlowEvents = 64;
constexpr std::size_t kFlowEventPayload = 16U * 1024U;
constexpr std::size_t kClientHighWater = 64U * 1024U;

/// A runtime whose one response is a live SSE stream fed by @p channel, and
/// a client that stops reading above kClientHighWater unread bytes.
class FlowFixture
{
public:
  FlowFixture()
    : runtime(makeRuntimeOptions())
  {
    runtime.setRequestHandler(
      [channel = channel](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
      {
        mcp_http::ServerResponse response;
        response.statusCode = 200;
        mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
        mcp_http::SseStreamResponse sse;
        sse.live = channel;
        response.sse = std::move(sse);
        return response;
      });
    runtime.start();
    mcp_http::HttpClientOptions options;
    options.endpointUrl = "http://127.0.0.1:" + std::to_string(runtime.localPort()) + "/mcp";
    options.limits.maxSseBufferedBytes = kClientHighWater;
    client = std::make_unique<mcp_http::HttpClientRuntime>(std::move(options));
  }

  ~FlowFixture()
  {
    channel->finish();
    runtime.stop();
  }

  FlowFixture(const FlowFixture &) = delete;
  FlowFixture(FlowFixture &&) = delete;
  auto operator=(const FlowFixture &) -> FlowFixture & = delete;
  auto operator=(FlowFixture &&) -> FlowFixture & = delete;

  /// Opens the stream and queues kFlowEvents events (1 MiB) at once.
  auto openAndFlood() -> std::shared_ptr<mcp_http::SseStreamSource>
  {
    mcp_http::ServerRequest request = makeRawPost(makeModernRequest(1, "stream"), "stream", /*modern=*/true);
    request.streamResponse = true;
    const mcp_http::ServerResponse response = client->execute(request);
    REQUIRE(response.sse.has_value());
    REQUIRE(response.sse->live != nullptr);
    const std::string event = "data: " + std::string(kFlowEventPayload, 'x') + "\n\n";
    for (std::size_t index = 0; index < kFlowEvents; ++index)
    {
      REQUIRE(channel->write(event));
    }
    channel->finish();
    return response.sse->live;
  }

  std::shared_ptr<mcp_http::SseStreamChannel> channel = std::make_shared<mcp_http::SseStreamChannel>();
  mcp_http::HttpServerRuntime runtime;
  std::unique_ptr<mcp_http::HttpClientRuntime> client;
};

}  // namespace

TEST_CASE("A streamed response holds at most about its configured buffer while its reader is idle", "[transport][http][live][TSK-N-186]")
{
  FlowFixture fixture;
  const std::shared_ptr<mcp_http::SseStreamSource> live = fixture.openAndFlood();

  // The server writes 1 MiB at once; an idle reader keeps the client from
  // pulling more than its high-water mark (plus one read) off the socket.
  std::this_thread::sleep_for(std::chrono::milliseconds {300});
  const std::optional<std::string> held = live->read(std::chrono::milliseconds {0});
  REQUIRE(held.has_value());
  REQUIRE_FALSE(held->empty());
  REQUIRE(held->size() <= kClientHighWater + 128U * 1024U);
  live->close();
}

TEST_CASE("A paused streamed response resumes when read and delivers every event", "[transport][http][live][TSK-P-182]")
{
  FlowFixture fixture;
  const std::shared_ptr<mcp_http::SseStreamSource> live = fixture.openAndFlood();
  std::this_thread::sleep_for(std::chrono::milliseconds {100});

  std::string received;
  const auto deadline = std::chrono::steady_clock::now() + kWaitLimit;
  bool ended = false;
  while (!ended && std::chrono::steady_clock::now() < deadline)
  {
    const std::optional<std::string> bytes = live->read(std::chrono::milliseconds {50});
    ended = !bytes.has_value();
    if (bytes.has_value())
    {
      received += *bytes;
    }
  }
  REQUIRE(ended);
  const std::vector<mcp::http::sse::Event> events = mcp::http::sse::parseEvents(received);
  REQUIRE(events.size() == kFlowEvents);
  for (const mcp::http::sse::Event &event : events)
  {
    REQUIRE(event.data.size() == kFlowEventPayload);
  }
}

// ---------------------------------------------------------------------------
// Buffer limits against the message size, and the notifications a request
// buffers while it is handled. Small configured limits, never large data.
// ---------------------------------------------------------------------------

namespace
{

/// A notification whose serialized JSON is exactly @p bytes long.
auto notificationOfSize(std::size_t bytes) -> mcp::jsonrpc::Message
{
  const std::size_t overhead = mcp::jsonrpc::serializeMessage(paddedNotification(0)).size();
  REQUIRE(bytes >= overhead);
  mcp::jsonrpc::Message message = paddedNotification(bytes - overhead);
  REQUIRE(mcp::jsonrpc::serializeMessage(message).size() == bytes);
  return message;
}

/// The events a live tail holds right now (in process, every write is whole).
auto takeEvents(mcp_http::SseStreamSource &tail) -> std::vector<mcp::http::sse::Event>
{
  const std::optional<std::string> bytes = tail.read(std::chrono::milliseconds {0});
  REQUIRE(bytes.has_value());
  return mcp::http::sse::parseEvents(*bytes);
}

}  // namespace

TEST_CASE("A live stream takes a maximum-size message even when maxSseBufferedBytes is smaller", "[transport][http][live][TSK-P-183]")
{
  constexpr std::size_t kMaxMessage = 16U * 1024U;
  mcp_http::StreamableHttpServerOptions options;
  options.http.limits.maxMessageSizeBytes = kMaxMessage;
  options.http.limits.maxSseBufferedBytes = 4U * 1024U;
  mcp_http::StreamableHttpServer server(options);
  installRequestHandler(server);
  const std::shared_ptr<mcp_http::SseStreamSource> tail = openListen(server);
  const std::string listenId(kListenStreamId);

  const mcp::jsonrpc::Message largest = notificationOfSize(kMaxMessage);
  REQUIRE(server.enqueueServerMessageToStream(listenId, largest));
  const std::vector<mcp::http::sse::Event> events = takeEvents(*tail);
  REQUIRE(events.size() == 1);
  REQUIRE(events.front().data == mcp::jsonrpc::serializeMessage(largest));

  // Once read, the next one fits as well and the stream stays open.
  REQUIRE(server.enqueueServerMessageToStream(listenId, largest));
  REQUIRE(server.streamCount() == 1);
  REQUIRE(takeEvents(*tail).size() == 1);
}

TEST_CASE("maxSseBufferedMessages = 0 sets no event limit on a live stream and its byte limit still holds", "[transport][http][live][TSK-P-184]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.limits.maxSseBufferedMessages = 0;
  options.http.limits.maxMessageSizeBytes = 1024;
  options.http.limits.maxSseBufferedBytes = 4096;
  mcp_http::StreamableHttpServer server(options);
  installRequestHandler(server);
  const std::shared_ptr<mcp_http::SseStreamSource> tail = openListen(server);
  const std::string listenId(kListenStreamId);

  // Twenty small unread events (under 2 KiB) are all kept and delivered.
  for (int pushed = 0; pushed < 20; ++pushed)
  {
    REQUIRE(server.enqueueServerMessageToStream(listenId, makeNotification(kPushedNotificationMethod)));
  }
  const std::vector<mcp::http::sse::Event> events = takeEvents(*tail);
  REQUIRE(events.size() == 20);
  for (const mcp::http::sse::Event &event : events)
  {
    REQUIRE(isNotification(mcp::jsonrpc::parseMessage(event.data), kPushedNotificationMethod));
  }

  // 4096 bytes hold four unread events of 1000-byte messages, not a fifth.
  const mcp::jsonrpc::Message padded = notificationOfSize(1000);
  for (int pushed = 0; pushed < 4; ++pushed)
  {
    REQUIRE(server.enqueueServerMessageToStream(listenId, padded));
  }
  REQUIRE_FALSE(server.enqueueServerMessageToStream(listenId, padded));
  REQUIRE(server.streamCount() == 0);
}

TEST_CASE("Notifications a request emits while it is handled are capped by maxSseBufferedBytes", "[transport][http][live][TSK-N-187]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.limits.maxMessageSizeBytes = 1024;
  options.http.limits.maxSseBufferedBytes = 2048;
  mcp_http::StreamableHttpServer server(options);
  mcp_http::StreamableHttpServer *const serverPtr = &server;
  const mcp::jsonrpc::Message emitted = notificationOfSize(900);
  const auto accepted = std::make_shared<std::vector<bool>>();
  server.setRequestHandler(
    [serverPtr, emitted, accepted](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      for (int count = 0; count < 4; ++count)
      {
        accepted->push_back(serverPtr->enqueueServerMessageToStream(context.streamId.value_or(std::string()), emitted));
      }

      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      mcp_http::StreamableRequestResult result;
      result.response = mcp::jsonrpc::Response {response};
      return result;
    });

  const mcp_http::ServerResponse response = server.handleRequest(makeRawPost(makeModernRequest(2, "work"), "work", /*modern=*/true));
  // Two 900-byte notifications fit in 2048 bytes; the rest are refused.
  REQUIRE(*accepted == std::vector<bool> {true, true, false, false});
  REQUIRE(response.statusCode == 200);
  const std::vector<mcp::http::sse::Event> events = mcp::http::sse::parseEvents(response.body);
  REQUIRE(events.size() == 3);
  REQUIRE(isNotification(mcp::jsonrpc::parseMessage(events[0].data), kPushedNotificationMethod));
  REQUIRE(isNotification(mcp::jsonrpc::parseMessage(events[1].data), kPushedNotificationMethod));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(mcp::jsonrpc::parseMessage(events[2].data)));
  REQUIRE(server.streamCount() == 0);
}

// ---------------------------------------------------------------------------
// HttpClientRuntime deadlines on streamed requests and for huge timeouts.
// ---------------------------------------------------------------------------

namespace
{

namespace asio = boost::asio;

/// A loopback TCP port whose connections complete in the kernel backlog and
/// are never read or answered: a peer that accepts and then stalls.
class SilentLoopbackPort
{
public:
  SilentLoopbackPort()
    : acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0))
  {
  }

  [[nodiscard]] auto endpointUrl() const -> std::string { return "http://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port()) + "/mcp"; }

private:
  asio::io_context io_;
  asio::ip::tcp::acceptor acceptor_;
};

/// A loopback server whose one connection gets the header of a JSON
/// response (with Content-Length) and the start of its body, then nothing
/// until the server is destroyed: a reply that turns out to be plain JSON
/// and stalls. Every wait is bounded.
class StalledJsonServer
{
public:
  StalledJsonServer()
    : acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0))
    , socket_(io_)
  {
    acceptor_.async_accept(socket_,
                           [this](const boost::system::error_code &error) -> void
                           {
                             if (!error)
                             {
                               socket_.async_read_some(asio::buffer(request_), [this](const boost::system::error_code &readError, std::size_t) -> void { onRequest(readError); });
                             }
                           });
    worker_ = std::thread(
      [this]() -> void
      {
        io_.run_for(kWaitLimit);
        static_cast<void>(released_.wait_for(kWaitLimit));
      });
  }

  ~StalledJsonServer()
  {
    release_.set_value();
    worker_.join();
  }

  StalledJsonServer(const StalledJsonServer &) = delete;
  StalledJsonServer(StalledJsonServer &&) = delete;
  auto operator=(const StalledJsonServer &) -> StalledJsonServer & = delete;
  auto operator=(StalledJsonServer &&) -> StalledJsonServer & = delete;

  [[nodiscard]] auto endpointUrl() const -> std::string { return "http://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port()) + "/mcp"; }

private:
  auto onRequest(const boost::system::error_code &error) -> void
  {
    if (!error)
    {
      asio::async_write(socket_, asio::buffer(kStalledReply), [](const boost::system::error_code &, std::size_t) -> void {});
    }
  }

  static constexpr std::string_view kStalledReply = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 64\r\n\r\n{\"jsonrpc\":";

  asio::io_context io_;
  asio::ip::tcp::acceptor acceptor_;
  asio::ip::tcp::socket socket_;
  std::array<char, 4096> request_ {};
  std::promise<void> release_;
  std::future<void> released_ = release_.get_future();
  std::thread worker_;
};

/// Runs @p operation on its own thread and waits at most @p limit. Returns
/// the exception it ended with (null when it returned), or std::nullopt while
/// it is still running (the thread is then left behind, so the failure is
/// reported instead of hanging the run).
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
    worker.detach();
    return std::nullopt;
  }

  worker.join();
  return finished.get();
}

/// Sends a streamed `work` request through a client whose requestTimeout is
/// 300 ms and checks that it fails at that deadline, not before and not never.
auto requireStreamedRequestTimesOut(const std::string &endpointUrl) -> void
{
  mcp_http::HttpClientOptions options;
  options.endpointUrl = endpointUrl;
  options.requestTimeout = std::chrono::milliseconds {300};
  const auto client = std::make_shared<mcp_http::HttpClientRuntime>(std::move(options));
  mcp_http::ServerRequest request = makeRawPost(makeModernRequest(2, "work"), "work", /*modern=*/true);
  request.streamResponse = true;

  const auto started = std::chrono::steady_clock::now();
  const std::optional<std::exception_ptr> outcome = runWithin([client, request]() -> void { static_cast<void>(client->execute(request)); }, std::chrono::seconds {5});
  REQUIRE(outcome.has_value());
  REQUIRE(*outcome != nullptr);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  REQUIRE(elapsed >= std::chrono::milliseconds {250});
  REQUIRE(elapsed < std::chrono::seconds {3});
}

}  // namespace

TEST_CASE("A streamed request gives up at requestTimeout when its reply stalls before or inside a plain JSON body", "[transport][http][live][F1-N-009]")
{
  SECTION("no response header at all")
  {
    const SilentLoopbackPort silent;
    requireStreamedRequestTimesOut(silent.endpointUrl());
  }

  SECTION("a JSON response header, then part of the body and nothing more")
  {
    const StalledJsonServer stalled;
    requireStreamedRequestTimesOut(stalled.endpointUrl());
  }
}

TEST_CASE("Timeouts too large for the clock mean no deadline instead of one already passed", "[transport][http][live][F1-P-009]")
{
  NetworkFixture fixture;
  mcp_http::HttpClientOptions options;
  options.endpointUrl = fixture.endpointUrl;
  options.connectTimeout = std::chrono::milliseconds::max();
  options.requestTimeout = std::chrono::milliseconds::max();
  const mcp_http::HttpClientRuntime client(std::move(options));

  const mcp_http::ServerResponse whole = client.execute(makeRawPost(makeModernRequest(2, "work"), "work", /*modern=*/true));
  REQUIRE(whole.statusCode == 200);
  REQUIRE(whole.body.find("\"id\":2") != std::string::npos);

  mcp_http::ServerRequest streamed = makeRawPost(makeModernRequest(3, "work"), "work", /*modern=*/true);
  streamed.streamResponse = true;
  const mcp_http::ServerResponse read = client.execute(streamed);
  REQUIRE(read.statusCode == 200);
  REQUIRE(read.body.find("\"id\":3") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Blocking 3: live SSE framing split across HTTP header read and live tail.
// ---------------------------------------------------------------------------

namespace
{

auto asciiLower(std::string_view input) -> std::string
{
  std::string out(input);
  for (char &ch : out)
  {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

auto makeHttpChunk(std::string_view payload) -> std::string
{
  if (payload.empty())
  {
    return {};
  }

  std::ostringstream out;
  out << std::hex << payload.size() << "\r\n";
  std::string chunk = out.str();
  chunk.append(payload.data(), payload.size());
  chunk.append("\r\n");
  return chunk;
}

/// Raw TCP server on 127.0.0.1 that writes an HTTP/1.1 chunked
/// text/event-stream response head plus `firstHalf` in one TCP write, then
/// waits until releaseSecondHalf() is invoked (gated on an observable client
/// event, never a sleep) before sending `secondHalf` and the terminating zero
/// chunk.
class SplitSseRawTcpServer
{
public:
  SplitSseRawTcpServer(std::string firstHalf, std::string secondHalf)
    : part1_("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n" + makeHttpChunk(firstHalf))
    , part2_(makeHttpChunk(secondHalf) + "0\r\n\r\n")
    , acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0))
    , socket_(io_)
    , port_(acceptor_.local_endpoint().port())
  {
    work_.emplace(io_.get_executor());
    acceptor_.async_accept(socket_, [this](const boost::system::error_code &error) -> void { onAccept(error); });
    worker_ = std::thread(
      [this]() -> void
      {
        io_.run_for(kWaitLimit);
        boost::system::error_code ignored;
        socket_.close(ignored);
        acceptor_.close(ignored);
      });
  }

  ~SplitSseRawTcpServer()
  {
    asio::post(io_,
               [this]() -> void
               {
                 boost::system::error_code ignored;
                 acceptor_.close(ignored);
                 socket_.close(ignored);
                 work_.reset();
               });
    if (worker_.joinable())
    {
      worker_.join();
    }
  }

  SplitSseRawTcpServer(const SplitSseRawTcpServer &) = delete;
  SplitSseRawTcpServer(SplitSseRawTcpServer &&) = delete;
  auto operator=(const SplitSseRawTcpServer &) -> SplitSseRawTcpServer & = delete;
  auto operator=(SplitSseRawTcpServer &&) -> SplitSseRawTcpServer & = delete;

  [[nodiscard]] auto endpointUrl() const -> std::string { return "http://127.0.0.1:" + std::to_string(port_) + "/mcp"; }

  auto releaseSecondHalf() -> void
  {
    asio::post(io_,
               [this]() -> void
               {
                 released_ = true;
                 if (part1Written_ && !part2Started_)
                 {
                   writePart2();
                 }
               });
  }

private:
  auto onAccept(const boost::system::error_code &error) -> void
  {
    if (error)
    {
      work_.reset();
      return;
    }

    boost::system::error_code ignored;
    socket_.set_option(asio::ip::tcp::no_delay(true), ignored);
    readNextRequestChunk();
  }

  auto readNextRequestChunk() -> void
  {
    socket_.async_read_some(asio::buffer(readScratch_),
                            [this](const boost::system::error_code &error, std::size_t bytesRead) -> void
                            {
                              if (bytesRead > 0)
                              {
                                requestBuffer_.append(readScratch_.data(), bytesRead);
                              }

                              if (requestHeaderEnd_ == std::string::npos)
                              {
                                const std::size_t separator = requestBuffer_.find("\r\n\r\n");
                                if (separator != std::string::npos)
                                {
                                  requestHeaderEnd_ = separator + 4;
                                  const std::string lower = asciiLower(std::string_view(requestBuffer_.data(), separator));
                                  const std::size_t pos = lower.find("content-length:");
                                  if (pos != std::string::npos)
                                  {
                                    std::size_t start = pos + std::string_view("content-length:").size();
                                    while (start < lower.size() && (lower[start] == ' ' || lower[start] == '\t'))
                                    {
                                      ++start;
                                    }
                                    std::size_t end = start;
                                    while (end < lower.size() && std::isdigit(static_cast<unsigned char>(lower[end])) != 0)
                                    {
                                      ++end;
                                    }
                                    if (end > start)
                                    {
                                      expectedBodyLength_ = static_cast<std::size_t>(std::stoull(lower.substr(start, end - start)));
                                    }
                                  }
                                }
                              }

                              if (requestHeaderEnd_ != std::string::npos && requestBuffer_.size() >= requestHeaderEnd_ + expectedBodyLength_)
                              {
                                asio::async_write(socket_,
                                                  asio::buffer(part1_),
                                                  [this](const boost::system::error_code &writeError, std::size_t) -> void
                                                  {
                                                    if (writeError)
                                                    {
                                                      work_.reset();
                                                      return;
                                                    }
                                                    part1Written_ = true;
                                                    if (released_ && !part2Started_)
                                                    {
                                                      writePart2();
                                                    }
                                                  });
                                return;
                              }

                              if (error)
                              {
                                work_.reset();
                                return;
                              }

                              readNextRequestChunk();
                            });
  }

  auto writePart2() -> void
  {
    part2Started_ = true;
    asio::async_write(socket_,
                      asio::buffer(part2_),
                      [this](const boost::system::error_code &, std::size_t) -> void
                      {
                        boost::system::error_code ignored;
                        socket_.shutdown(asio::ip::tcp::socket::shutdown_send, ignored);
                        work_.reset();
                      });
  }

  std::string part1_;
  std::string part2_;
  asio::io_context io_;
  std::optional<asio::executor_work_guard<asio::io_context::executor_type>> work_;
  asio::ip::tcp::acceptor acceptor_;
  asio::ip::tcp::socket socket_;
  std::uint16_t port_ = 0;
  std::array<char, 4096> readScratch_ {};
  std::string requestBuffer_;
  std::size_t requestHeaderEnd_ = std::string::npos;
  std::size_t expectedBodyLength_ = 0;
  bool part1Written_ = false;
  bool released_ = false;
  bool part2Started_ = false;
  std::thread worker_;
};

auto encodeSseJsonMessage(const mcp::jsonrpc::Message &message, std::string_view eol = "\n") -> std::string
{
  return "data: " + mcp::jsonrpc::serializeMessage(message) + std::string(eol) + std::string(eol);
}

auto makeProgressNotification(std::string token, std::int64_t progress, std::optional<std::string> text = std::nullopt) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Notification notification;
  notification.method = "notifications/progress";
  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["progressToken"] = std::move(token);
  params["progress"] = progress;
  if (text.has_value())
  {
    params["message"] = *text;
  }
  notification.params = std::move(params);
  return mcp::jsonrpc::Message {std::move(notification)};
}

struct SplitSseRunResult
{
  mcp_http::StreamableHttpSendResult sendResult;
  std::vector<mcp::jsonrpc::Message> liveMessages;
  std::string observedInitialBody;
};

/// Executes a modern `subscriptions/listen` against a raw TCP server that sends
/// `firstHalf` in the same TCP write as the HTTP headers and releases
/// `secondHalf` only after `HttpClientRuntime::execute()` has returned the
/// response head (and optionally after `requiredInitialNotifications` have been
/// delivered live).
auto runSplitSseScenario(std::int64_t requestId, std::string firstHalf, std::string secondHalf, std::size_t requiredInitialNotifications = 0) -> SplitSseRunResult
{
  SplitSseRawTcpServer server(firstHalf, std::move(secondHalf));
  mcp_http::HttpClientOptions httpOptions;
  httpOptions.endpointUrl = server.endpointUrl();
  mcp_http::HttpClientRuntime httpClient(std::move(httpOptions));

  const auto log = std::make_shared<MessageLog>();
  const auto observedBody = std::make_shared<std::string>();
  const auto headReturned = std::make_shared<Signal>();

  mcp_http::StreamableHttpClient client(
    makeClientOptions(server.endpointUrl(), log),
    [&httpClient, &server, observedBody, headReturned, requiredInitialNotifications](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
    {
      mcp_http::ServerResponse response = httpClient.execute(request);
      *observedBody = response.body;
      headReturned->set();
      if (requiredInitialNotifications == 0)
      {
        server.releaseSecondHalf();
      }
      return response;
    });

  std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, requestId);
  const ScopeExit unblock(
    [&client, &server]() -> void
    {
      server.releaseSecondHalf();
      client.closeLiveStreams();
    });

  REQUIRE(headReturned->waitFor());
  if (requiredInitialNotifications > 0)
  {
    REQUIRE(log->waitForCount(requiredInitialNotifications));
    server.releaseSecondHalf();
  }

  REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
  SplitSseRunResult outcome;
  outcome.sendResult = sent.get();
  outcome.liveMessages = log->snapshot();
  outcome.observedInitialBody = *observedBody;
  return outcome;
}

}  // namespace

TEST_CASE("Live SSE event split inside data across header read and live tail arrives once", "[transport][http][live][F1-P-400]")
{
  const std::string event1 = encodeSseJsonMessage(makeNotification(kPushedNotificationMethod));
  const std::size_t splitAt = event1.find("list_changed");
  REQUIRE(splitAt != std::string::npos);

  const std::string firstHalf = event1.substr(0, splitAt);
  const std::string secondHalf = event1.substr(splitAt) + encodeSseJsonMessage(makeSuccess(101));

  const SplitSseRunResult run = runSplitSseScenario(101, firstHalf, secondHalf);
  REQUIRE(run.observedInitialBody == firstHalf);
  REQUIRE(isSuccessFor(run.sendResult.response, 101));
  REQUIRE(run.sendResult.messages.empty());
  REQUIRE(run.liveMessages.size() == 1);
  REQUIRE(isNotification(run.liveMessages.at(0), kPushedNotificationMethod));
}

TEST_CASE("Live SSE multi-line data event split between data lines across header read and live tail", "[transport][http][live][F1-P-401]")
{
  const std::string firstHalf = "data: {\ndata: \"jsonrpc\":\"2.0\",\n";
  const std::string secondHalf =
    "data: \"method\":\"notifications/progress\",\n"
    "data: \"params\":{\"progressToken\":\"multi-1\",\"progress\":42}\n"
    "data: }\n\n"
    + encodeSseJsonMessage(makeSuccess(102));

  const SplitSseRunResult run = runSplitSseScenario(102, firstHalf, secondHalf);
  REQUIRE(run.observedInitialBody == firstHalf);
  REQUIRE(isSuccessFor(run.sendResult.response, 102));
  REQUIRE(run.sendResult.messages.empty());
  REQUIRE(run.liveMessages.size() == 1);
  REQUIRE(isNotification(run.liveMessages.at(0), "notifications/progress"));
  const auto &notification = std::get<mcp::jsonrpc::Notification>(run.liveMessages.at(0));
  REQUIRE(notification.params.has_value());
  REQUIRE((*notification.params)["progressToken"].as<std::string>() == "multi-1");
  REQUIRE((*notification.params)["progress"].as<std::int64_t>() == 42);
}

TEST_CASE("Live SSE event split inside a UTF-8 sequence across header read and live tail", "[transport][http][live][F1-P-402]")
{
  const std::string utf8Text = "euro \xE2\x82\xAC rocket \xF0\x9F\x9A\x80";
  const std::string event1 = encodeSseJsonMessage(makeProgressNotification("utf8-1", 7, utf8Text));
  const std::size_t euroStart = event1.find("\xE2\x82\xAC");
  REQUIRE(euroStart != std::string::npos);

  // Split directly inside the 3-byte UTF-8 encoding of U+20AC (after 2 of 3 bytes).
  const std::size_t splitAt = euroStart + 2;
  const std::string firstHalf = event1.substr(0, splitAt);
  const std::string secondHalf = event1.substr(splitAt) + encodeSseJsonMessage(makeSuccess(103));

  const SplitSseRunResult run = runSplitSseScenario(103, firstHalf, secondHalf);
  REQUIRE(run.observedInitialBody == firstHalf);
  REQUIRE(isSuccessFor(run.sendResult.response, 103));
  REQUIRE(run.sendResult.messages.empty());
  REQUIRE(run.liveMessages.size() == 1);
  REQUIRE(isNotification(run.liveMessages.at(0), "notifications/progress"));
  const auto &notification = std::get<mcp::jsonrpc::Notification>(run.liveMessages.at(0));
  REQUIRE(notification.params.has_value());
  REQUIRE((*notification.params)["message"].as<std::string>() == utf8Text);
}

TEST_CASE("Live SSE event split between CR and LF across header read and live tail", "[transport][http][live][F1-P-403]")
{
  const std::string notifJson = mcp::jsonrpc::serializeMessage(makeNotification(kPushedNotificationMethod));
  const std::string respEvent = encodeSseJsonMessage(makeSuccess(104), "\r\n");

  SECTION("split between CR and LF at end of data line")
  {
    const std::string firstHalf = "data: " + notifJson + "\r";
    const std::string secondHalf = "\n\r\n" + respEvent;

    const SplitSseRunResult run = runSplitSseScenario(104, firstHalf, secondHalf);
    REQUIRE(run.observedInitialBody == firstHalf);
    REQUIRE(isSuccessFor(run.sendResult.response, 104));
    REQUIRE(run.sendResult.messages.empty());
    REQUIRE(run.liveMessages.size() == 1);
    REQUIRE(isNotification(run.liveMessages.at(0), kPushedNotificationMethod));
  }

  SECTION("split between CR and LF of blank terminating line")
  {
    const std::string firstHalf = "data: " + notifJson + "\r\n\r";
    const std::string secondHalf = "\n" + respEvent;

    const SplitSseRunResult run = runSplitSseScenario(104, firstHalf, secondHalf);
    REQUIRE(run.observedInitialBody == firstHalf);
    REQUIRE(isSuccessFor(run.sendResult.response, 104));
    REQUIRE(run.sendResult.messages.empty());
    REQUIRE(run.liveMessages.size() == 1);
    REQUIRE(isNotification(run.liveMessages.at(0), kPushedNotificationMethod));
  }

  SECTION("split between CR and LF between data lines of a multi-line event")
  {
    const std::string firstHalf = "data: {\"jsonrpc\":\"2.0\",\r";
    const std::string secondHalf = "\ndata: \"method\":\"notifications/tools/list_changed\"}\r\n\r\n" + respEvent;

    const SplitSseRunResult run = runSplitSseScenario(104, firstHalf, secondHalf);
    REQUIRE(run.observedInitialBody == firstHalf);
    REQUIRE(isSuccessFor(run.sendResult.response, 104));
    REQUIRE(run.sendResult.messages.empty());
    REQUIRE(run.liveMessages.size() == 1);
    REQUIRE(isNotification(run.liveMessages.at(0), kPushedNotificationMethod));
  }
}

TEST_CASE("Live SSE header read with a complete event plus half of a second delivers both in order", "[transport][http][live][F1-P-404]")
{
  const std::string event1 = encodeSseJsonMessage(makeNotification(kAcknowledgedMethod));
  const std::string event2 = encodeSseJsonMessage(makeProgressNotification("seq-2", 2));
  const std::string event3 = encodeSseJsonMessage(makeProgressNotification("seq-3", 3));
  const std::size_t splitEvent2 = event2.find("seq-2");
  REQUIRE(splitEvent2 != std::string::npos);

  const std::string firstHalf = event1 + event2.substr(0, splitEvent2 + 2);
  const std::string secondHalf = event2.substr(splitEvent2 + 2) + event3 + encodeSseJsonMessage(makeSuccess(105));

  // Gate sending secondHalf on the client observably delivering event1 first.
  const SplitSseRunResult run = runSplitSseScenario(105, firstHalf, secondHalf, /*requiredInitialNotifications=*/1);
  REQUIRE(run.observedInitialBody == firstHalf);
  REQUIRE(isSuccessFor(run.sendResult.response, 105));
  REQUIRE(run.sendResult.messages.empty());
  REQUIRE(run.liveMessages.size() == 3);
  REQUIRE(isNotification(run.liveMessages.at(0), kAcknowledgedMethod));
  REQUIRE(isNotification(run.liveMessages.at(1), "notifications/progress"));
  REQUIRE(isNotification(run.liveMessages.at(2), "notifications/progress"));
  REQUIRE((*std::get<mcp::jsonrpc::Notification>(run.liveMessages.at(1)).params)["progressToken"].as<std::string>() == "seq-2");
  REQUIRE((*std::get<mcp::jsonrpc::Notification>(run.liveMessages.at(2)).params)["progressToken"].as<std::string>() == "seq-3");
}

TEST_CASE("Live SSE stream reaching EOF with an unterminated trailing event discards it", "[transport][http][live][F1-N-405]")
{
  SECTION("unterminated complete JSON event at EOF is not dispatched")
  {
    const std::string firstHalf = "data: " + mcp::jsonrpc::serializeMessage(makeNotification(kPushedNotificationMethod)) + "\n";
    SplitSseRawTcpServer server(firstHalf, "");
    mcp_http::HttpClientOptions httpOptions;
    httpOptions.endpointUrl = server.endpointUrl();
    mcp_http::HttpClientRuntime httpClient(std::move(httpOptions));

    const auto log = std::make_shared<MessageLog>();
    const auto observedBody = std::make_shared<std::string>();
    mcp_http::StreamableHttpClient client(makeClientOptions(server.endpointUrl(), log),
                                          [&httpClient, &server, observedBody](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                          {
                                            mcp_http::ServerResponse response = httpClient.execute(request);
                                            *observedBody = response.body;
                                            server.releaseSecondHalf();
                                            return response;
                                          });

    std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, 106);
    const ScopeExit unblock(
      [&client, &server]() -> void
      {
        server.releaseSecondHalf();
        client.closeLiveStreams();
      });

    REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
    REQUIRE_THROWS_WITH(sent.get(), Catch::Matchers::Equals(std::string(kTerminationError)));
    REQUIRE(*observedBody == firstHalf);
    REQUIRE(log->snapshot().empty());
  }

  SECTION("complete event plus truncated half-JSON event at EOF discards only the incomplete tail")
  {
    const std::string event1 = encodeSseJsonMessage(makeNotification(kAcknowledgedMethod));
    const std::string firstHalf = event1 + "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/trun";
    SplitSseRawTcpServer server(firstHalf, "");
    mcp_http::HttpClientOptions httpOptions;
    httpOptions.endpointUrl = server.endpointUrl();
    mcp_http::HttpClientRuntime httpClient(std::move(httpOptions));

    const auto log = std::make_shared<MessageLog>();
    const auto observedBody = std::make_shared<std::string>();
    const auto headReturned = std::make_shared<Signal>();
    mcp_http::StreamableHttpClient client(makeClientOptions(server.endpointUrl(), log),
                                          [&httpClient, observedBody, headReturned](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                          {
                                            mcp_http::ServerResponse response = httpClient.execute(request);
                                            *observedBody = response.body;
                                            headReturned->set();
                                            return response;
                                          });

    std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, 107);
    const ScopeExit unblock(
      [&client, &server]() -> void
      {
        server.releaseSecondHalf();
        client.closeLiveStreams();
      });

    REQUIRE(headReturned->waitFor());
    REQUIRE(log->waitForCount(1));
    server.releaseSecondHalf();

    REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
    REQUIRE_THROWS_WITH(sent.get(), Catch::Matchers::Equals(std::string(kTerminationError)));
    REQUIRE(*observedBody == firstHalf);
    REQUIRE(log->snapshot().size() == 1);
    REQUIRE(isNotification(log->snapshot().at(0), kAcknowledgedMethod));
  }
}

// ---------------------------------------------------------------------------
// Blocking 2.3: closeRequestStream() before live stream registration/attach.
// ---------------------------------------------------------------------------

TEST_CASE("closeRequestStream before send registers remembers the id and opens no stream", "[transport][http][live][F1-N-406]")
{
  SECTION("over HTTP against a live server")
  {
    NetworkFixture fixture;
    const auto log = std::make_shared<MessageLog>();
    const auto executorCalls = std::make_shared<std::atomic<std::size_t>>(0);
    const auto baseExecutor = fixture.executor();
    mcp_http::StreamableHttpClient client(makeClientOptions(fixture.endpointUrl, log),
                                          [baseExecutor, executorCalls](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                          {
                                            executorCalls->fetch_add(1);
                                            return baseExecutor(request);
                                          });

    // Cancel before the worker has entered send() or registered a LiveStreamEntry.
    REQUIRE(client.closeRequestStream(mcp::jsonrpc::RequestId {std::int64_t {41}}));

    std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, 41);
    const ScopeExit unblock([&client]() -> void { client.closeLiveStreams(); });

    REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
    REQUIRE_THROWS_WITH(sent.get(), Catch::Matchers::Equals(std::string(kTerminationError)));
    REQUIRE(executorCalls->load() == 0);
    REQUIRE(fixture.server.streamCount() == 0);
    REQUIRE(log->snapshot().empty());

    // The remembered id was cleared when the cancelled request ended: a fresh
    // request with the same id opens and closes normally.
    std::future<mcp_http::StreamableHttpSendResult> fresh = startListen(client, 41);
    REQUIRE(log->waitForCount(1));
    REQUIRE(executorCalls->load() == 1);
    REQUIRE(fixture.server.streamCount() == 1);
    REQUIRE(client.closeRequestStream(mcp::jsonrpc::RequestId {std::int64_t {41}}));
    REQUIRE(fresh.wait_for(kWaitLimit) == std::future_status::ready);
    REQUIRE_THROWS_WITH(fresh.get(), Catch::Matchers::Equals(std::string(kTerminationError)));
    REQUIRE(fixture.liveClosedByServer->waitFor());
    REQUIRE(fixture.server.streamCount() == 0);
  }

  SECTION("pre-cancelled worker does not block on a stalled peer")
  {
    const SilentLoopbackPort silent;
    mcp_http::HttpClientOptions httpOptions;
    httpOptions.endpointUrl = silent.endpointUrl();
    httpOptions.requestTimeout = std::chrono::seconds {30};
    mcp_http::HttpClientRuntime httpClient(std::move(httpOptions));

    const auto log = std::make_shared<MessageLog>();
    mcp_http::StreamableHttpClient client(makeClientOptions(silent.endpointUrl(), log),
                                          [&httpClient](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return httpClient.execute(request); });

    REQUIRE(client.closeRequestStream(mcp::jsonrpc::RequestId {std::int64_t {42}}));

    std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, 42);
    const ScopeExit unblock([&client]() -> void { client.closeLiveStreams(); });
    REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
    REQUIRE_THROWS_WITH(sent.get(), Catch::Matchers::Equals(std::string(kTerminationError)));
    REQUIRE(log->snapshot().empty());
  }
}

TEST_CASE("closeRequestStream before live stream attaches closes the server stream and leaves no live entry", "[transport][http][live][F1-P-407]")
{
  SECTION("over HTTP with live server stream")
  {
    NetworkFixture fixture;
    const auto log = std::make_shared<MessageLog>();
    const auto responseReady = std::make_shared<Signal>();
    const auto releaseToAttach = std::make_shared<Signal>();
    const auto weakSource = std::make_shared<std::weak_ptr<mcp_http::SseStreamSource>>();
    const auto baseExecutor = fixture.executor();

    mcp_http::StreamableHttpClient client(makeClientOptions(fixture.endpointUrl, log),
                                          [baseExecutor, responseReady, releaseToAttach, weakSource](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                          {
                                            mcp_http::ServerResponse response = baseExecutor(request);
                                            if (response.sse.has_value())
                                            {
                                              *weakSource = response.sse->live;
                                            }
                                            responseReady->set();
                                            static_cast<void>(releaseToAttach->waitFor());
                                            return response;
                                          });

    std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, 51);
    const ScopeExit unblock(
      [&client, releaseToAttach]() -> void
      {
        releaseToAttach->set();
        client.closeLiveStreams();
      });

    // The server opened the live stream, while send() has not yet called attach().
    REQUIRE(responseReady->waitFor());
    REQUIRE(fixture.server.streamCount() == 1);
    REQUIRE_FALSE(weakSource->expired());

    // Cancel before attach(), then let the worker attach the live stream.
    REQUIRE(client.closeRequestStream(mcp::jsonrpc::RequestId {std::int64_t {51}}));
    releaseToAttach->set();

    REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
    REQUIRE_THROWS_WITH(sent.get(), Catch::Matchers::Equals(std::string(kTerminationError)));

    // Server saw the stream closed, no notifications leaked, and the client holds no live entry.
    REQUIRE(fixture.liveClosedByServer->waitFor());
    REQUIRE(fixture.server.streamCount() == 0);
    REQUIRE_FALSE(fixture.server.enqueueServerMessageToStream(std::string(kListenStreamId), makeNotification(kPushedNotificationMethod)));
    REQUIRE(log->snapshot().empty());
    REQUIRE(weakSource->expired());
  }

  SECTION("initial body notification is not delivered when cancelled before attach")
  {
    const auto log = std::make_shared<MessageLog>();
    const auto responseReady = std::make_shared<Signal>();
    const auto releaseToAttach = std::make_shared<Signal>();
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();

    mcp_http::StreamableHttpClient client(makeClientOptions("http://localhost/mcp", log),
                                          [channel, responseReady, releaseToAttach](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                          {
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            response.body = encodeSseJsonMessage(makeNotification(kAcknowledgedMethod));
                                            mcp_http::SseStreamResponse sse;
                                            sse.live = channel;
                                            response.sse = std::move(sse);
                                            responseReady->set();
                                            static_cast<void>(releaseToAttach->waitFor());
                                            return response;
                                          });

    std::future<mcp_http::StreamableHttpSendResult> sent = startListen(client, 52);
    const ScopeExit unblock(
      [&client, releaseToAttach]() -> void
      {
        releaseToAttach->set();
        client.closeLiveStreams();
      });

    REQUIRE(responseReady->waitFor());
    REQUIRE(client.closeRequestStream(mcp::jsonrpc::RequestId {std::int64_t {52}}));
    releaseToAttach->set();

    REQUIRE(sent.wait_for(kWaitLimit) == std::future_status::ready);
    REQUIRE_THROWS_WITH(sent.get(), Catch::Matchers::Equals(std::string(kTerminationError)));
    REQUIRE(channel->isClosed());
    REQUIRE(log->snapshot().empty());
  }
}

TEST_CASE("closeRequestStream on legacy protocol returns false and remembers nothing", "[transport][http][live][F1-N-408]")
{
  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = "http://localhost/mcp";
  options.enableLegacyHttpSseFallback = false;
  options.headerState->setProtocolVersion(mcp::sdk::kProtocolVersion20251125);

  const auto executorCalls = std::make_shared<std::atomic<std::size_t>>(0);
  mcp_http::StreamableHttpClient client(std::move(options),
                                        [executorCalls](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                        {
                                          executorCalls->fetch_add(1);
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                                          response.body = mcp::jsonrpc::serializeMessage(makeSuccess(61));
                                          return response;
                                        });

  REQUIRE_FALSE(client.closeRequestStream(mcp::jsonrpc::RequestId {std::int64_t {61}}));

  const mcp_http::StreamableHttpSendResult result = client.send(makeLegacyRequest(61, "work"));
  REQUIRE(executorCalls->load() == 1);
  REQUIRE(isSuccessFor(result.response, 61));
}

TEST_CASE("closeRequestStream pending id set is bounded and evicts the oldest unused ids", "[transport][http][live][F1-P-410]")
{
  const auto log = std::make_shared<MessageLog>();
  const auto executorCalls = std::make_shared<std::atomic<std::size_t>>(0);
  mcp_http::StreamableHttpClient client(makeClientOptions("http://localhost/mcp", log),
                                        [executorCalls](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          executorCalls->fetch_add(1);
                                          const mcp::jsonrpc::Message parsed = mcp::jsonrpc::parseMessage(request.body);
                                          const auto id = std::get<std::int64_t>(std::get<mcp::jsonrpc::Request>(parsed).id);
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                                          response.body = mcp::jsonrpc::serializeMessage(makeSuccess(id));
                                          return response;
                                        });

  // Record more unused ids than the bounded capacity (1024); duplicates must not
  // evict earlier ids prematurely.
  for (std::int64_t id = 1; id <= 1060; ++id)
  {
    REQUIRE(client.closeRequestStream(mcp::jsonrpc::RequestId {id}));
  }
  for (int repeat = 0; repeat < 32; ++repeat)
  {
    REQUIRE(client.closeRequestStream(mcp::jsonrpc::RequestId {std::int64_t {1060}}));
  }

  // The oldest id (1) was evicted, so its request executes normally.
  const mcp_http::StreamableHttpSendResult oldest = client.send(makeModernRequest(1, "work"));
  REQUIRE(isSuccessFor(oldest.response, 1));
  REQUIRE(executorCalls->load() == 1);

  // The newest id (1060) is still remembered, so its request is cancelled before execution.
  REQUIRE_THROWS_WITH(client.send(makeModernRequest(1060, "subscriptions/listen")), Catch::Matchers::Equals(std::string(kTerminationError)));
  REQUIRE(executorCalls->load() == 1);
}

TEST_CASE("Live SSE write times out at connectionIoTimeout even when peer bytes arrive during the write", "[transport][http][live][F1-N-438]")
{
  mcp_http::HttpServerOptions serverOptions;
  serverOptions.endpoint.bindAddress = "127.0.0.1";
  serverOptions.endpoint.bindLocalhostOnly = true;
  serverOptions.endpoint.path = "/mcp";
  serverOptions.endpoint.port = 0;
  serverOptions.connectionIoTimeout = std::chrono::milliseconds {500};
  serverOptions.limits.maxSseStreamDuration = std::chrono::seconds {30};

  const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
  const auto closedByServer = std::make_shared<Signal>();
  const auto handlerStarted = std::make_shared<Signal>();

  mcp_http::HttpServerRuntime runtime(serverOptions);
  runtime.setRequestHandler(
    [channel, closedByServer, handlerStarted](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
    {
      mcp_http::ServerResponse response;
      response.statusCode = 200;
      mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
      mcp_http::SseStreamResponse sse;
      sse.live = std::make_shared<CloseObservingSource>(channel, closedByServer);
      response.sse = std::move(sse);
      handlerStarted->set();
      return response;
    });
  runtime.start();
  const ScopeExit stopRuntime([&runtime]() -> void { runtime.stop(); });

  asio::io_context ioContext {1};
  asio::ip::tcp::socket clientSocket {ioContext};
  clientSocket.open(asio::ip::tcp::v4());
  boost::system::error_code optEc;
  clientSocket.set_option(asio::socket_base::receive_buffer_size(4096), optEc);
  clientSocket.connect({asio::ip::address_v4::loopback(), runtime.localPort()});
  const ScopeExit closeSocketAfterJoin(
    [&clientSocket]() -> void
    {
      boost::system::error_code ignored;
      clientSocket.close(ignored);
    });

  const std::string request = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
  asio::write(clientSocket, asio::buffer(request));
  REQUIRE(handlerStarted->waitFor());

  // Run client trickle-reading (capped at 64 KiB) and periodic peer-byte poking
  // asynchronously on ioContext so shutdown closes the socket on the poker
  // thread (no TSan race) and never hangs waiting on a blocked read_some.
  struct AsyncPoker
  {
    asio::ip::tcp::socket *socket;
    asio::steady_timer timer;
    std::string burst = std::string(64U, 'x');
    std::array<char, 8192> trickle {};
    std::size_t bytesRead = 0U;
    bool stopped = false;

    AsyncPoker(asio::io_context &ctx, asio::ip::tcp::socket *sock)
      : socket(sock)
      , timer(ctx)
    {
    }

    auto startRead() -> void
    {
      constexpr std::size_t kMaxTrickleBytes = 64U * 1024U;
      if (stopped || bytesRead >= kMaxTrickleBytes)
      {
        return;
      }
      socket->async_read_some(asio::buffer(trickle),
                              [this](const boost::system::error_code &ec, std::size_t received) -> void
                              {
                                if (stopped || ec || received == 0U)
                                {
                                  return;
                                }
                                bytesRead += received;
                                startRead();
                              });
    }

    auto sendPoke() -> void
    {
      if (stopped)
      {
        return;
      }
      asio::async_write(*socket,
                        asio::buffer(burst),
                        [this](const boost::system::error_code &ec, std::size_t) -> void
                        {
                          if (stopped || ec)
                          {
                            return;
                          }
                          timer.expires_after(std::chrono::milliseconds {20});
                          timer.async_wait(
                            [this](const boost::system::error_code &timerEc) -> void
                            {
                              if (stopped || timerEc)
                              {
                                return;
                              }
                              sendPoke();
                            });
                        });
    }

    auto stop() -> void
    {
      stopped = true;
      timer.cancel();
      boost::system::error_code ignored;
      socket->shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
      socket->close(ignored);
    }
  };

  AsyncPoker asyncPoker {ioContext, &clientSocket};
  asyncPoker.startRead();
  asyncPoker.sendPoke();

  std::thread poker([&ioContext]() -> void { ioContext.run(); });
  const ScopeExit joinPoker(
    [&ioContext, &asyncPoker, &poker]() -> void
    {
      asio::post(ioContext, [&asyncPoker]() -> void { asyncPoker.stop(); });
      if (poker.joinable())
      {
        poker.join();
      }
    });

  // Feed bounded chunks without depending on the OS/peer socket buffer size:
  // keep at most one unread chunk queued in the channel (~256 KiB memory)
  // while keeping an active async_write in flight until TCP backpressure
  // stalls it and connectionIoTimeout (500 ms) fires.
  const std::string chunk = "data: " + std::string(256U * 1024U, 'a') + "\n\n";
  constexpr std::size_t kMaxFedBytes = 32U * 1024U * 1024U;
  std::size_t fedBytes = 0U;
  const auto deadline = std::chrono::steady_clock::now() + kWaitLimit;
  bool closed = false;
  while (std::chrono::steady_clock::now() < deadline)
  {
    if (channel->bufferedBytes() == 0U && fedBytes < kMaxFedBytes)
    {
      if (!channel->write(chunk))
      {
        closed = closedByServer->waitFor(kWaitLimit);
        break;
      }
      fedBytes += chunk.size();
    }
    if (closedByServer->waitFor(std::chrono::milliseconds {10}))
    {
      closed = true;
      break;
    }
  }

  // Must close promptly at connectionIoTimeout (500 ms), far sooner than
  // maxSseStreamDuration (30 s).
  REQUIRE(closed);
}

TEST_CASE("SseStreamChannel invokes availability callbacks outside its mutex and allows re-entrant close, read, and callback replacement", "[transport][http][live][F1-P-439]")
{
  SECTION("re-entrant close() from write() callback")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    const std::weak_ptr<mcp_http::SseStreamChannel> weakChannel = channel;
    std::atomic<int> calls {0};
    channel->setAvailabilityCallback(
      [weakChannel, &calls]() -> void
      {
        calls.fetch_add(1);
        if (const std::shared_ptr<mcp_http::SseStreamChannel> locked = weakChannel.lock())
        {
          locked->close();
        }
      });
    REQUIRE(channel->write("data: hello\n\n"));
    REQUIRE(calls.load() == 1);
    REQUIRE(channel->isClosed());
    REQUIRE_FALSE(channel->write("data: after\n\n"));
    REQUIRE_FALSE(channel->read(std::chrono::milliseconds {0}).has_value());
  }

  SECTION("re-entrant read() from write() callback")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    const ScopeExit clearCallback([channel]() -> void { channel->setAvailabilityCallback({}); });
    const std::weak_ptr<mcp_http::SseStreamChannel> weakChannel = channel;
    std::string observed;
    channel->setAvailabilityCallback(
      [weakChannel, &observed]() -> void
      {
        if (const std::shared_ptr<mcp_http::SseStreamChannel> locked = weakChannel.lock())
        {
          if (const std::optional<std::string> chunk = locked->read(std::chrono::milliseconds {0}); chunk.has_value())
          {
            observed += *chunk;
          }
        }
      });
    REQUIRE(channel->write("data: one\n\n"));
    REQUIRE(observed == "data: one\n\n");
  }

  SECTION("re-entrant close() from finish() callback")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    const std::weak_ptr<mcp_http::SseStreamChannel> weakChannel = channel;
    std::atomic<int> calls {0};
    channel->setAvailabilityCallback(
      [weakChannel, &calls]() -> void
      {
        calls.fetch_add(1);
        if (const std::shared_ptr<mcp_http::SseStreamChannel> locked = weakChannel.lock())
        {
          locked->close();
        }
      });
    channel->finish();
    REQUIRE(calls.load() == 1);
    REQUIRE(channel->isClosed());
  }

  SECTION("re-entrant close() from write() overflow callback")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>(8U, 4U);
    const std::weak_ptr<mcp_http::SseStreamChannel> weakChannel = channel;
    std::atomic<int> calls {0};
    channel->setAvailabilityCallback(
      [weakChannel, &calls]() -> void
      {
        calls.fetch_add(1);
        if (const std::shared_ptr<mcp_http::SseStreamChannel> locked = weakChannel.lock())
        {
          locked->close();
        }
      });
    REQUIRE_FALSE(channel->write("0123456789"));
    REQUIRE(calls.load() == 1);
    REQUIRE(channel->isClosed());
  }

  SECTION("re-entrant close() from immediate setAvailabilityCallback() wakeup")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    const std::weak_ptr<mcp_http::SseStreamChannel> weakChannel = channel;
    REQUIRE(channel->write("data: buffered\n\n"));
    std::atomic<int> calls {0};
    channel->setAvailabilityCallback(
      [weakChannel, &calls]() -> void
      {
        calls.fetch_add(1);
        if (const std::shared_ptr<mcp_http::SseStreamChannel> locked = weakChannel.lock())
        {
          locked->close();
        }
      });
    REQUIRE(calls.load() == 1);
    REQUIRE(channel->isClosed());
  }

  SECTION("re-entrant setAvailabilityCallback({}) clears itself without deadlocking")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    const std::weak_ptr<mcp_http::SseStreamChannel> weakChannel = channel;
    std::atomic<int> calls {0};
    channel->setAvailabilityCallback(
      [weakChannel, &calls]() -> void
      {
        calls.fetch_add(1);
        if (const std::shared_ptr<mcp_http::SseStreamChannel> locked = weakChannel.lock())
        {
          locked->setAvailabilityCallback({});
          locked->close();
        }
      });
    REQUIRE(channel->write("data: once\n\n"));
    REQUIRE(calls.load() == 1);
    REQUIRE(channel->isClosed());
  }

  SECTION("cross-thread setAvailabilityCallback({}) waits for an in-flight callback to finish")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    const auto entered = std::make_shared<Signal>();
    const auto release = std::make_shared<Signal>();
    const auto callbackFinished = std::make_shared<std::atomic<bool>>(false);

    channel->setAvailabilityCallback(
      [entered, release, callbackFinished]() -> void
      {
        entered->set();
        static_cast<void>(release->waitFor(kWaitLimit));
        callbackFinished->store(true);
      });

    std::thread writer([channel]() -> void { static_cast<void>(channel->write("data: trigger\n\n")); });
    const ScopeExit joinWriter(
      [release, &writer]() -> void
      {
        release->set();
        if (writer.joinable())
        {
          writer.join();
        }
      });
    REQUIRE(entered->waitFor(kWaitLimit));

    const auto cleared = std::make_shared<Signal>();
    std::thread clearer(
      [channel, cleared]() -> void
      {
        channel->setAvailabilityCallback({});
        cleared->set();
      });
    const ScopeExit joinClearer(
      [release, &clearer]() -> void
      {
        release->set();
        if (clearer.joinable())
        {
          clearer.join();
        }
      });

    // Clearing must not complete before the in-flight callback finishes.
    REQUIRE_FALSE(cleared->waitFor(std::chrono::milliseconds {100}));
    REQUIRE_FALSE(callbackFinished->load());

    release->set();
    REQUIRE(cleared->waitFor(kWaitLimit));
    REQUIRE(callbackFinished->load());
  }
}

TEST_CASE("Live SSE stream stays open past connectionIoTimeout while idle even after peer bytes arrive during a write", "[transport][http][live][F1-P-440]")
{
  mcp_http::HttpServerOptions serverOptions;
  serverOptions.endpoint.bindAddress = "127.0.0.1";
  serverOptions.endpoint.bindLocalhostOnly = true;
  serverOptions.endpoint.path = "/mcp";
  serverOptions.endpoint.port = 0;
  serverOptions.connectionIoTimeout = std::chrono::milliseconds {600};
  serverOptions.limits.maxSseStreamDuration = std::chrono::seconds {30};

  const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
  const auto closedByServer = std::make_shared<Signal>();
  const auto handlerStarted = std::make_shared<Signal>();

  mcp_http::HttpServerRuntime runtime(serverOptions);
  runtime.setRequestHandler(
    [channel, closedByServer, handlerStarted](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
    {
      mcp_http::ServerResponse response;
      response.statusCode = 200;
      mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
      response.body = "data: first\n\n";
      mcp_http::SseStreamResponse sse;
      sse.live = std::make_shared<CloseObservingSource>(channel, closedByServer);
      response.sse = std::move(sse);
      handlerStarted->set();
      return response;
    });
  runtime.start();
  const ScopeExit stopRuntime([&runtime]() -> void { runtime.stop(); });

  asio::io_context ioContext {1};
  asio::ip::tcp::socket clientSocket {ioContext};
  clientSocket.connect({asio::ip::address_v4::loopback(), runtime.localPort()});
  const ScopeExit closeSocket(
    [&clientSocket]() -> void
    {
      boost::system::error_code ignored;
      clientSocket.close(ignored);
    });

  const std::string request = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
  asio::write(clientSocket, asio::buffer(request));
  REQUIRE(handlerStarted->waitFor());

  // Send extraneous peer bytes while the initial write is occurring, then read
  // the first event.
  const std::string poke = "xxxx";
  asio::write(clientSocket, asio::buffer(poke));

  std::string received;
  std::array<char, 4096> readBuf {};
  while (received.find("data: first\n\n") == std::string::npos)
  {
    boost::system::error_code readEc;
    const std::size_t n = clientSocket.read_some(asio::buffer(readBuf), readEc);
    REQUIRE_FALSE(readEc);
    received.append(readBuf.data(), n);
  }

  // Stay idle beyond connectionIoTimeout (600 ms): the stream must stay open.
  REQUIRE_FALSE(closedByServer->waitFor(std::chrono::milliseconds {900}));

  // Deliver a second event and finish cleanly.
  REQUIRE(channel->write("data: second\n\n"));
  channel->finish();
  while (received.find("data: second\n\n") == std::string::npos)
  {
    boost::system::error_code readEc;
    const std::size_t n = clientSocket.read_some(asio::buffer(readBuf), readEc);
    REQUIRE_FALSE(readEc);
    received.append(readBuf.data(), n);
  }

  REQUIRE(closedByServer->waitFor(kWaitLimit));
}

TEST_CASE("SseStreamChannel serializes concurrent writer callbacks, coalesces wakeups, handles re-entry without deadlock, and drops callbacks on close",
          "[transport][http][live][F1-P-750]")
{
  SECTION("two concurrent writers serialize callbacks and coalesce wakeups into one extra run")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    const ScopeExit clearCallback([channel]() -> void { channel->setAvailabilityCallback({}); });
    const std::weak_ptr<mcp_http::SseStreamChannel> weakChannel = channel;

    const auto firstEntered = std::make_shared<Signal>();
    const auto releaseFirst = std::make_shared<Signal>();
    const auto w2Finished = std::make_shared<Signal>();
    const auto active = std::make_shared<std::atomic<int>>(0);
    const auto maxActive = std::make_shared<std::atomic<int>>(0);
    const auto calls = std::make_shared<std::atomic<int>>(0);
    const auto collectedMutex = std::make_shared<std::mutex>();
    const auto collected = std::make_shared<std::string>();

    channel->setAvailabilityCallback(
      [weakChannel, firstEntered, releaseFirst, active, maxActive, calls, collectedMutex, collected]() -> void
      {
        const int nowActive = active->fetch_add(1) + 1;
        int prevMax = maxActive->load();
        while (nowActive > prevMax && !maxActive->compare_exchange_weak(prevMax, nowActive))
        {
        }

        const int invocation = calls->fetch_add(1) + 1;
        if (invocation == 1)
        {
          if (const std::shared_ptr<mcp_http::SseStreamChannel> locked = weakChannel.lock())
          {
            if (const std::optional<std::string> chunk = locked->read(std::chrono::milliseconds {0}); chunk.has_value())
            {
              const std::scoped_lock lock(*collectedMutex);
              *collected += *chunk;
            }
          }
          firstEntered->set();
          static_cast<void>(releaseFirst->waitFor(kWaitLimit));
        }
        else if (const std::shared_ptr<mcp_http::SseStreamChannel> locked = weakChannel.lock())
        {
          if (const std::optional<std::string> chunk = locked->read(std::chrono::milliseconds {0}); chunk.has_value())
          {
            const std::scoped_lock lock(*collectedMutex);
            *collected += *chunk;
          }
        }

        active->fetch_sub(1);
      });

    std::thread writer1([channel]() -> void { static_cast<void>(channel->write("data: 1\n\n")); });
    const ScopeExit joinWriter1(
      [releaseFirst, &writer1]() -> void
      {
        releaseFirst->set();
        if (writer1.joinable())
        {
          writer1.join();
        }
      });

    REQUIRE(firstEntered->waitFor(kWaitLimit));

    std::thread writer2(
      [channel, w2Finished]() -> void
      {
        static_cast<void>(channel->write("data: 2\n\n"));
        static_cast<void>(channel->write("data: 3\n\n"));
        static_cast<void>(channel->write("data: 4\n\n"));
        w2Finished->set();
      });
    const ScopeExit joinWriter2(
      [releaseFirst, &writer2]() -> void
      {
        releaseFirst->set();
        if (writer2.joinable())
        {
          writer2.join();
        }
      });

    // Writer 2 must return promptly (coalescing its wakeups) without entering
    // the callback concurrently with Writer 1.
    REQUIRE(w2Finished->waitFor(kWaitLimit));
    REQUIRE(maxActive->load() == 1);

    releaseFirst->set();
    writer1.join();
    writer2.join();

    REQUIRE(maxActive->load() == 1);
    REQUIRE(calls->load() == 2);
    const std::scoped_lock lock(*collectedMutex);
    REQUIRE(*collected == "data: 1\n\ndata: 2\n\ndata: 3\n\ndata: 4\n\n");
  }

  SECTION("two concurrent writers with re-entrant read, setAvailabilityCallback({}), and close do not deadlock")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    const std::weak_ptr<mcp_http::SseStreamChannel> weakChannel = channel;

    const auto firstEntered = std::make_shared<Signal>();
    const auto releaseFirst = std::make_shared<Signal>();
    const auto w2Finished = std::make_shared<Signal>();
    const auto active = std::make_shared<std::atomic<int>>(0);
    const auto maxActive = std::make_shared<std::atomic<int>>(0);
    const auto calls = std::make_shared<std::atomic<int>>(0);
    const auto observedMutex = std::make_shared<std::mutex>();
    const auto observed = std::make_shared<std::string>();

    channel->setAvailabilityCallback(
      [weakChannel, firstEntered, releaseFirst, active, maxActive, calls, observedMutex, observed]() -> void
      {
        const int nowActive = active->fetch_add(1) + 1;
        int prevMax = maxActive->load();
        while (nowActive > prevMax && !maxActive->compare_exchange_weak(prevMax, nowActive))
        {
        }
        const int invocation = calls->fetch_add(1) + 1;
        if (invocation == 1)
        {
          firstEntered->set();
          static_cast<void>(releaseFirst->waitFor(kWaitLimit));
        }

        if (const std::shared_ptr<mcp_http::SseStreamChannel> locked = weakChannel.lock())
        {
          if (const std::optional<std::string> chunk = locked->read(std::chrono::milliseconds {0}); chunk.has_value())
          {
            const std::scoped_lock lock(*observedMutex);
            *observed += *chunk;
          }
          locked->setAvailabilityCallback({});
          locked->close();
        }
        active->fetch_sub(1);
      });

    std::thread writer1([channel]() -> void { static_cast<void>(channel->write("data: one\n\n")); });
    const ScopeExit joinWriter1(
      [releaseFirst, &writer1]() -> void
      {
        releaseFirst->set();
        if (writer1.joinable())
        {
          writer1.join();
        }
      });

    REQUIRE(firstEntered->waitFor(kWaitLimit));

    std::thread writer2(
      [channel, w2Finished]() -> void
      {
        static_cast<void>(channel->write("data: two\n\n"));
        w2Finished->set();
      });
    const ScopeExit joinWriter2(
      [releaseFirst, &writer2]() -> void
      {
        releaseFirst->set();
        if (writer2.joinable())
        {
          writer2.join();
        }
      });

    REQUIRE(w2Finished->waitFor(kWaitLimit));
    releaseFirst->set();
    writer1.join();
    writer2.join();

    REQUIRE(maxActive->load() == 1);
    REQUIRE(calls->load() == 1);
    REQUIRE(channel->isClosed());
    const std::scoped_lock lock(*observedMutex);
    REQUIRE(*observed == "data: one\n\ndata: two\n\n");
  }

  SECTION("re-entrant setAvailabilityCallback installs replacement that runs after current callback exits")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    const ScopeExit clearCallback([channel]() -> void { channel->setAvailabilityCallback({}); });
    const std::weak_ptr<mcp_http::SseStreamChannel> weakChannel = channel;

    const auto firstFinished = std::make_shared<std::atomic<bool>>(false);
    const auto secondSawFirstFinished = std::make_shared<std::atomic<bool>>(false);
    const auto secondCalls = std::make_shared<std::atomic<int>>(0);
    const auto observed = std::make_shared<std::string>();

    channel->setAvailabilityCallback(
      [weakChannel, firstFinished, secondSawFirstFinished, secondCalls, observed]() -> void
      {
        if (const std::shared_ptr<mcp_http::SseStreamChannel> locked = weakChannel.lock())
        {
          locked->setAvailabilityCallback(
            [weakChannel, firstFinished, secondSawFirstFinished, secondCalls, observed]() -> void
            {
              secondSawFirstFinished->store(firstFinished->load());
              secondCalls->fetch_add(1);
              if (const std::shared_ptr<mcp_http::SseStreamChannel> inner = weakChannel.lock())
              {
                if (const std::optional<std::string> chunk = inner->read(std::chrono::milliseconds {0}); chunk.has_value())
                {
                  *observed += *chunk;
                }
              }
            });
        }
        firstFinished->store(true);
      });

    REQUIRE(channel->write("data: handoff\n\n"));
    REQUIRE(firstFinished->load());
    REQUIRE(secondCalls->load() == 1);
    REQUIRE(secondSawFirstFinished->load());
    REQUIRE(*observed == "data: handoff\n\n");
  }

  SECTION("closing, overflowing, or finishing a channel drops its stored callback and breaks self-reference cycles")
  {
    // Re-entrant close() from write() callback.
    std::weak_ptr<mcp_http::SseStreamChannel> weakClosed;
    {
      const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
      weakClosed = channel;
      channel->setAvailabilityCallback([channel]() -> void { channel->close(); });
      REQUIRE(channel->write("data: close\n\n"));
      REQUIRE(channel->isClosed());
    }
    REQUIRE(weakClosed.expired());

    // Overflow write() closes channel and drops callback.
    std::weak_ptr<mcp_http::SseStreamChannel> weakOverflow;
    std::atomic<int> overflowCalls {0};
    {
      const auto channel = std::make_shared<mcp_http::SseStreamChannel>(8U, 4U);
      weakOverflow = channel;
      channel->setAvailabilityCallback([channel, &overflowCalls]() -> void { overflowCalls.fetch_add(1); });
      REQUIRE_FALSE(channel->write("0123456789"));
      REQUIRE(channel->isClosed());
    }
    REQUIRE(overflowCalls.load() == 1);
    REQUIRE(weakOverflow.expired());

    // finish() delivers wakeup and drops callback even if close() is not called.
    std::weak_ptr<mcp_http::SseStreamChannel> weakFinished;
    std::atomic<int> finishCalls {0};
    {
      const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
      weakFinished = channel;
      channel->setAvailabilityCallback([channel, &finishCalls]() -> void { finishCalls.fetch_add(1); });
      channel->finish();
      REQUIRE(channel->isClosed());
    }
    REQUIRE(finishCalls.load() == 1);
    REQUIRE(weakFinished.expired());

    // Concurrent close() while another thread is inside the callback coalesces
    // one final run and drops the callback afterwards.
    std::weak_ptr<int> weakSentinel;
    const auto entered = std::make_shared<Signal>();
    const auto release = std::make_shared<Signal>();
    const auto concurrentCloseCalls = std::make_shared<std::atomic<int>>(0);
    {
      const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
      auto sentinel = std::make_shared<int>(42);
      weakSentinel = sentinel;
      channel->setAvailabilityCallback(
        [sentinel = std::move(sentinel), entered, release, concurrentCloseCalls]() -> void
        {
          const int callIndex = concurrentCloseCalls->fetch_add(1) + 1;
          if (callIndex == 1)
          {
            entered->set();
            static_cast<void>(release->waitFor(kWaitLimit));
          }
        });

      std::thread writer([channel]() -> void { static_cast<void>(channel->write("data: live\n\n")); });
      const ScopeExit joinWriter(
        [release, &writer]() -> void
        {
          release->set();
          if (writer.joinable())
          {
            writer.join();
          }
        });
      REQUIRE(entered->waitFor(kWaitLimit));

      channel->close();
      release->set();
      writer.join();
      REQUIRE(concurrentCloseCalls->load() == 2);
      REQUIRE(weakSentinel.expired());
    }
  }
}

TEST_CASE("SseStreamChannel callback replacement never overlaps old and new callbacks, never invokes replaced callback, and closed channel retains no callback",
          "[transport][http][live][F1-N-751]")
{
  SECTION("cross-thread setAvailabilityCallback never overlaps old and new callbacks and never invokes replaced callback afterwards")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    const ScopeExit clearCallback([channel]() -> void { channel->setAvailabilityCallback({}); });

    const auto oldEntered = std::make_shared<Signal>();
    const auto releaseOld = std::make_shared<Signal>();
    const auto oldRunning = std::make_shared<std::atomic<bool>>(false);
    const auto oldFinished = std::make_shared<std::atomic<bool>>(false);
    const auto oldCalls = std::make_shared<std::atomic<int>>(0);
    const auto newCalls = std::make_shared<std::atomic<int>>(0);
    const auto overlapped = std::make_shared<std::atomic<bool>>(false);

    channel->setAvailabilityCallback(
      [oldEntered, releaseOld, oldRunning, oldFinished, oldCalls]() -> void
      {
        oldRunning->store(true);
        oldCalls->fetch_add(1);
        oldEntered->set();
        static_cast<void>(releaseOld->waitFor(kWaitLimit));
        oldRunning->store(false);
        oldFinished->store(true);
      });

    std::thread writer1([channel]() -> void { static_cast<void>(channel->write("data: first\n\n")); });
    const ScopeExit joinWriter1(
      [releaseOld, &writer1]() -> void
      {
        releaseOld->set();
        if (writer1.joinable())
        {
          writer1.join();
        }
      });

    REQUIRE(oldEntered->waitFor(kWaitLimit));

    const auto replacerStarted = std::make_shared<Signal>();
    const auto replaced = std::make_shared<Signal>();
    std::thread replacer(
      [channel, replacerStarted, replaced, oldRunning, newCalls, overlapped]() -> void
      {
        replacerStarted->set();
        channel->setAvailabilityCallback(
          [oldRunning, newCalls, overlapped]() -> void
          {
            if (oldRunning->load())
            {
              overlapped->store(true);
            }
            newCalls->fetch_add(1);
          });
        replaced->set();
      });
    const ScopeExit joinReplacer(
      [releaseOld, &replacer]() -> void
      {
        releaseOld->set();
        if (replacer.joinable())
        {
          replacer.join();
        }
      });

    REQUIRE(replacerStarted->waitFor(kWaitLimit));

    // Replacement must wait while the previous callback is still running.
    REQUIRE_FALSE(replaced->waitFor(std::chrono::milliseconds {100}));

    // A concurrent write during replacement must invoke neither the old nor the
    // new callback while the old callback is still running.
    const auto writer2Done = std::make_shared<Signal>();
    std::thread writer2(
      [channel, writer2Done]() -> void
      {
        static_cast<void>(channel->write("data: mid-replace\n\n"));
        writer2Done->set();
      });
    const ScopeExit joinWriter2(
      [releaseOld, &writer2]() -> void
      {
        releaseOld->set();
        if (writer2.joinable())
        {
          writer2.join();
        }
      });

    REQUIRE(writer2Done->waitFor(kWaitLimit));
    REQUIRE(newCalls->load() == 0);
    REQUIRE_FALSE(overlapped->load());

    releaseOld->set();
    REQUIRE(replaced->waitFor(kWaitLimit));
    writer1.join();
    writer2.join();
    replacer.join();

    REQUIRE(oldFinished->load());
    REQUIRE_FALSE(overlapped->load());
    REQUIRE(oldCalls->load() >= 1);
    const int oldCallsAfterReplace = oldCalls->load();

    // Subsequent writes must never invoke the replaced callback.
    REQUIRE(channel->write("data: post-replace\n\n"));
    REQUIRE(oldCalls->load() == oldCallsAfterReplace);
    REQUIRE(newCalls->load() >= 1);
  }

  SECTION("setting a callback on an already-closed channel retains no callback afterwards")
  {
    std::weak_ptr<mcp_http::SseStreamChannel> weakChannel;
    std::weak_ptr<int> weakSentinel;
    std::atomic<int> calls {0};
    {
      const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
      weakChannel = channel;
      channel->close();

      auto sentinel = std::make_shared<int>(99);
      weakSentinel = sentinel;
      channel->setAvailabilityCallback([channel, sentinel = std::move(sentinel), &calls]() -> void { calls.fetch_add(1); });

      // The closed channel must already have dropped the callback before
      // setAvailabilityCallback returned, and further close() must not fire it.
      REQUIRE(weakSentinel.expired());
      channel->close();
      REQUIRE(calls.load() == 1);
    }
    REQUIRE(weakChannel.expired());
  }
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)
