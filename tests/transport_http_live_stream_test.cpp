#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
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

  [[nodiscard]] auto waitFor() -> bool
  {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, kWaitLimit, [this]() -> bool { return set_; });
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

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)
