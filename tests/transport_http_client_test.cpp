#include <algorithm>
#include <array>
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
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <mcp/auth/access_token_provider.hpp>
#include <mcp/http/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/transport/all.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)

namespace
{

namespace mcp_http = mcp::transport::http;

class LocalHttpServerFixture
{
public:
  mcp_http::StreamableHttpServer server;

  auto execute(const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
  {
    {
      const std::scoped_lock lock(mutex_);
      requests_.push_back(request);
    }

    if (beforeHandle)
    {
      beforeHandle(request);
    }

    return server.handleRequest(request);
  }

  [[nodiscard]] auto requests() const -> std::vector<mcp_http::ServerRequest>
  {
    const std::scoped_lock lock(mutex_);
    return requests_;
  }

  std::function<void(const mcp_http::ServerRequest &)> beforeHandle;

private:
  mutable std::mutex mutex_;
  std::vector<mcp_http::ServerRequest> requests_;
};

auto makeClientOptions(std::vector<std::uint32_t> *retryDelays = nullptr) -> mcp_http::StreamableHttpClientOptions
{
  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = "http://localhost/mcp";
  options.defaultRetryMilliseconds = 10;
  options.waitBeforeReconnect = [retryDelays](std::uint32_t retryMilliseconds) -> void
  {
    if (retryDelays != nullptr)
    {
      retryDelays->push_back(retryMilliseconds);
    }
  };
  return options;
}

auto makeRequest(std::int64_t id, std::string method) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::move(method);
  return mcp::jsonrpc::Message {request};
}

auto makeSuccessResponse(std::int64_t id) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::SuccessResponse response;
  response.id = id;
  response.result = mcp::jsonrpc::JsonValue::object();
  response.result["ok"] = true;
  return mcp::jsonrpc::Message {response};
}

auto makeNotification(std::string method) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Notification notification;
  notification.method = std::move(method);
  return mcp::jsonrpc::Message {notification};
}

auto isNotificationMethod(const mcp::jsonrpc::Message &message, std::string_view method) -> bool
{
  return std::holds_alternative<mcp::jsonrpc::Notification>(message) && std::get<mcp::jsonrpc::Notification>(message).method == method;
}

auto isSuccessResponseFor(const mcp::jsonrpc::Message &message, std::int64_t id) -> bool
{
  return std::holds_alternative<mcp::jsonrpc::SuccessResponse>(message) && std::get<mcp::jsonrpc::SuccessResponse>(message).id == mcp::jsonrpc::RequestId {std::int64_t {id}};
}

auto countPostRequests(const std::vector<mcp_http::ServerRequest> &requests) -> std::size_t
{
  std::size_t count = 0;
  for (const auto &request : requests)
  {
    if (request.method == mcp_http::ServerRequestMethod::kPost)
    {
      ++count;
    }
  }

  return count;
}

auto requireExceptionContains(const std::function<void()> &operation, const std::vector<std::string_view> &expectedSnippets) -> void
{
  try
  {
    operation();
    FAIL("Expected operation to throw an exception.");
  }
  catch (const std::exception &exception)
  {
    const std::string message = exception.what();
    for (const std::string_view snippet : expectedSnippets)
    {
      REQUIRE(message.find(snippet) != std::string::npos);
    }
  }
}

/// Synchronization gate used to verify that two threads execute inside the
/// same RequestExecutor call simultaneously. The first thread to enter signals
/// its arrival and blocks until the second thread enters. The second thread
/// sees the first's signal, signals its own arrival (unblocking the first),
/// and both proceed. Used with serializeExecutorCalls = false.
struct OverlapGate
{
  std::promise<void> threadAEntered;
  std::promise<void> threadBEntered;
  std::future<void> threadAReady;
  std::future<void> threadBReady;
  std::atomic<std::size_t> maxConcurrent {0};
  std::atomic<std::size_t> currentConcurrent {0};
  std::atomic<bool> firstThreadArrived {false};

  OverlapGate()
    : threadAReady(threadAEntered.get_future())
    , threadBReady(threadBEntered.get_future())
  {
  }
};

}  // namespace

TEST_CASE("HTTP client sends notifications/responses with POST and handles 202", "[transport][http][client]")
{
  LocalHttpServerFixture fixture;
  mcp_http::StreamableHttpClient client(makeClientOptions(), [&fixture](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return fixture.execute(request); });

  const auto notificationResult = client.send(makeNotification("notifications/initialized"));
  REQUIRE(notificationResult.statusCode == 202);
  REQUIRE(notificationResult.messages.empty());
  REQUIRE_FALSE(notificationResult.response.has_value());

  const auto responseResult = client.send(makeSuccessResponse(7));
  REQUIRE(responseResult.statusCode == 202);
  REQUIRE(responseResult.messages.empty());
  REQUIRE_FALSE(responseResult.response.has_value());

  const auto requests = fixture.requests();
  REQUIRE(requests.size() == 2);

  for (const auto &request : requests)
  {
    REQUIRE(request.method == mcp_http::ServerRequestMethod::kPost);
    REQUIRE(mcp_http::getHeader(request.headers, mcp_http::kHeaderAccept) == std::optional<std::string> {"application/json, text/event-stream"});
    REQUIRE(mcp_http::getHeader(request.headers, mcp_http::kHeaderContentType) == std::optional<std::string> {"application/json"});
  }
}

TEST_CASE("HTTP client throws when JSON body is returned with unsupported content type", "[transport][http][client]")
{
  mcp_http::StreamableHttpClient client(makeClientOptions(),
                                        [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                        {
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/plain");
                                          response.body = mcp::jsonrpc::serializeMessage(makeSuccessResponse(11));
                                          return response;
                                        });

  requireExceptionContains([&client]() -> void { static_cast<void>(client.send(makeRequest(11, "tools/list"))); }, {"content type", "application/json", "text/event-stream"});
}

TEST_CASE("HTTP client rejects malformed SSE payloads", "[transport][http][client]")
{
  mcp_http::StreamableHttpClient client(makeClientOptions(),
                                        [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                        {
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                          response.body = "data: {not-json}\n\n";
                                          return response;
                                        });

  requireExceptionContains([&client]() -> void { static_cast<void>(client.send(makeRequest(12, "tools/list"))); }, {"Failed to parse JSON-RPC message"});
}

TEST_CASE("HTTP client surfaces actionable 404 error for stale session requests", "[transport][http][client]")
{
  std::vector<mcp_http::ServerRequest> observedRequests;

  auto headerState = std::make_shared<mcp_http::SharedHeaderState>();
  REQUIRE(headerState->captureFromInitializeResponse("stale-session", ""));

  mcp_http::StreamableHttpClientOptions options = makeClientOptions();
  options.headerState = headerState;

  mcp_http::StreamableHttpClient client(std::move(options),
                                        [&observedRequests](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          observedRequests.push_back(request);

                                          mcp_http::ServerResponse response;
                                          response.statusCode = 404;
                                          return response;
                                        });

  requireExceptionContains([&client]() -> void { static_cast<void>(client.send(makeRequest(13, "initialize"))); }, {"404", "expected 200"});

  REQUIRE(observedRequests.size() == 1);
  REQUIRE(mcp_http::getHeader(observedRequests.front().headers, mcp_http::kHeaderMcpSessionId) == std::optional<std::string> {"stale-session"});
}

TEST_CASE("HTTP client reconnects with GET Last-Event-ID and respects retry guidance", "[transport][http][client]")
{
  LocalHttpServerFixture fixture;
  fixture.server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.useSse = true;
      result.closeSseConnection = true;
      result.retryMilliseconds = 37;
      result.preResponseMessages.push_back(makeNotification("notifications/customProgress"));
      return result;
    });

  bool queuedFinalResponse = false;
  fixture.beforeHandle = [&fixture, &queuedFinalResponse](const mcp_http::ServerRequest &request) -> void
  {
    const auto lastEventId = mcp_http::getHeader(request.headers, mcp_http::kHeaderLastEventId);
    if (!queuedFinalResponse && request.method == mcp_http::ServerRequestMethod::kGet && lastEventId.has_value())
    {
      REQUIRE(fixture.server.enqueueServerMessage(makeSuccessResponse(91)));
      queuedFinalResponse = true;
    }
  };

  std::vector<std::uint32_t> retryDelays;
  mcp_http::StreamableHttpClient client(makeClientOptions(&retryDelays),
                                        [&fixture](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return fixture.execute(request); });

  const auto result = client.send(makeRequest(91, "longRunning"));

  REQUIRE(result.response.has_value());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*result.response));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(*result.response).id == mcp::jsonrpc::RequestId {std::int64_t {91}});
  REQUIRE(result.messages.size() == 1);
  REQUIRE(isNotificationMethod(result.messages.front(), "notifications/customProgress"));
  REQUIRE(retryDelays == std::vector<std::uint32_t> {37});

  const auto requests = fixture.requests();
  REQUIRE(requests.size() >= 2);
  REQUIRE(requests.front().method == mcp_http::ServerRequestMethod::kPost);
  REQUIRE(countPostRequests(requests) == 1);

  bool observedResumeGet = false;
  for (const auto &request : requests)
  {
    if (request.method != mcp_http::ServerRequestMethod::kGet)
    {
      continue;
    }

    const auto lastEventId = mcp_http::getHeader(request.headers, mcp_http::kHeaderLastEventId);
    if (!lastEventId.has_value())
    {
      continue;
    }

    observedResumeGet = true;
    REQUIRE(mcp_http::getHeader(request.headers, mcp_http::kHeaderAccept) == std::optional<std::string> {"text/event-stream"});
    REQUIRE(mcp::http::sse::parseEventId(*lastEventId).has_value());
  }

  REQUIRE(observedResumeGet);
}

TEST_CASE("HTTP client supports GET listen stream alongside POST SSE resume without duplicates", "[transport][http][client]")
{
  LocalHttpServerFixture fixture;
  fixture.server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.useSse = true;
      result.closeSseConnection = true;
      result.retryMilliseconds = 12;
      return result;
    });

  bool sawPost = false;
  bool queuedPostResponse = false;
  fixture.beforeHandle = [&fixture, &sawPost, &queuedPostResponse](const mcp_http::ServerRequest &request) -> void
  {
    if (request.method == mcp_http::ServerRequestMethod::kPost)
    {
      sawPost = true;
      return;
    }

    const auto lastEventId = mcp_http::getHeader(request.headers, mcp_http::kHeaderLastEventId);
    if (request.method == mcp_http::ServerRequestMethod::kGet && sawPost && !queuedPostResponse && lastEventId.has_value())
    {
      REQUIRE(fixture.server.enqueueServerMessage(makeSuccessResponse(17)));
      queuedPostResponse = true;
    }
  };

  std::vector<std::uint32_t> retryDelays;
  mcp_http::StreamableHttpClient client(makeClientOptions(&retryDelays),
                                        [&fixture](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return fixture.execute(request); });

  const auto opened = client.openListenStream();
  REQUIRE(opened.statusCode == 200);
  REQUIRE(opened.streamOpen);
  REQUIRE(opened.messages.empty());

  REQUIRE(fixture.server.enqueueServerMessage(makeNotification("notifications/listen")));
  const auto firstListenPoll = client.pollListenStream();
  REQUIRE(firstListenPoll.statusCode == 200);
  REQUIRE(firstListenPoll.streamOpen);
  REQUIRE(firstListenPoll.messages.size() == 1);
  REQUIRE(isNotificationMethod(firstListenPoll.messages.front(), "notifications/listen"));

  const auto sendResult = client.send(makeRequest(17, "work"));
  REQUIRE(sendResult.response.has_value());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*sendResult.response));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(*sendResult.response).id == mcp::jsonrpc::RequestId {std::int64_t {17}});

  const auto secondListenPoll = client.pollListenStream();
  REQUIRE(secondListenPoll.statusCode == 200);

  std::size_t listenNotificationCount = 0;
  for (const auto &message : firstListenPoll.messages)
  {
    if (isNotificationMethod(message, "notifications/listen"))
    {
      ++listenNotificationCount;
    }
  }

  for (const auto &message : sendResult.messages)
  {
    if (isNotificationMethod(message, "notifications/listen"))
    {
      ++listenNotificationCount;
    }
  }

  for (const auto &message : secondListenPoll.messages)
  {
    if (isNotificationMethod(message, "notifications/listen"))
    {
      ++listenNotificationCount;
    }

    REQUIRE_FALSE(isSuccessResponseFor(message, 17));
  }

  REQUIRE(listenNotificationCount == 1);

  std::size_t responseCount = 0;
  if (sendResult.response.has_value() && std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*sendResult.response)
      && std::get<mcp::jsonrpc::SuccessResponse>(*sendResult.response).id == mcp::jsonrpc::RequestId {std::int64_t {17}})
  {
    ++responseCount;
  }

  for (const auto &message : sendResult.messages)
  {
    if (isSuccessResponseFor(message, 17))
    {
      ++responseCount;
    }
  }

  for (const auto &message : firstListenPoll.messages)
  {
    if (isSuccessResponseFor(message, 17))
    {
      ++responseCount;
    }
  }

  for (const auto &message : secondListenPoll.messages)
  {
    if (isSuccessResponseFor(message, 17))
    {
      ++responseCount;
    }
  }

  REQUIRE(responseCount == 1);

  const auto requests = fixture.requests();
  std::set<std::string> resumedStreamIds;
  for (const auto &request : requests)
  {
    if (request.method != mcp_http::ServerRequestMethod::kGet)
    {
      continue;
    }

    const auto lastEventId = mcp_http::getHeader(request.headers, mcp_http::kHeaderLastEventId);
    if (!lastEventId.has_value())
    {
      continue;
    }

    const auto parsed = mcp::http::sse::parseEventId(*lastEventId);
    REQUIRE(parsed.has_value());
    resumedStreamIds.insert(parsed->streamId);
  }

  REQUIRE(resumedStreamIds.size() >= 2);
}
TEST_CASE("HTTP client POST response stream resume is independent of GET listen stream", "[transport][http][client]")
{
  LocalHttpServerFixture fixture;

  // POST returns SSE with the JSON-RPC response but keeps the stream open.
  // Without a GET listen stream, enqueued notifications fall back to the POST stream.
  fixture.server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.useSse = true;
      result.terminateSseAfterResponse = false;
      result.closeSseConnection = false;
      result.retryMilliseconds = 5;
      result.response = mcp::jsonrpc::Response {mcp::jsonrpc::makeSuccessResponse(request.id, mcp::jsonrpc::JsonValue::object())};
      return result;
    });

  std::atomic<bool> postSendCompleted {false};
  std::atomic<bool> queuedFollowUp {false};
  fixture.beforeHandle = [&fixture, &postSendCompleted, &queuedFollowUp](const mcp_http::ServerRequest &request) -> void
  {
    if (!postSendCompleted.load() || queuedFollowUp.load())
    {
      return;
    }
    if (request.method != mcp_http::ServerRequestMethod::kGet)
    {
      return;
    }
    const auto lastEventId = mcp_http::getHeader(request.headers, mcp_http::kHeaderLastEventId);
    if (!lastEventId.has_value())
    {
      return;
    }
    REQUIRE(fixture.server.enqueueServerMessage(makeNotification("notifications/postStreamFollowUp")));
    queuedFollowUp.store(true);
  };

  mcp_http::StreamableHttpClient client(makeClientOptions(), [&fixture](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return fixture.execute(request); });

  // --- Phase 1: POST response stream metadata + independent resume ---
  const auto sendResult = client.send(makeRequest(55, "work"));
  REQUIRE(sendResult.response.has_value());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*sendResult.response));
  REQUIRE(sendResult.responseStreamOpen);
  REQUIRE(sendResult.lastEventId.has_value());
  REQUIRE_FALSE(sendResult.lastEventId->empty());
  // POST must not invent a GET listen stream
  REQUIRE_FALSE(client.hasActiveListenStream());

  postSendCompleted.store(true);

  const auto resumed = client.resumeResponseStream(*sendResult.lastEventId);
  REQUIRE(resumed.statusCode == 200);
  REQUIRE(resumed.lastEventId.has_value());

  bool sawFollowUp = false;
  for (const auto &message : resumed.messages)
  {
    if (isNotificationMethod(message, "notifications/postStreamFollowUp"))
    {
      sawFollowUp = true;
    }
  }
  REQUIRE(sawFollowUp);
  // Still no GET listen stream after POST resume
  REQUIRE_FALSE(client.hasActiveListenStream());

  // --- Phase 2: GET listen can be opened after POST activity without interference ---
  const auto opened = client.openListenStream();
  REQUIRE(opened.streamOpen);
  REQUIRE(client.hasActiveListenStream());

  const auto listenPoll = client.pollListenStream();
  REQUIRE(listenPoll.statusCode == 200);
  REQUIRE(listenPoll.streamOpen);
  REQUIRE(client.hasActiveListenStream());
}
TEST_CASE("HTTP client legacy fallback normalizes absolute endpoint targets", "[transport][http][client]")
{
  mcp_http::StreamableHttpClientOptions options = makeClientOptions();
  options.endpointUrl = "http://localhost/mcp";
  options.enableLegacyHttpSseFallback = true;
  options.legacyFallbackSsePath = "http://localhost/events#ignored";
  options.legacyFallbackPostPath = "http://localhost:80?mode=legacy#fragment";

  std::vector<mcp_http::ServerRequest> observedRequests;
  mcp_http::StreamableHttpClient client(std::move(options),
                                        [&observedRequests](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          observedRequests.push_back(request);

                                          if (observedRequests.size() == 1)
                                          {
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 404;
                                            return response;
                                          }

                                          if (observedRequests.size() == 2)
                                          {
                                            REQUIRE(request.method == mcp_http::ServerRequestMethod::kGet);
                                            REQUIRE(request.path == "/events");

                                            mcp::http::sse::Event endpointEvent;
                                            endpointEvent.event = "endpoint";
                                            endpointEvent.data = "";

                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            response.body = mcp::http::sse::encodeEvents({endpointEvent});
                                            return response;
                                          }

                                          if (observedRequests.size() == 3)
                                          {
                                            REQUIRE(request.method == mcp_http::ServerRequestMethod::kPost);
                                            REQUIRE(request.path == "/?mode=legacy");

                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                                            response.body = mcp::jsonrpc::serializeMessage(makeSuccessResponse(501));
                                            return response;
                                          }

                                          FAIL("Unexpected request in legacy fallback endpoint normalization test.");
                                          return {};
                                        });

  const mcp_http::StreamableHttpSendResult result = client.send(makeRequest(501, "initialize"));
  REQUIRE(result.statusCode == 200);
  REQUIRE(result.response.has_value());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*result.response));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(*result.response).id == mcp::jsonrpc::RequestId {std::int64_t {501}});
}

TEST_CASE("HTTP client legacy fallback rejects userinfo in absolute endpoint targets", "[transport][http][client]")
{
  mcp_http::StreamableHttpClientOptions options = makeClientOptions();
  options.endpointUrl = "http://localhost/mcp";
  options.enableLegacyHttpSseFallback = true;
  options.legacyFallbackPostPath = "http://user@localhost/rpc";

  std::vector<mcp_http::ServerRequest> observedRequests;
  mcp_http::StreamableHttpClient client(std::move(options),
                                        [&observedRequests](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          observedRequests.push_back(request);
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 404;
                                          return response;
                                        });

  requireExceptionContains([&client]() -> void { static_cast<void>(client.send(makeRequest(502, "initialize"))); }, {"absolute path", "same-origin"});
  REQUIRE(observedRequests.size() == 1);
}

TEST_CASE("HTTP client clears session state on HTTP 404 and subsequent requests omit MCP-Session-Id", "[transport][http][client]")
{
  std::vector<mcp_http::ServerRequest> observedRequests;

  auto headerState = std::make_shared<mcp_http::SharedHeaderState>();
  // Simulate a session that was established in a previous connection
  REQUIRE(headerState->captureFromInitializeResponse("active-session", "2025-11-25"));

  mcp_http::StreamableHttpClientOptions options = makeClientOptions();
  options.headerState = headerState;

  std::size_t requestIndex = 0;
  mcp_http::StreamableHttpClient client(std::move(options),
                                        [&observedRequests, &requestIndex](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          observedRequests.push_back(request);

                                          mcp_http::ServerResponse response;

                                          // First request: return 404 to simulate session expiration
                                          if (requestIndex == 0)
                                          {
                                            response.statusCode = 404;
                                            ++requestIndex;
                                            return response;
                                          }

                                          // Subsequent requests: return 200 OK
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                                          response.body = mcp::jsonrpc::serializeMessage(makeSuccessResponse(100));
                                          ++requestIndex;
                                          return response;
                                        });

  // First request should include the session ID
  requireExceptionContains([&client]() -> void { static_cast<void>(client.send(makeRequest(100, "tools/list"))); }, {"404"});

  REQUIRE(observedRequests.size() == 1);
  REQUIRE(mcp_http::getHeader(observedRequests.front().headers, mcp_http::kHeaderMcpSessionId) == std::optional<std::string> {"active-session"});

  // Verify session state was cleared
  REQUIRE_FALSE(headerState->replayOnSubsequentRequests());
  REQUIRE_FALSE(headerState->sessionId().has_value());

  // Next request should NOT include MCP-Session-Id
  const auto secondRequestResult = client.send(makeRequest(101, "tools/list"));
  REQUIRE(secondRequestResult.statusCode == 200);
  REQUIRE(observedRequests.size() == 2);
  REQUIRE_FALSE(mcp_http::getHeader(observedRequests.back().headers, mcp_http::kHeaderMcpSessionId).has_value());
}

TEST_CASE("HTTP client terminateSession sends DELETE and clears state on success", "[transport][http][client]")
{
  std::vector<mcp_http::ServerRequest> observedRequests;

  auto headerState = std::make_shared<mcp_http::SharedHeaderState>();
  REQUIRE(headerState->captureFromInitializeResponse("session-to-terminate", "2025-11-25"));

  mcp_http::StreamableHttpClientOptions options = makeClientOptions();
  options.headerState = headerState;

  mcp_http::StreamableHttpClient client(std::move(options),
                                        [&observedRequests](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          observedRequests.push_back(request);

                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          return response;
                                        });

  // Verify we have an active session before termination
  REQUIRE(headerState->replayOnSubsequentRequests());
  REQUIRE(headerState->sessionId().has_value());

  // Terminate the session
  const bool result = client.terminateSession();
  REQUIRE(result);

  // Verify DELETE request was sent with MCP-Session-Id
  REQUIRE(observedRequests.size() == 1);
  REQUIRE(observedRequests.front().method == mcp_http::ServerRequestMethod::kDelete);
  REQUIRE(mcp_http::getHeader(observedRequests.front().headers, mcp_http::kHeaderMcpSessionId) == std::optional<std::string> {"session-to-terminate"});

  // Verify session state was cleared
  REQUIRE_FALSE(headerState->replayOnSubsequentRequests());
  REQUIRE_FALSE(headerState->sessionId().has_value());
}

TEST_CASE("HTTP client terminateSession handles HTTP 405 gracefully", "[transport][http][client]")
{
  std::vector<mcp_http::ServerRequest> observedRequests;

  auto headerState = std::make_shared<mcp_http::SharedHeaderState>();
  REQUIRE(headerState->captureFromInitializeResponse("session-405", "2025-11-25"));

  mcp_http::StreamableHttpClientOptions options = makeClientOptions();
  options.headerState = headerState;

  mcp_http::StreamableHttpClient client(std::move(options),
                                        [&observedRequests](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          observedRequests.push_back(request);

                                          mcp_http::ServerResponse response;
                                          response.statusCode = 405;  // Method Not Allowed
                                          return response;
                                        });

  // Verify we have an active session before termination
  REQUIRE(headerState->replayOnSubsequentRequests());

  // Terminate should return false for 405 but not throw
  const bool result = client.terminateSession();
  REQUIRE_FALSE(result);

  // Verify DELETE request was sent
  REQUIRE(observedRequests.size() == 1);
  REQUIRE(observedRequests.front().method == mcp_http::ServerRequestMethod::kDelete);

  // Session state should NOT be cleared when server returns 405
  // (server may not support DELETE, but session is still valid)
  REQUIRE(headerState->replayOnSubsequentRequests());
}

TEST_CASE("HTTP client handles HTTP 400 Bad Request for missing MCP-Session-Id", "[transport][http][client]")
{
  mcp_http::StreamableHttpClient client(makeClientOptions(),
                                        [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                        {
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 400;
                                          response.body = "Missing required MCP-Session-Id header";
                                          return response;
                                        });

  requireExceptionContains([&client]() -> void { static_cast<void>(client.send(makeRequest(200, "tools/list"))); }, {"400", "Missing required MCP-Session-Id"});
}

TEST_CASE("HTTP client openListenStream clears session state on HTTP 404", "[transport][http][client]")
{
  std::vector<mcp_http::ServerRequest> observedRequests;

  auto headerState = std::make_shared<mcp_http::SharedHeaderState>();
  REQUIRE(headerState->captureFromInitializeResponse("listen-session", "2025-11-25"));

  mcp_http::StreamableHttpClientOptions options = makeClientOptions();
  options.headerState = headerState;

  mcp_http::StreamableHttpClient client(std::move(options),
                                        [&observedRequests](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          observedRequests.push_back(request);

                                          mcp_http::ServerResponse response;
                                          response.statusCode = 404;
                                          return response;
                                        });

  // Open listen stream should return 404
  const auto result = client.openListenStream();
  REQUIRE(result.statusCode == 404);
  REQUIRE_FALSE(result.streamOpen);

  // Verify session state was cleared
  REQUIRE_FALSE(headerState->replayOnSubsequentRequests());
}

TEST_CASE("HTTP client pollListenStream clears session state on HTTP 404", "[transport][http][client]")
{
  // Test using a custom executor that simulates an active listen stream and returns 404 on poll
  auto headerState = std::make_shared<mcp_http::SharedHeaderState>();
  REQUIRE(headerState->captureFromInitializeResponse("poll-session", "2025-11-25"));

  mcp_http::StreamableHttpClientOptions options = makeClientOptions();
  options.headerState = headerState;

  // Track whether we've returned the initial 200 response (simulating openListenStream succeeded)
  bool initialOpenDone = false;

  mcp_http::StreamableHttpClient client(std::move(options),
                                        [&initialOpenDone, &headerState](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          mcp_http::ServerResponse response;

                                          // First request (openListenStream) returns 200 with SSE
                                          if (!initialOpenDone && request.method == mcp_http::ServerRequestMethod::kGet)
                                          {
                                            initialOpenDone = true;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            // Return valid SSE data with retry to keep stream open
                                            mcp::http::sse::Event event;
                                            event.retryMilliseconds = 5000;
                                            response.body = mcp::http::sse::encodeEvents({event});
                                            return response;
                                          }

                                          // Subsequent GET request (poll) returns 404
                                          response.statusCode = 404;
                                          return response;
                                        });

  // Open listen stream - should succeed
  const auto opened = client.openListenStream();
  REQUIRE(opened.statusCode == 200);
  REQUIRE(opened.streamOpen);
  REQUIRE(headerState->replayOnSubsequentRequests());

  // Poll the listen stream - should return 404 and clear session state
  const auto polled = client.pollListenStream();
  REQUIRE(polled.statusCode == 404);
  REQUIRE_FALSE(polled.streamOpen);

  // Verify session state was cleared after 404
  REQUIRE_FALSE(headerState->replayOnSubsequentRequests());
}

TEST_CASE("HTTP client supports concurrent send and pollListenStream", "[transport][http][client][thread-safe]")
{
  constexpr std::size_t kSendCount = 20;
  constexpr std::size_t kPollCount = 20;
  constexpr std::chrono::milliseconds kMaxWaitTime {5000};

  LocalHttpServerFixture fixture;
  fixture.server.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.useSse = true;
      result.closeSseConnection = true;
      result.retryMilliseconds = 10;
      return result;
    });

  std::atomic<std::size_t> sendSuccessCount {0};
  std::atomic<std::size_t> pollSuccessCount {0};

  mcp_http::StreamableHttpClientOptions options = makeClientOptions();
  options.defaultRetryMilliseconds = 10;
  options.waitBeforeReconnect = [](std::uint32_t) {};

  mcp_http::StreamableHttpClient client(std::move(options), [&fixture](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return fixture.execute(request); });

  auto startTime = std::chrono::steady_clock::now();

  std::thread sendThread(
    [&client, &sendSuccessCount, &startTime, &kSendCount]()
    {
      for (std::size_t i = 0; i < kSendCount; ++i)
      {
        try
        {
          const auto notification = makeNotification("test/notify");
          const auto result = client.send(notification);
          if (result.statusCode == 202)
          {
            sendSuccessCount.fetch_add(1, std::memory_order_relaxed);
          }
        }
        catch (...)
        {
        }
      }
    });

  auto pollThreadFunc = [&client, &pollSuccessCount, &startTime, &kPollCount, &kMaxWaitTime]() -> void
  {
    try
    {
      const auto opened = client.openListenStream();
      if (!opened.streamOpen)
      {
        return;
      }

      for (std::size_t i = 0; i < kPollCount; ++i)
      {
        try
        {
          const auto pollResult = client.pollListenStream();
          if (pollResult.statusCode == 200)
          {
            pollSuccessCount.fetch_add(1, std::memory_order_relaxed);
          }

          if (!pollResult.streamOpen)
          {
            break;
          }
        }
        catch (...)
        {
        }
      }
    }
    catch (...)
    {
    }
  };

  std::thread pollThread(pollThreadFunc);

  sendThread.join();
  pollThread.join();

  auto elapsed = std::chrono::steady_clock::now() - startTime;

  REQUIRE(elapsed < kMaxWaitTime);
  REQUIRE(sendSuccessCount.load() > 0);
  REQUIRE(pollSuccessCount.load() > 0);
}

TEST_CASE("HTTP client concurrent JSON POST calls overlap with executor gates", "[transport][http][client][thread-safe]")
{
  auto gate = std::make_shared<OverlapGate>();

  mcp_http::StreamableHttpClientOptions options = makeClientOptions();
  options.serializeExecutorCalls = false;

  mcp_http::StreamableHttpClient client(std::move(options),
                                        [gate](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                        {
                                          // Track executor overlap
                                          const std::size_t current = gate->currentConcurrent.fetch_add(1) + 1;
                                          std::size_t expected = gate->maxConcurrent.load();
                                          while (current > expected && !gate->maxConcurrent.compare_exchange_weak(expected, current))
                                          {
                                            expected = gate->maxConcurrent.load();
                                          }

                                          if (!gate->firstThreadArrived.exchange(true))
                                          {
                                            // First thread: signal and wait for the second thread to enter
                                            gate->threadAEntered.set_value();
                                            gate->threadBReady.wait();
                                          }
                                          else
                                          {
                                            // Second thread: first signal is already set, signal and proceed
                                            gate->threadAReady.wait();
                                            gate->threadBEntered.set_value();
                                          }

                                          gate->currentConcurrent.fetch_sub(1);

                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                                          response.body = mcp::jsonrpc::serializeMessage(makeSuccessResponse(101));
                                          return response;
                                        });

  std::thread threadA(
    [&client]()
    {
      const auto result = client.send(makeRequest(101, "tools/list"));
      REQUIRE(result.statusCode == 200);
      REQUIRE(result.response.has_value());
    });

  std::thread threadB(
    [&client]()
    {
      const auto result = client.send(makeRequest(102, "tools/call"));
      REQUIRE(result.statusCode == 200);
      REQUIRE(result.response.has_value());
    });

  threadA.join();
  threadB.join();

  // Verify that both threads were in the executor simultaneously
  REQUIRE(gate->maxConcurrent.load() >= 2);
}

TEST_CASE("HTTP client concurrent notification POST calls overlap with executor gates", "[transport][http][client][thread-safe]")
{
  auto gate = std::make_shared<OverlapGate>();

  mcp_http::StreamableHttpClientOptions options = makeClientOptions();
  options.serializeExecutorCalls = false;

  mcp_http::StreamableHttpClient client(std::move(options),
                                        [gate](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                        {
                                          const std::size_t current = gate->currentConcurrent.fetch_add(1) + 1;
                                          std::size_t expected = gate->maxConcurrent.load();
                                          while (current > expected && !gate->maxConcurrent.compare_exchange_weak(expected, current))
                                          {
                                            expected = gate->maxConcurrent.load();
                                          }

                                          if (!gate->firstThreadArrived.exchange(true))
                                          {
                                            gate->threadAEntered.set_value();
                                            gate->threadBReady.wait();
                                          }
                                          else
                                          {
                                            gate->threadAReady.wait();
                                            gate->threadBEntered.set_value();
                                          }

                                          gate->currentConcurrent.fetch_sub(1);

                                          // Notification path: HTTP 202 Accepted
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 202;
                                          return response;
                                        });

  std::thread threadA(
    [&client]()
    {
      const auto result = client.send(makeNotification("test/threadA"));
      REQUIRE(result.statusCode == 202);
    });

  std::thread threadB(
    [&client]()
    {
      const auto result = client.send(makeNotification("test/threadB"));
      REQUIRE(result.statusCode == 202);
    });

  threadA.join();
  threadB.join();

  REQUIRE(gate->maxConcurrent.load() >= 2);
}

TEST_CASE("HTTP client concurrent POST reduces wall-clock latency vs sequential", "[transport][http][client][thread-safe]")
{
  constexpr std::chrono::milliseconds kExecutorDelay {500};
  // Relaxed threshold to tolerate CI environments with limited concurrency.
  // With 500ms delay, sequential = ~1000ms. Even minimal overlap on a
  // single-core VM should still satisfy 95%.
  constexpr double kConcurrencyThreshold = 0.95;

  auto makeDelayedExecutor = [](std::chrono::milliseconds delay) -> mcp_http::StreamableHttpClient::RequestExecutor
  {
    return [delay](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
    {
      std::this_thread::sleep_for(delay);
      mcp_http::ServerResponse response;
      response.statusCode = 202;
      return response;
    };
  };

  // Sequential baseline: serializeExecutorCalls = true (default)
  mcp_http::StreamableHttpClientOptions sequentialOptions = makeClientOptions();
  sequentialOptions.serializeExecutorCalls = true;
  mcp_http::StreamableHttpClient sequentialClient(std::move(sequentialOptions), makeDelayedExecutor(kExecutorDelay));

  const auto t0 = std::chrono::steady_clock::now();
  static_cast<void>(sequentialClient.send(makeNotification("test/seqA")));
  static_cast<void>(sequentialClient.send(makeNotification("test/seqB")));
  const auto tSequential = std::chrono::steady_clock::now() - t0;

  // Concurrent variant: serializeExecutorCalls = false
  mcp_http::StreamableHttpClientOptions concurrentOptions = makeClientOptions();
  concurrentOptions.serializeExecutorCalls = false;
  mcp_http::StreamableHttpClient concurrentClient(std::move(concurrentOptions), makeDelayedExecutor(kExecutorDelay));

  const auto t1 = std::chrono::steady_clock::now();
  std::thread concA([&concurrentClient]() { static_cast<void>(concurrentClient.send(makeNotification("test/concA"))); });
  std::thread concB([&concurrentClient]() { static_cast<void>(concurrentClient.send(makeNotification("test/concB"))); });
  concA.join();
  concB.join();
  const auto tConcurrent = std::chrono::steady_clock::now() - t1;

  // Concurrent should be faster than sequential (even if only slightly on contended CI)
  REQUIRE(tConcurrent.count() < tSequential.count() * kConcurrencyThreshold);
}

TEST_CASE("HTTP client backward compatible with serializeExecutorCalls=true", "[transport][http][client]")
{
  std::atomic<std::size_t> executorCallCount {0};

  mcp_http::StreamableHttpClientOptions options = makeClientOptions();

  // serializeExecutorCalls defaults to true - verify default preserves backward compatibility
  mcp_http::StreamableHttpClient client(std::move(options),
                                        [&executorCallCount](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                        {
                                          executorCallCount.fetch_add(1);
                                          // Small delay to expose serialization ordering
                                          std::this_thread::sleep_for(std::chrono::milliseconds(50));
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 202;
                                          return response;
                                        });

  std::thread threadA(
    [&client]()
    {
      const auto result = client.send(makeNotification("test/threadA"));
      REQUIRE(result.statusCode == 202);
    });

  std::thread threadB(
    [&client]()
    {
      const auto result = client.send(makeNotification("test/threadB"));
      REQUIRE(result.statusCode == 202);
    });

  threadA.join();
  threadB.join();

  // Both executor calls completed successfully
  REQUIRE(executorCallCount.load() == 2);
}

TEST_CASE("Non-live complete SSE response still flushes a final unterminated event", "[transport][http][client][F1-P-409]")
{
  SECTION("single unterminated final response")
  {
    mcp_http::StreamableHttpClient client(makeClientOptions(),
                                          [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                          {
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            response.body = "data: " + mcp::jsonrpc::serializeMessage(makeSuccessResponse(77));
                                            return response;
                                          });

    const mcp_http::StreamableHttpSendResult result = client.send(makeRequest(77, "tools/list"));
    REQUIRE(result.response.has_value());
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*result.response));
    REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(*result.response).id == mcp::jsonrpc::RequestId {std::int64_t {77}});
    REQUIRE(result.messages.empty());
  }

  SECTION("complete notification followed by unterminated final response")
  {
    mcp_http::StreamableHttpClient client(makeClientOptions(),
                                          [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                          {
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            response.body = "data: " + mcp::jsonrpc::serializeMessage(makeNotification("notifications/tools/list_changed")) + "\n\n"
                                              + "data: " + mcp::jsonrpc::serializeMessage(makeSuccessResponse(78)) + "\n";
                                            return response;
                                          });

    const mcp_http::StreamableHttpSendResult result = client.send(makeRequest(78, "tools/list"));
    REQUIRE(result.response.has_value());
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*result.response));
    REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(*result.response).id == mcp::jsonrpc::RequestId {std::int64_t {78}});
    REQUIRE(result.messages.size() == 1);
    REQUIRE(isNotificationMethod(result.messages.front(), "notifications/tools/list_changed"));
  }
}

namespace
{

namespace asio = boost::asio;

constexpr std::chrono::seconds kR2WaitBound {5};
constexpr std::string_view kR2TerminationError = "SSE stream terminated before delivering the JSON-RPC response.";

class R2Signal
{
public:
  auto set() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      signalled_ = true;
    }
    cv_.notify_all();
  }

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit = kR2WaitBound) -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, limit, [this]() -> bool { return signalled_; });
  }

private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool signalled_ = false;
};

class R2ScopeExit
{
public:
  explicit R2ScopeExit(std::function<void()> onExit)
    : onExit_(std::move(onExit))
  {
  }

  ~R2ScopeExit()
  {
    if (onExit_)
    {
      try
      {
        onExit_();
      }
      catch (...)
      {
      }
    }
  }

  R2ScopeExit(const R2ScopeExit &) = delete;
  R2ScopeExit(R2ScopeExit &&) = delete;
  auto operator=(const R2ScopeExit &) -> R2ScopeExit & = delete;
  auto operator=(R2ScopeExit &&) -> R2ScopeExit & = delete;

private:
  std::function<void()> onExit_;
};

/// Raw TCP server on 127.0.0.1:0 that accepts connections, reads incoming HTTP
/// request bytes (signalling when the first request headers arrive), and never
/// writes a single response byte until closed.
class SilentHeaderTcpServer
{
public:
  SilentHeaderTcpServer()
    : acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0))
    , port_(acceptor_.local_endpoint().port())
  {
    work_.emplace(io_.get_executor());
    startAccept();
    worker_ = std::thread([this]() -> void { io_.run(); });
  }

  ~SilentHeaderTcpServer() { stop(); }

  SilentHeaderTcpServer(const SilentHeaderTcpServer &) = delete;
  SilentHeaderTcpServer(SilentHeaderTcpServer &&) = delete;
  auto operator=(const SilentHeaderTcpServer &) -> SilentHeaderTcpServer & = delete;
  auto operator=(SilentHeaderTcpServer &&) -> SilentHeaderTcpServer & = delete;

  [[nodiscard]] auto endpointUrl() const -> std::string { return "http://127.0.0.1:" + std::to_string(port_) + "/mcp"; }

  [[nodiscard]] auto waitForRequestHeaders(std::chrono::milliseconds limit = kR2WaitBound) -> bool { return headersReceived_.waitFor(limit); }

  auto closeConnections() -> void
  {
    asio::post(io_,
               [this]() -> void
               {
                 for (const std::shared_ptr<Conn> &conn : connections_)
                 {
                   boost::system::error_code ignored;
                   conn->socket.close(ignored);
                 }
                 connections_.clear();
               });
  }

  auto stop() -> void
  {
    if (stopped_.exchange(true))
    {
      return;
    }
    asio::post(io_,
               [this]() -> void
               {
                 boost::system::error_code ignored;
                 acceptor_.close(ignored);
                 for (const std::shared_ptr<Conn> &conn : connections_)
                 {
                   conn->socket.close(ignored);
                 }
                 connections_.clear();
                 work_.reset();
               });
    if (worker_.joinable())
    {
      worker_.join();
    }
  }

private:
  struct Conn
  {
    explicit Conn(asio::io_context &io)
      : socket(io)
    {
    }

    asio::ip::tcp::socket socket;
    std::array<char, 4096> scratch {};
    std::string received;
  };

  auto startAccept() -> void
  {
    auto conn = std::make_shared<Conn>(io_);
    acceptor_.async_accept(conn->socket,
                           [this, conn](const boost::system::error_code &error) -> void
                           {
                             if (error)
                             {
                               return;
                             }
                             connections_.push_back(conn);
                             startRead(conn);
                             startAccept();
                           });
  }

  auto startRead(const std::shared_ptr<Conn> &conn) -> void
  {
    conn->socket.async_read_some(asio::buffer(conn->scratch),
                                 [this, conn](const boost::system::error_code &error, std::size_t bytes) -> void
                                 {
                                   if (error)
                                   {
                                     return;
                                   }
                                   conn->received.append(conn->scratch.data(), bytes);
                                   if (conn->received.find("\r\n\r\n") != std::string::npos)
                                   {
                                     headersReceived_.set();
                                   }
                                   startRead(conn);
                                 });
  }

  asio::io_context io_ {1};
  std::optional<asio::executor_work_guard<asio::io_context::executor_type>> work_;
  asio::ip::tcp::acceptor acceptor_;
  std::uint16_t port_ = 0;
  std::vector<std::shared_ptr<Conn>> connections_;
  R2Signal headersReceived_;
  std::atomic<bool> stopped_ {false};
  std::thread worker_;
};

auto makeModernRequestWithId(mcp::jsonrpc::RequestId id, std::string method) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Request request;
  request.id = std::move(id);
  request.method = std::move(method);
  request.params = mcp::jsonrpc::JsonValue::object();
  if (request.method == "subscriptions/listen")
  {
    (*request.params)["notifications"] = mcp::jsonrpc::JsonValue::object();
  }
  (*request.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"]["io.modelcontextprotocol/protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20260728);
  (*request.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"] = mcp::jsonrpc::JsonValue::object();
  return mcp::jsonrpc::Message {std::move(request)};
}

auto makeModernClientOptions(std::string endpointUrl) -> mcp_http::StreamableHttpClientOptions
{
  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = std::move(endpointUrl);
  options.enableLegacyHttpSseFallback = false;
  options.enableGetListen = false;
  options.headerState->setProtocolVersion(mcp::sdk::kProtocolVersion20260728);
  return options;
}

}  // namespace

TEST_CASE("StreamableHttpClient::closeRequestStream unblocks send blocked before response headers arrive", "[transport][http][client][F1-P-641]")
{
  SilentHeaderTcpServer silentServer;
  mcp_http::HttpClientOptions httpOptions;
  httpOptions.endpointUrl = silentServer.endpointUrl();
  httpOptions.requestTimeout = std::chrono::seconds {30};
  const mcp_http::HttpClientRuntime httpClient(std::move(httpOptions));

  const auto respondDirectly = std::make_shared<std::atomic<bool>>(false);
  const auto executorCalls = std::make_shared<std::atomic<std::size_t>>(0);
  mcp_http::StreamableHttpClient client(makeModernClientOptions(silentServer.endpointUrl()),
                                        [&httpClient, respondDirectly, executorCalls](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          executorCalls->fetch_add(1);
                                          if (respondDirectly->load())
                                          {
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                                            response.body = mcp::jsonrpc::serializeMessage(makeSuccessResponse(701));
                                            return response;
                                          }
                                          return httpClient.execute(request);
                                        });

  const auto done = std::make_shared<R2Signal>();
  const auto capturedError = std::make_shared<std::exception_ptr>();
  std::thread sender(
    [&client, done, capturedError]() -> void
    {
      try
      {
        static_cast<void>(client.send(makeModernRequestWithId(std::int64_t {701}, "subscriptions/listen")));
      }
      catch (...)
      {
        *capturedError = std::current_exception();
      }
      done->set();
    });
  const R2ScopeExit joinSender(
    [&sender, &silentServer, &client]() -> void
    {
      client.closeLiveStreams();
      silentServer.closeConnections();
      if (sender.joinable())
      {
        sender.join();
      }
    });

  REQUIRE(silentServer.waitForRequestHeaders());
  REQUIRE(client.closeRequestStream(mcp::jsonrpc::RequestId {std::int64_t {701}}));
  REQUIRE(done->waitFor(kR2WaitBound));
  sender.join();

  REQUIRE(*capturedError != nullptr);
  try
  {
    std::rethrow_exception(*capturedError);
  }
  catch (const std::runtime_error &error)
  {
    REQUIRE(std::string_view(error.what()) == kR2TerminationError);
  }

  // No remembered id entry was left behind: reusing id 701 executes normally.
  respondDirectly->store(true);
  const mcp_http::StreamableHttpSendResult reused = client.send(makeModernRequestWithId(std::int64_t {701}, "tools/list"));
  REQUIRE(executorCalls->load() == 2);
  REQUIRE(reused.response.has_value());
}

TEST_CASE("closeLiveStreams and StreamableHttpClientTransport::stop unblock send before response headers arrive", "[transport][http][client][F1-P-642]")
{
  SECTION("StreamableHttpClient::closeLiveStreams")
  {
    SilentHeaderTcpServer silentServer;
    mcp_http::HttpClientOptions httpOptions;
    httpOptions.endpointUrl = silentServer.endpointUrl();
    httpOptions.requestTimeout = std::chrono::seconds {30};
    const mcp_http::HttpClientRuntime httpClient(std::move(httpOptions));

    mcp_http::StreamableHttpClient client(makeModernClientOptions(silentServer.endpointUrl()),
                                          [&httpClient](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return httpClient.execute(request); });

    const auto done = std::make_shared<R2Signal>();
    const auto capturedError = std::make_shared<std::exception_ptr>();
    std::thread sender(
      [&client, done, capturedError]() -> void
      {
        try
        {
          static_cast<void>(client.send(makeModernRequestWithId(std::int64_t {702}, "subscriptions/listen")));
        }
        catch (...)
        {
          *capturedError = std::current_exception();
        }
        done->set();
      });
    const R2ScopeExit joinSender(
      [&sender, &silentServer, &client]() -> void
      {
        client.closeLiveStreams();
        silentServer.closeConnections();
        if (sender.joinable())
        {
          sender.join();
        }
      });

    REQUIRE(silentServer.waitForRequestHeaders());
    client.closeLiveStreams();
    REQUIRE(done->waitFor(kR2WaitBound));
    sender.join();

    REQUIRE(*capturedError != nullptr);
    try
    {
      std::rethrow_exception(*capturedError);
    }
    catch (const std::runtime_error &error)
    {
      REQUIRE(std::string_view(error.what()) == kR2TerminationError);
    }
  }

  SECTION("StreamableHttpClientTransport::stop")
  {
    SilentHeaderTcpServer silentServer;
    mcp_http::HttpClientOptions httpOptions;
    httpOptions.endpointUrl = silentServer.endpointUrl();
    httpOptions.requestTimeout = std::chrono::seconds {30};
    const auto httpClient = std::make_shared<mcp_http::HttpClientRuntime>(std::move(httpOptions));

    auto transport = mcp::transport::makeStreamableHttpClientTransport(
      makeModernClientOptions(silentServer.endpointUrl()),
      [httpClient](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return httpClient->execute(request); },
      [](const mcp::jsonrpc::Message &) -> void {});
    transport->start();

    const auto done = std::make_shared<R2Signal>();
    const auto capturedError = std::make_shared<std::exception_ptr>();
    std::thread sender(
      [transport, done, capturedError]() -> void
      {
        try
        {
          transport->send(makeModernRequestWithId(std::int64_t {703}, "subscriptions/listen"));
        }
        catch (...)
        {
          *capturedError = std::current_exception();
        }
        done->set();
      });
    const R2ScopeExit joinSender(
      [&sender, &silentServer, transport]() -> void
      {
        transport->stop();
        silentServer.closeConnections();
        if (sender.joinable())
        {
          sender.join();
        }
      });

    REQUIRE(silentServer.waitForRequestHeaders());
    transport->stop();
    REQUIRE(done->waitFor(kR2WaitBound));
    sender.join();

    REQUIRE(*capturedError != nullptr);
  }
}

TEST_CASE("Pre-header cancellation isolates sibling requests and legacy closeRequestStream aborts nothing", "[transport][http][client][F1-N-643]")
{
  SECTION("cancelling request A does not abort concurrent request B")
  {
    SilentHeaderTcpServer silentServer;
    mcp_http::HttpClientOptions httpOptions;
    httpOptions.endpointUrl = silentServer.endpointUrl();
    httpOptions.requestTimeout = std::chrono::seconds {30};
    const mcp_http::HttpClientRuntime httpClient(std::move(httpOptions));

    mcp_http::StreamableHttpClientOptions options = makeModernClientOptions(silentServer.endpointUrl());
    options.serializeExecutorCalls = false;

    const auto secondEntered = std::make_shared<R2Signal>();
    const auto releaseSecond = std::make_shared<R2Signal>();
    mcp_http::StreamableHttpClient client(std::move(options),
                                          [&httpClient, secondEntered, releaseSecond](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                          {
                                            const mcp::jsonrpc::Message parsed = mcp::jsonrpc::parseMessage(request.body);
                                            const auto id = std::get<std::int64_t>(std::get<mcp::jsonrpc::Request>(parsed).id);
                                            if (id == 711)
                                            {
                                              return httpClient.execute(request);
                                            }

                                            secondEntered->set();
                                            static_cast<void>(releaseSecond->waitFor(kR2WaitBound));
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                                            response.body = mcp::jsonrpc::serializeMessage(makeSuccessResponse(712));
                                            return response;
                                          });

    const auto doneA = std::make_shared<R2Signal>();
    const auto errA = std::make_shared<std::exception_ptr>();
    const auto doneB = std::make_shared<R2Signal>();
    const auto errB = std::make_shared<std::exception_ptr>();
    const auto resultB = std::make_shared<mcp_http::StreamableHttpSendResult>();

    std::thread threadA(
      [&client, doneA, errA]() -> void
      {
        try
        {
          static_cast<void>(client.send(makeModernRequestWithId(std::int64_t {711}, "subscriptions/listen")));
        }
        catch (...)
        {
          *errA = std::current_exception();
        }
        doneA->set();
      });
    std::thread threadB(
      [&client, doneB, errB, resultB]() -> void
      {
        try
        {
          *resultB = client.send(makeModernRequestWithId(std::int64_t {712}, "tools/list"));
        }
        catch (...)
        {
          *errB = std::current_exception();
        }
        doneB->set();
      });
    const R2ScopeExit cleanup(
      [&threadA, &threadB, &client, &silentServer, releaseSecond]() -> void
      {
        releaseSecond->set();
        client.closeLiveStreams();
        silentServer.closeConnections();
        if (threadA.joinable())
        {
          threadA.join();
        }
        if (threadB.joinable())
        {
          threadB.join();
        }
      });

    REQUIRE(silentServer.waitForRequestHeaders());
    REQUIRE(secondEntered->waitFor());
    REQUIRE(client.closeRequestStream(mcp::jsonrpc::RequestId {std::int64_t {711}}));
    REQUIRE(doneA->waitFor());
    threadA.join();
    REQUIRE(*errA != nullptr);

    releaseSecond->set();
    REQUIRE(doneB->waitFor());
    threadB.join();
    REQUIRE(*errB == nullptr);
    REQUIRE(resultB->response.has_value());
  }

  SECTION("legacy closeRequestStream returns false and does not cancel an in-flight pre-header request")
  {
    const auto entered = std::make_shared<R2Signal>();
    const auto release = std::make_shared<R2Signal>();

    mcp_http::StreamableHttpClientOptions options;
    options.endpointUrl = "http://localhost/mcp";
    options.enableLegacyHttpSseFallback = false;
    options.enableGetListen = false;
    options.headerState->setProtocolVersion(mcp::sdk::kProtocolVersion20251125);

    mcp_http::StreamableHttpClient client(std::move(options),
                                          [entered, release](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                          {
                                            entered->set();
                                            static_cast<void>(release->waitFor(kR2WaitBound));
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                                            response.body = mcp::jsonrpc::serializeMessage(makeSuccessResponse(713));
                                            return response;
                                          });

    const auto done = std::make_shared<R2Signal>();
    const auto err = std::make_shared<std::exception_ptr>();
    const auto result = std::make_shared<mcp_http::StreamableHttpSendResult>();
    std::thread sender(
      [&client, done, err, result]() -> void
      {
        try
        {
          *result = client.send(makeRequest(713, "tools/list"));
        }
        catch (...)
        {
          *err = std::current_exception();
        }
        done->set();
      });
    const R2ScopeExit cleanup(
      [&sender, release]() -> void
      {
        release->set();
        if (sender.joinable())
        {
          sender.join();
        }
      });

    REQUIRE(entered->waitFor());
    REQUIRE_FALSE(client.closeRequestStream(mcp::jsonrpc::RequestId {std::int64_t {713}}));
    release->set();
    REQUIRE(done->waitFor());
    sender.join();
    REQUIRE(*err == nullptr);
    REQUIRE(result->response.has_value());
  }
}

TEST_CASE("Late closeRequestStream after send completes does not cancel a subsequent request reusing the id", "[transport][http][client][F1-N-644]")
{
  const auto executorCalls = std::make_shared<std::atomic<std::size_t>>(0);
  mcp_http::StreamableHttpClient client(makeModernClientOptions("http://localhost/mcp"),
                                        [executorCalls](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          executorCalls->fetch_add(1);
                                          const mcp::jsonrpc::Message parsed = mcp::jsonrpc::parseMessage(request.body);
                                          const mcp::jsonrpc::RequestId id = std::get<mcp::jsonrpc::Request>(parsed).id;
                                          mcp::jsonrpc::SuccessResponse success;
                                          success.id = id;
                                          success.result = mcp::jsonrpc::JsonValue::object();
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                                          response.body = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {std::move(success)});
                                          return response;
                                        });

  SECTION("integer request id")
  {
    const mcp::jsonrpc::RequestId id {std::int64_t {801}};
    const mcp_http::StreamableHttpSendResult first = client.send(makeModernRequestWithId(id, "tools/list"));
    REQUIRE(first.response.has_value());
    REQUIRE(executorCalls->load() == 1);

    // Racing cancel arrives after first send() already completed and erased its lease.
    REQUIRE(client.closeRequestStream(id));

    // A subsequent request reusing id 801 must NOT be aborted.
    const mcp_http::StreamableHttpSendResult second = client.send(makeModernRequestWithId(id, "tools/list"));
    REQUIRE(executorCalls->load() == 2);
    REQUIRE(second.response.has_value());
  }

  SECTION("string request id")
  {
    const mcp::jsonrpc::RequestId id {std::string("req-reuse-802")};
    const mcp_http::StreamableHttpSendResult first = client.send(makeModernRequestWithId(id, "tools/list"));
    REQUIRE(first.response.has_value());
    REQUIRE(executorCalls->load() == 1);

    REQUIRE(client.closeRequestStream(id));
    REQUIRE(client.closeRequestStream(id));

    const mcp_http::StreamableHttpSendResult second = client.send(makeModernRequestWithId(id, "tools/list"));
    REQUIRE(executorCalls->load() == 2);
    REQUIRE(second.response.has_value());
  }
}

TEST_CASE("closeLiveStreams and transport stop clear unconsumed early-cancelled request ids", "[transport][http][client][F1-N-645]")
{
  SECTION("StreamableHttpClient::closeLiveStreams clears pending early-cancel ids")
  {
    const auto executorCalls = std::make_shared<std::atomic<std::size_t>>(0);
    mcp_http::StreamableHttpClient client(makeModernClientOptions("http://localhost/mcp"),
                                          [executorCalls](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                          {
                                            executorCalls->fetch_add(1);
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                                            response.body = mcp::jsonrpc::serializeMessage(makeSuccessResponse(1));
                                            return response;
                                          });

    REQUIRE(client.closeRequestStream(mcp::jsonrpc::RequestId {std::int64_t {1}}));
    client.closeLiveStreams();

    const mcp_http::StreamableHttpSendResult result = client.send(makeModernRequestWithId(std::int64_t {1}, "tools/list"));
    REQUIRE(executorCalls->load() == 1);
    REQUIRE(result.response.has_value());
  }

  SECTION("StreamableHttpClientTransport::stop clears stranded early-cancel ids across restart")
  {
    const auto executorCalls = std::make_shared<std::atomic<std::size_t>>(0);
    const auto inboundCount = std::make_shared<std::atomic<std::size_t>>(0);
    auto transport = mcp::transport::makeStreamableHttpClientTransport(
      makeModernClientOptions("http://localhost/mcp"),
      [executorCalls](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
      {
        executorCalls->fetch_add(1);
        mcp_http::ServerResponse response;
        response.statusCode = 200;
        mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
        response.body = mcp::jsonrpc::serializeMessage(makeSuccessResponse(1));
        return response;
      },
      [inboundCount](const mcp::jsonrpc::Message &) -> void { inboundCount->fetch_add(1); });

    transport->start();
    REQUIRE(transport->closeRequestStream(mcp::jsonrpc::RequestId {std::int64_t {1}}));
    transport->stop();

    // Restarting the transport (as with a fresh Client starting at nextRequestId_ = 1)
    // must not inherit stranded early-cancel ids from before stop().
    transport->start();
    transport->send(makeModernRequestWithId(std::int64_t {1}, "tools/list"));
    transport->stop();

    REQUIRE(executorCalls->load() == 1);
    REQUIRE(inboundCount->load() == 1);
  }
}

TEST_CASE("Live SSE stream ignores keep-alive comment lines past maxMessageSizeBytes without aborting", "[transport][http][client][F1-P-646]")
{
  const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
  const auto liveMessages = std::make_shared<std::vector<mcp::jsonrpc::Message>>();
  const auto liveMutex = std::make_shared<std::mutex>();

  mcp_http::StreamableHttpClientOptions options = makeModernClientOptions("http://localhost/mcp");
  options.limits.maxMessageSizeBytes = 256U;
  options.liveMessageHandler = [liveMessages, liveMutex](const mcp::jsonrpc::Message &msg) -> void
  {
    const std::scoped_lock lock(*liveMutex);
    liveMessages->push_back(msg);
  };

  mcp_http::StreamableHttpClient client(std::move(options),
                                        [channel](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                        {
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                          // Initial body carries repeated keep-alive comments with no blank line.
                                          for (int i = 0; i < 64; ++i)
                                          {
                                            response.body += ":\r\n";
                                          }
                                          mcp_http::SseStreamResponse sse;
                                          sse.live = channel;
                                          response.sse = std::move(sse);
                                          return response;
                                        });

  // Feed more keep-alive comments over the live tail (total >> 256 bytes), then a notification and response.
  std::thread feeder(
    [channel]() -> void
    {
      for (int i = 0; i < 120; ++i)
      {
        if (!channel->write(": keep-alive\r\n"))
        {
          return;
        }
      }
      static_cast<void>(channel->write("data: " + mcp::jsonrpc::serializeMessage(makeNotification("notifications/tools/list_changed")) + "\r\n\r\n"));
      static_cast<void>(channel->write("data: " + mcp::jsonrpc::serializeMessage(makeSuccessResponse(810)) + "\r\n\r\n"));
      channel->finish();
    });
  const R2ScopeExit joinFeeder(
    [&feeder, channel]() -> void
    {
      channel->close();
      if (feeder.joinable())
      {
        feeder.join();
      }
    });

  const mcp_http::StreamableHttpSendResult result = client.send(makeModernRequestWithId(std::int64_t {810}, "subscriptions/listen"));
  feeder.join();

  REQUIRE(result.response.has_value());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*result.response));
  const std::scoped_lock lock(*liveMutex);
  REQUIRE(liveMessages->size() == 1);
  REQUIRE(isNotificationMethod(liveMessages->at(0), "notifications/tools/list_changed"));
}

TEST_CASE("Live SSE stream handles split leading UTF-8 BOM and CR-only line endings", "[transport][http][client][F1-P-649]")
{
  const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
  const auto liveMessages = std::make_shared<std::vector<mcp::jsonrpc::Message>>();
  const auto liveMutex = std::make_shared<std::mutex>();

  mcp_http::StreamableHttpClientOptions options = makeModernClientOptions("http://localhost/mcp");
  options.liveMessageHandler = [liveMessages, liveMutex](const mcp::jsonrpc::Message &msg) -> void
  {
    const std::scoped_lock lock(*liveMutex);
    liveMessages->push_back(msg);
  };

  mcp_http::StreamableHttpClient client(std::move(options),
                                        [channel](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                        {
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                          // First 2 bytes of UTF-8 BOM arrive with headers; 3rd byte arrives on live tail.
                                          response.body = std::string("\xEF\xBB", 2);
                                          mcp_http::SseStreamResponse sse;
                                          sse.live = channel;
                                          response.sse = std::move(sse);
                                          return response;
                                        });

  const std::string ackJson = mcp::jsonrpc::serializeMessage(makeNotification("notifications/subscriptions/acknowledged"));
  const std::string respJson = mcp::jsonrpc::serializeMessage(makeSuccessResponse(811));
  std::thread feeder(
    [channel, ackJson, respJson]() -> void
    {
      static_cast<void>(channel->write(std::string("\xBF", 1) + "data: " + ackJson + "\r\r"));
      static_cast<void>(channel->write("data: " + respJson + "\r\r"));
      channel->finish();
    });
  const R2ScopeExit joinFeeder(
    [&feeder, channel]() -> void
    {
      channel->close();
      if (feeder.joinable())
      {
        feeder.join();
      }
    });

  const mcp_http::StreamableHttpSendResult result = client.send(makeModernRequestWithId(std::int64_t {811}, "subscriptions/listen"));
  feeder.join();

  REQUIRE(result.response.has_value());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*result.response));
  const std::scoped_lock lock(*liveMutex);
  REQUIRE(liveMessages->size() == 1);
  REQUIRE(isNotificationMethod(liveMessages->at(0), "notifications/subscriptions/acknowledged"));
}

TEST_CASE("Live SSE send records Last-Event-ID and responseStreamOpen matching non-live semantics", "[transport][http][client][F1-P-650]")
{
  SECTION("header-read priming id and live-tail response preserve lastEventId and responseStreamOpen=true")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    mcp_http::StreamableHttpClientOptions options = makeClientOptions();
    options.headerState->setProtocolVersion(mcp::sdk::kProtocolVersion20251125);

    mcp_http::StreamableHttpClient client(std::move(options),
                                          [channel](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                          {
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            response.body = "id: post-stream:1\nretry: 25\ndata:\n\n";
                                            mcp_http::SseStreamResponse sse;
                                            sse.live = channel;
                                            sse.terminateStream = false;
                                            response.sse = std::move(sse);
                                            return response;
                                          });

    std::thread feeder(
      [channel]() -> void
      {
        static_cast<void>(channel->write("id: post-stream:2\ndata: " + mcp::jsonrpc::serializeMessage(makeSuccessResponse(820)) + "\n\n"));
        channel->finish();
      });
    const R2ScopeExit joinFeeder(
      [&feeder, channel]() -> void
      {
        channel->close();
        if (feeder.joinable())
        {
          feeder.join();
        }
      });

    const mcp_http::StreamableHttpSendResult result = client.send(makeRequest(820, "tools/call"));
    feeder.join();

    REQUIRE(result.response.has_value());
    REQUIRE(result.lastEventId == std::optional<std::string> {"post-stream:2"});
    REQUIRE(result.responseStreamOpen);
  }

  SECTION("header-read response event with priming id respects terminateStream=true")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    channel->finish();
    mcp_http::StreamableHttpClientOptions options = makeClientOptions();
    options.headerState->setProtocolVersion(mcp::sdk::kProtocolVersion20251125);

    mcp_http::StreamableHttpClient client(std::move(options),
                                          [channel](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                          {
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            response.body = "id: post-stream:10\ndata:\n\ndata: " + mcp::jsonrpc::serializeMessage(makeSuccessResponse(821)) + "\n\n";
                                            mcp_http::SseStreamResponse sse;
                                            sse.live = channel;
                                            sse.terminateStream = true;
                                            response.sse = std::move(sse);
                                            return response;
                                          });

    const mcp_http::StreamableHttpSendResult result = client.send(makeRequest(821, "tools/call"));
    REQUIRE(result.response.has_value());
    REQUIRE(result.lastEventId == std::optional<std::string> {"post-stream:10"});
    REQUIRE_FALSE(result.responseStreamOpen);
  }
}

TEST_CASE("Pre-2026-07-28 live SSE send resumes via GET Last-Event-ID on clean EOF before final response", "[transport][http][client][F1-P-651]")
{
  const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
  std::vector<std::uint32_t> observedRetryDelays;
  const auto observedResumeIds = std::make_shared<std::vector<std::string>>();
  const auto deliveredLive = std::make_shared<std::vector<mcp::jsonrpc::Message>>();

  mcp_http::StreamableHttpClientOptions options = makeClientOptions(&observedRetryDelays);
  options.headerState->setProtocolVersion(mcp::sdk::kProtocolVersion20251125);
  options.liveMessageHandler = [deliveredLive](const mcp::jsonrpc::Message &msg) -> void { deliveredLive->push_back(msg); };

  mcp_http::StreamableHttpClient client(std::move(options),
                                        [channel, observedResumeIds](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                          if (request.method == mcp_http::ServerRequestMethod::kPost)
                                          {
                                            response.body = "id: resume-stream:1\nretry: 35\ndata:\n\n";
                                            mcp_http::SseStreamResponse sse;
                                            sse.live = channel;
                                            sse.terminateStream = false;
                                            response.sse = std::move(sse);
                                            return response;
                                          }

                                          const std::optional<std::string> lastEventId = mcp_http::getHeader(request.headers, mcp_http::kHeaderLastEventId);
                                          if (lastEventId.has_value())
                                          {
                                            observedResumeIds->push_back(*lastEventId);
                                          }
                                          response.body = "id: resume-stream:3\ndata: " + mcp::jsonrpc::serializeMessage(makeNotification("notifications/resources/list_changed"))
                                            + "\n\n" + "id: resume-stream:4\ndata: " + mcp::jsonrpc::serializeMessage(makeSuccessResponse(822)) + "\n\n";
                                          mcp_http::SseStreamResponse sse;
                                          sse.terminateStream = false;
                                          response.sse = std::move(sse);
                                          return response;
                                        });

  std::thread feeder(
    [channel]() -> void
    {
      static_cast<void>(channel->write("id: resume-stream:2\nretry: 45\ndata: " + mcp::jsonrpc::serializeMessage(makeNotification("notifications/tools/list_changed")) + "\n\n"));
      channel->finish();
    });
  const R2ScopeExit joinFeeder(
    [&feeder, channel]() -> void
    {
      channel->close();
      if (feeder.joinable())
      {
        feeder.join();
      }
    });

  const mcp_http::StreamableHttpSendResult result = client.send(makeRequest(822, "tools/call"));
  feeder.join();

  REQUIRE(result.response.has_value());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*result.response));
  REQUIRE(observedResumeIds->size() == 1);
  REQUIRE(observedResumeIds->at(0) == "resume-stream:2");
  REQUIRE(observedRetryDelays == std::vector<std::uint32_t> {45});
  REQUIRE(result.lastEventId == std::optional<std::string> {"resume-stream:4"});
  REQUIRE(result.responseStreamOpen);
  REQUIRE(deliveredLive->size() == 2);
  REQUIRE(isNotificationMethod(deliveredLive->at(0), "notifications/tools/list_changed"));
  REQUIRE(isNotificationMethod(deliveredLive->at(1), "notifications/resources/list_changed"));
}

TEST_CASE("Modern 2026-07-28 live SSE send never issues GET resume on EOF even after receiving event ids", "[transport][http][client][F1-N-652]")
{
  const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
  const auto getRequests = std::make_shared<std::atomic<std::size_t>>(0);
  channel->finish();

  mcp_http::StreamableHttpClient client(makeModernClientOptions("http://localhost/mcp"),
                                        [channel, getRequests](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          if (request.method == mcp_http::ServerRequestMethod::kGet)
                                          {
                                            getRequests->fetch_add(1);
                                          }
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                          response.body = "id: modern-1\nretry: 10\ndata:\n\n";
                                          mcp_http::SseStreamResponse sse;
                                          sse.live = channel;
                                          sse.terminateStream = false;
                                          response.sse = std::move(sse);
                                          return response;
                                        });

  REQUIRE_THROWS_WITH(client.send(makeModernRequestWithId(std::int64_t {823}, "subscriptions/listen")), Catch::Matchers::Equals(std::string(kR2TerminationError)));
  REQUIRE(getRequests->load() == 0);
}
TEST_CASE("StreamableHttpClient::closeRequestStream cancels a reused request id blocked before executor dispatch", "[transport][http][client][F1-P-872]")
{
  const auto executorCalls = std::make_shared<std::atomic<std::size_t>>(0);
  const auto blockProvider = std::make_shared<std::atomic<bool>>(false);
  const auto providerEntered = std::make_shared<R2Signal>();
  const auto releaseProvider = std::make_shared<R2Signal>();

  mcp_http::StreamableHttpClientOptions options = makeModernClientOptions("http://localhost/mcp");
  options.headerAnnotationProvider = [blockProvider, providerEntered, releaseProvider](const mcp::jsonrpc::Message &) -> mcp_http::HeaderList
  {
    if (blockProvider->load(std::memory_order_acquire))
    {
      providerEntered->set();
      static_cast<void>(releaseProvider->waitFor(kR2WaitBound));
    }
    return {};
  };

  mcp_http::StreamableHttpClient client(std::move(options),
                                        [executorCalls](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          executorCalls->fetch_add(1, std::memory_order_relaxed);
                                          const mcp::jsonrpc::Message parsed = mcp::jsonrpc::parseMessage(request.body);
                                          const mcp::jsonrpc::RequestId id = std::get<mcp::jsonrpc::Request>(parsed).id;
                                          mcp::jsonrpc::SuccessResponse success;
                                          success.id = id;
                                          success.result = mcp::jsonrpc::JsonValue::object();
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                                          response.body = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {std::move(success)});
                                          return response;
                                        });

  const mcp::jsonrpc::RequestId id {std::int64_t {872}};
  const mcp_http::StreamableHttpSendResult first = client.send(makeModernRequestWithId(id, "tools/list"));
  REQUIRE(first.response.has_value());
  REQUIRE(executorCalls->load(std::memory_order_relaxed) == 1U);

  SECTION("closeRequestStream cancels the second request reusing the completed id while blocked in headerAnnotationProvider")
  {
    blockProvider->store(true, std::memory_order_release);
    const auto done = std::make_shared<R2Signal>();
    const auto capturedError = std::make_shared<std::exception_ptr>();
    std::thread sender(
      [&client, id, done, capturedError]() -> void
      {
        try
        {
          static_cast<void>(client.send(makeModernRequestWithId(id, "tools/list")));
        }
        catch (...)
        {
          *capturedError = std::current_exception();
        }
        done->set();
      });
    const R2ScopeExit joinSender(
      [&sender, releaseProvider, &client]() -> void
      {
        releaseProvider->set();
        client.closeLiveStreams();
        if (sender.joinable())
        {
          sender.join();
        }
      });

    REQUIRE(providerEntered->waitFor(kR2WaitBound));
    REQUIRE(client.closeRequestStream(id));
    releaseProvider->set();

    REQUIRE(done->waitFor(kR2WaitBound));
    sender.join();

    REQUIRE(*capturedError != nullptr);
    REQUIRE(executorCalls->load(std::memory_order_relaxed) == 1U);
    try
    {
      std::rethrow_exception(*capturedError);
    }
    catch (const std::runtime_error &error)
    {
      REQUIRE(std::string_view(error.what()) == kR2TerminationError);
    }
  }

  SECTION("closeLiveStreams cancels the second request reusing the completed id while blocked in headerAnnotationProvider")
  {
    blockProvider->store(true, std::memory_order_release);
    const auto done = std::make_shared<R2Signal>();
    const auto capturedError = std::make_shared<std::exception_ptr>();
    std::thread sender(
      [&client, id, done, capturedError]() -> void
      {
        try
        {
          static_cast<void>(client.send(makeModernRequestWithId(id, "tools/list")));
        }
        catch (...)
        {
          *capturedError = std::current_exception();
        }
        done->set();
      });
    const R2ScopeExit joinSender(
      [&sender, releaseProvider, &client]() -> void
      {
        releaseProvider->set();
        client.closeLiveStreams();
        if (sender.joinable())
        {
          sender.join();
        }
      });

    REQUIRE(providerEntered->waitFor(kR2WaitBound));
    client.closeLiveStreams();
    releaseProvider->set();

    REQUIRE(done->waitFor(kR2WaitBound));
    sender.join();

    REQUIRE(*capturedError != nullptr);
    REQUIRE(executorCalls->load(std::memory_order_relaxed) == 1U);
    try
    {
      std::rethrow_exception(*capturedError);
    }
    catch (const std::runtime_error &error)
    {
      REQUIRE(std::string_view(error.what()) == kR2TerminationError);
    }
  }
}

TEST_CASE("Empty SSE id resets Last-Event-ID so client never emits empty Last-Event-ID header and ignores data-less endpoint block", "[transport][http][client][F1-N-874]")
{
  SECTION("legacy fallback ignores data-less endpoint block and latches following endpoint event")
  {
    mcp_http::StreamableHttpClientOptions options = makeClientOptions();
    options.endpointUrl = "http://localhost/mcp";
    options.enableLegacyHttpSseFallback = true;
    options.legacyFallbackPostPath = "/fallback-rpc";
    options.legacyFallbackSsePath = "/events";

    std::vector<mcp_http::ServerRequest> observed;
    mcp_http::StreamableHttpClient client(std::move(options),
                                          [&observed](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                          {
                                            observed.push_back(request);
                                            if (observed.size() == 1U)
                                            {
                                              mcp_http::ServerResponse notFound;
                                              notFound.statusCode = 404;
                                              return notFound;
                                            }
                                            if (observed.size() == 2U)
                                            {
                                              mcp_http::ServerResponse events;
                                              events.statusCode = 200;
                                              mcp_http::setHeader(events.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                              events.body = "event: endpoint\n\nevent: endpoint\ndata: /custom-rpc\n\n";
                                              return events;
                                            }
                                            mcp_http::ServerResponse ok;
                                            ok.statusCode = 200;
                                            mcp_http::setHeader(ok.headers, mcp_http::kHeaderContentType, "application/json");
                                            ok.body = mcp::jsonrpc::serializeMessage(makeSuccessResponse(874));
                                            return ok;
                                          });

    const mcp_http::StreamableHttpSendResult result = client.send(makeRequest(874, "initialize"));
    REQUIRE(result.response.has_value());
    REQUIRE(observed.size() == 3U);
    REQUIRE(observed[2].method == mcp_http::ServerRequestMethod::kPost);
    REQUIRE(observed[2].path == "/custom-rpc");
  }

  SECTION("GET listen stream poll after empty id omits Last-Event-ID header")
  {
    mcp_http::StreamableHttpClientOptions options = makeClientOptions();
    options.endpointUrl = "http://localhost/mcp";
    options.waitBeforeReconnect = [](std::uint32_t) -> void {};

    std::vector<std::optional<std::string>> seenLastEventIds;
    std::size_t calls = 0U;
    mcp_http::StreamableHttpClient client(std::move(options),
                                          [&seenLastEventIds, &calls](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                          {
                                            ++calls;
                                            seenLastEventIds.push_back(mcp_http::getHeader(request.headers, mcp_http::kHeaderLastEventId));
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            if (calls == 1U)
                                            {
                                              response.body = "id: listen-1\ndata:\n\n";
                                            }
                                            else if (calls == 2U)
                                            {
                                              response.body = "id\n\n";
                                            }
                                            else
                                            {
                                              response.body = "data:\n\n";
                                            }
                                            return response;
                                          });

    const auto opened = client.openListenStream();
    REQUIRE(opened.streamOpen);
    const auto firstPoll = client.pollListenStream();
    REQUIRE(firstPoll.streamOpen);
    const auto secondPoll = client.pollListenStream();
    REQUIRE(secondPoll.streamOpen);

    REQUIRE(seenLastEventIds.size() == 3U);
    REQUIRE_FALSE(seenLastEventIds[0].has_value());
    REQUIRE(seenLastEventIds[1] == std::optional<std::string> {"listen-1"});
    REQUIRE_FALSE(seenLastEventIds[2].has_value());
  }

  SECTION("whole-body POST SSE empty id resets result.lastEventId and prevents empty Last-Event-ID resume GET")
  {
    mcp_http::StreamableHttpClientOptions options = makeClientOptions();
    options.endpointUrl = "http://localhost/mcp";
    options.waitBeforeReconnect = [](std::uint32_t) -> void {};

    const auto getRequests = std::make_shared<std::atomic<std::size_t>>(0);
    const auto includeResponse = std::make_shared<std::atomic<bool>>(true);
    mcp_http::StreamableHttpClient client(std::move(options),
                                          [getRequests, includeResponse](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                          {
                                            if (request.method == mcp_http::ServerRequestMethod::kGet)
                                            {
                                              getRequests->fetch_add(1, std::memory_order_relaxed);
                                            }
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            if (includeResponse->load(std::memory_order_acquire))
                                            {
                                              response.body = "id: post-1\ndata: " + mcp::jsonrpc::serializeMessage(makeSuccessResponse(8741)) + "\n\nid\n\n";
                                            }
                                            else
                                            {
                                              response.body = "id: post-2\ndata:\n\nid\n\n";
                                            }
                                            return response;
                                          });

    const mcp_http::StreamableHttpSendResult completed = client.send(makeRequest(8741, "tools/call"));
    REQUIRE(completed.response.has_value());
    REQUIRE_FALSE(completed.lastEventId.has_value());
    REQUIRE(getRequests->load(std::memory_order_relaxed) == 0U);

    includeResponse->store(false, std::memory_order_release);
    REQUIRE_THROWS_WITH(client.send(makeRequest(8742, "tools/call")), Catch::Matchers::ContainsSubstring("without Last-Event-ID"));
    REQUIRE(getRequests->load(std::memory_order_relaxed) == 0U);
  }

  SECTION("live pre-2026-07-28 POST SSE empty id clears lastEventId and issues no GET resume on EOF")
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    const auto getRequests = std::make_shared<std::atomic<std::size_t>>(0);
    channel->finish();

    mcp_http::StreamableHttpClientOptions options = makeClientOptions();
    options.endpointUrl = "http://localhost/mcp";
    options.enableLegacyHttpSseFallback = false;
    options.waitBeforeReconnect = [](std::uint32_t) -> void {};
    options.headerState->setProtocolVersion(mcp::sdk::kProtocolVersion20251125);

    mcp_http::StreamableHttpClient client(std::move(options),
                                          [channel, getRequests](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                          {
                                            if (request.method == mcp_http::ServerRequestMethod::kGet)
                                            {
                                              getRequests->fetch_add(1, std::memory_order_relaxed);
                                            }
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            response.body = "id: live-1\ndata:\n\nid\n\n";
                                            mcp_http::SseStreamResponse sse;
                                            sse.live = channel;
                                            sse.terminateStream = false;
                                            response.sse = std::move(sse);
                                            return response;
                                          });

    REQUIRE_THROWS_WITH(client.send(makeRequest(8743, "tools/call")), Catch::Matchers::Equals(std::string(kR2TerminationError)));
    REQUIRE(getRequests->load(std::memory_order_relaxed) == 0U);
  }
}

TEST_CASE("closeLiveStreams and transport stop interrupt pollListenStream and SSE resume reconnect backoff immediately", "[transport][http][client][F1-P-875]")
{
  constexpr std::uint32_t kLongBackoffMs = 15000U;

  SECTION("closeLiveStreams interrupts pollListenStream during default reconnect backoff without issuing poll GET")
  {
    mcp_http::StreamableHttpClientOptions options;
    options.endpointUrl = "http://localhost/mcp";
    options.enableLegacyHttpSseFallback = false;
    options.defaultRetryMilliseconds = kLongBackoffMs;
    options.limits.maxRetryDelayMilliseconds = kLongBackoffMs;

    const auto getCalls = std::make_shared<std::atomic<std::size_t>>(0);
    mcp_http::StreamableHttpClient client(std::move(options),
                                          [getCalls](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                          {
                                            getCalls->fetch_add(1, std::memory_order_relaxed);
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            response.body = "retry: 15000\ndata:\n\n";
                                            return response;
                                          });

    const auto opened = client.openListenStream();
    REQUIRE(opened.streamOpen);
    REQUIRE(getCalls->load(std::memory_order_relaxed) == 1U);

    const auto started = std::make_shared<R2Signal>();
    const auto done = std::make_shared<R2Signal>();
    const auto capturedError = std::make_shared<std::exception_ptr>();
    std::thread poller(
      [&client, started, done, capturedError]() -> void
      {
        started->set();
        try
        {
          static_cast<void>(client.pollListenStream());
        }
        catch (...)
        {
          *capturedError = std::current_exception();
        }
        done->set();
      });
    const R2ScopeExit joinPoller(
      [&poller, &client]() -> void
      {
        client.closeLiveStreams();
        if (poller.joinable())
        {
          poller.join();
        }
      });

    REQUIRE(started->waitFor(kR2WaitBound));
    std::this_thread::yield();
    client.closeLiveStreams();

    REQUIRE(done->waitFor(kR2WaitBound));
    poller.join();
    REQUIRE(*capturedError != nullptr);
    REQUIRE(getCalls->load(std::memory_order_relaxed) == 1U);
  }

  SECTION("StreamableHttpClientTransport::stop interrupts listen loop reconnect backoff without issuing poll GET")
  {
    mcp_http::StreamableHttpClientOptions options;
    options.endpointUrl = "http://localhost/mcp";
    options.enableLegacyHttpSseFallback = false;
    options.enableGetListen = true;
    options.defaultRetryMilliseconds = kLongBackoffMs;
    options.limits.maxRetryDelayMilliseconds = kLongBackoffMs;

    const auto getCalls = std::make_shared<std::atomic<std::size_t>>(0);
    const auto openReturned = std::make_shared<R2Signal>();
    auto transport = mcp::transport::makeStreamableHttpClientTransport(
      std::move(options),
      [getCalls, openReturned](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
      {
        if (request.method == mcp_http::ServerRequestMethod::kPost)
        {
          mcp_http::ServerResponse accepted;
          accepted.statusCode = 202;
          return accepted;
        }
        getCalls->fetch_add(1, std::memory_order_relaxed);
        mcp_http::ServerResponse response;
        response.statusCode = 200;
        mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
        response.body = "retry: 15000\ndata:\n\n";
        openReturned->set();
        return response;
      },
      [](const mcp::jsonrpc::Message &) -> void {});

    transport->start();
    transport->send(makeNotification("notifications/initialized"));
    REQUIRE(openReturned->waitFor(kR2WaitBound));

    const auto stopDone = std::make_shared<R2Signal>();
    std::thread stopper(
      [transport, stopDone]() -> void
      {
        transport->stop();
        stopDone->set();
      });
    const R2ScopeExit joinStopper(
      [&stopper]() -> void
      {
        if (stopper.joinable())
        {
          stopper.join();
        }
      });

    REQUIRE(stopDone->waitFor(kR2WaitBound));
    stopper.join();
    REQUIRE(getCalls->load(std::memory_order_relaxed) == 1U);
  }

  SECTION("closeRequestStream interrupts resumeSseStreamUntilResponse backoff without issuing resume GET")
  {
    mcp_http::StreamableHttpClientOptions options = makeModernClientOptions("http://localhost/mcp");
    options.defaultRetryMilliseconds = kLongBackoffMs;
    options.limits.maxRetryDelayMilliseconds = kLongBackoffMs;

    const auto getCalls = std::make_shared<std::atomic<std::size_t>>(0);
    const auto postHandled = std::make_shared<R2Signal>();
    mcp_http::StreamableHttpClient client(std::move(options),
                                          [getCalls, postHandled](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                          {
                                            if (request.method == mcp_http::ServerRequestMethod::kGet)
                                            {
                                              getCalls->fetch_add(1, std::memory_order_relaxed);
                                            }
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            response.body = "id: resume-backoff:1\nretry: 15000\ndata:\n\n";
                                            postHandled->set();
                                            return response;
                                          });

    const mcp::jsonrpc::RequestId id {std::int64_t {875}};
    const auto done = std::make_shared<R2Signal>();
    const auto capturedError = std::make_shared<std::exception_ptr>();
    std::thread sender(
      [&client, id, done, capturedError]() -> void
      {
        try
        {
          static_cast<void>(client.send(makeModernRequestWithId(id, "tools/list")));
        }
        catch (...)
        {
          *capturedError = std::current_exception();
        }
        done->set();
      });
    const R2ScopeExit joinSender(
      [&sender, &client]() -> void
      {
        client.closeLiveStreams();
        if (sender.joinable())
        {
          sender.join();
        }
      });

    REQUIRE(postHandled->waitFor(kR2WaitBound));
    REQUIRE(client.closeRequestStream(id));

    REQUIRE(done->waitFor(kR2WaitBound));
    sender.join();

    REQUIRE(*capturedError != nullptr);
    REQUIRE(getCalls->load(std::memory_order_relaxed) == 0U);
    try
    {
      std::rethrow_exception(*capturedError);
    }
    catch (const std::runtime_error &error)
    {
      REQUIRE(std::string_view(error.what()) == kR2TerminationError);
    }
  }
}

TEST_CASE("Live and whole-body SSE reject oversized id, event, combined fields, and oversized lines against maxMessageSizeBytes", "[transport][http][client][F1-N-876]")
{
  constexpr std::size_t kLimit = 256U;

  auto runLiveChunks = [kLimit](std::vector<std::string> chunks, std::size_t &deliveredCount) -> void
  {
    const auto channel = std::make_shared<mcp_http::SseStreamChannel>();
    const auto liveCount = std::make_shared<std::atomic<std::size_t>>(0);

    mcp_http::StreamableHttpClientOptions options = makeModernClientOptions("http://localhost/mcp");
    options.limits.maxMessageSizeBytes = kLimit;
    options.liveMessageHandler = [liveCount](const mcp::jsonrpc::Message &) -> void { liveCount->fetch_add(1, std::memory_order_relaxed); };

    mcp_http::StreamableHttpClient client(std::move(options),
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

    std::thread feeder(
      [channel, chunks = std::move(chunks)]() -> void
      {
        for (const std::string &chunk : chunks)
        {
          if (!channel->write(chunk))
          {
            return;
          }
        }
        static_cast<void>(channel->write("data: " + mcp::jsonrpc::serializeMessage(makeSuccessResponse(876)) + "\n\n"));
        channel->finish();
      });
    const R2ScopeExit joinFeeder(
      [&feeder, channel]() -> void
      {
        channel->close();
        if (feeder.joinable())
        {
          feeder.join();
        }
      });

    REQUIRE_THROWS_WITH(client.send(makeModernRequestWithId(std::int64_t {876}, "subscriptions/listen")), Catch::Matchers::ContainsSubstring("max message size"));
    channel->close();
    feeder.join();
    deliveredCount = liveCount->load(std::memory_order_relaxed);
  };

  SECTION("single-chunk oversized id field is rejected")
  {
    std::size_t delivered = 99U;
    runLiveChunks({"id: " + std::string(300U, 'a') + "\n\n"}, delivered);
    REQUIRE(delivered == 0U);
  }

  SECTION("single-chunk oversized event field with or without data is rejected")
  {
    std::size_t delivered = 99U;
    runLiveChunks({"event: " + std::string(300U, 'e') + "\ndata: {}\n\n"}, delivered);
    REQUIRE(delivered == 0U);

    delivered = 99U;
    runLiveChunks({"event: " + std::string(300U, 'e') + "\n\n"}, delivered);
    REQUIRE(delivered == 0U);
  }

  SECTION("combined id plus event plus data exceeding maxMessageSizeBytes is rejected")
  {
    std::size_t delivered = 99U;
    const std::string payload = mcp::jsonrpc::serializeMessage(makeNotification("notifications/tools/list_changed"));
    runLiveChunks({"id: " + std::string(100U, 'i') + "\nevent: " + std::string(100U, 'e') + "\ndata: " + payload + "\n\n"}, delivered);
    REQUIRE(delivered == 0U);
  }

  SECTION("oversized single comment line in one chunk, split across chunks, or unterminated is rejected")
  {
    std::size_t delivered = 99U;
    runLiveChunks({": " + std::string(300U, 'c') + "\n"}, delivered);
    REQUIRE(delivered == 0U);

    delivered = 99U;
    runLiveChunks({": " + std::string(150U, 'c'), std::string(150U, 'c') + "\n"}, delivered);
    REQUIRE(delivered == 0U);

    delivered = 99U;
    runLiveChunks({": " + std::string(300U, 'c')}, delivered);
    REQUIRE(delivered == 0U);
  }
}

namespace
{

class ChunkedSseStreamSource final : public mcp_http::SseStreamSource
{
public:
  explicit ChunkedSseStreamSource(std::vector<std::string> chunks)
    : chunks_(std::move(chunks))
  {
  }

  auto read(std::chrono::milliseconds) -> std::optional<std::string> override
  {
    const std::scoped_lock lock(mutex_);
    if (closed_ || index_ >= chunks_.size())
    {
      closed_ = true;
      return std::nullopt;
    }
    return chunks_[index_++];
  }

  auto setAvailabilityCallback(std::function<void()>) -> void override {}

  auto close() -> void override
  {
    const std::scoped_lock lock(mutex_);
    closed_ = true;
  }

  [[nodiscard]] auto isClosed() const -> bool override
  {
    const std::scoped_lock lock(mutex_);
    return closed_;
  }

private:
  mutable std::mutex mutex_;
  std::vector<std::string> chunks_;
  std::size_t index_ = 0U;
  bool closed_ = false;
};

class ScriptedAccessTokenProvider final : public mcp::auth::AccessTokenProvider
{
public:
  explicit ScriptedAccessTokenProvider(std::function<std::optional<std::string>()> fetchToken)
    : fetchToken_(std::move(fetchToken))
  {
  }

  [[nodiscard]] auto accessToken() -> std::optional<std::string> override { return fetchToken_(); }

  auto handleUnauthorized(const mcp::auth::AccessTokenRejection &) -> void override {}

  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override { return std::nullopt; }

private:
  std::function<std::optional<std::string>()> fetchToken_;
};

struct ExactSizedSseCase
{
  std::string framed;
  std::string expectedPayload;
  std::optional<std::string> expectedId;
};

auto makeSingleLineResponseSseCase(std::int64_t requestId,
                                   std::size_t dataBytes,
                                   std::string_view eol,
                                   std::optional<std::string> id = std::nullopt,
                                   std::optional<std::string> eventName = std::nullopt) -> ExactSizedSseCase
{
  const std::string prefix = R"({"jsonrpc":"2.0","id":)" + std::to_string(requestId) + R"(,"result":{"p":")";
  const std::string suffix = R"("}})";
  REQUIRE(dataBytes >= prefix.size() + suffix.size());
  const std::string payload(dataBytes - prefix.size() - suffix.size(), 'a');
  const std::string data = prefix + payload + suffix;
  REQUIRE(data.size() == dataBytes);

  std::string framed;
  if (id.has_value())
  {
    framed += "id: " + *id + std::string(eol);
  }
  if (eventName.has_value())
  {
    framed += "event: " + *eventName + std::string(eol);
  }
  framed += "data: " + data + std::string(eol) + std::string(eol);
  return ExactSizedSseCase {std::move(framed), payload, std::move(id)};
}

auto makeMultiLineResponseSseCase(std::int64_t requestId, std::size_t dataBytes, std::string_view eol) -> ExactSizedSseCase
{
  const std::string line1 = R"({"jsonrpc":"2.0",)";
  const std::string line2 = R"("id":)" + std::to_string(requestId) + ",";
  const std::string line3 = R"("result":{)";
  const std::string line4Prefix = R"("p":")";
  const std::string line4Suffix = R"("}})";
  const std::size_t fixedBytes = line1.size() + 1U + line2.size() + 1U + line3.size() + 1U + line4Prefix.size() + line4Suffix.size();
  REQUIRE(dataBytes >= fixedBytes);
  const std::string payload(dataBytes - fixedBytes, 'b');
  const std::string line4 = line4Prefix + payload + line4Suffix;
  REQUIRE((line1 + "\n" + line2 + "\n" + line3 + "\n" + line4).size() == dataBytes);

  std::string framed;
  framed += "data: " + line1 + std::string(eol);
  framed += "data: " + line2 + std::string(eol);
  framed += "data: " + line3 + std::string(eol);
  framed += "data: " + line4 + std::string(eol);
  framed += std::string(eol);
  return ExactSizedSseCase {std::move(framed), payload, std::nullopt};
}

auto runWholeBodySseSend(std::int64_t requestId, std::size_t limit, std::string body) -> mcp_http::StreamableHttpSendResult
{
  mcp_http::StreamableHttpClientOptions options = makeModernClientOptions("http://localhost/mcp");
  options.limits.maxMessageSizeBytes = limit;

  mcp_http::StreamableHttpClient client(std::move(options),
                                        [body = std::move(body)](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                        {
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                          response.body = body;
                                          return response;
                                        });

  return client.send(makeModernRequestWithId(requestId, "tools/list"));
}

auto runLiveChunkedSseSend(std::int64_t requestId, std::size_t limit, std::string initialBytes, std::vector<std::string> liveChunks, std::size_t *deliveredLiveMessages = nullptr)
  -> mcp_http::StreamableHttpSendResult
{
  const auto liveCount = std::make_shared<std::atomic<std::size_t>>(0);
  const auto source = std::make_shared<ChunkedSseStreamSource>(std::move(liveChunks));

  mcp_http::StreamableHttpClientOptions options = makeModernClientOptions("http://localhost/mcp");
  options.limits.maxMessageSizeBytes = limit;
  options.liveMessageHandler = [liveCount](const mcp::jsonrpc::Message &) -> void { liveCount->fetch_add(1, std::memory_order_relaxed); };

  mcp_http::StreamableHttpClient client(std::move(options),
                                        [initialBytes = std::move(initialBytes), source](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                                        {
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                          response.body = initialBytes;
                                          mcp_http::SseStreamResponse sse;
                                          sse.live = source;
                                          response.sse = std::move(sse);
                                          return response;
                                        });

  try
  {
    mcp_http::StreamableHttpSendResult result = client.send(makeModernRequestWithId(requestId, "subscriptions/listen"));
    if (deliveredLiveMessages != nullptr)
    {
      *deliveredLiveMessages = liveCount->load(std::memory_order_relaxed);
    }
    return result;
  }
  catch (...)
  {
    if (deliveredLiveMessages != nullptr)
    {
      *deliveredLiveMessages = liveCount->load(std::memory_order_relaxed);
    }
    throw;
  }
}

auto requireResponsePayload(const mcp_http::StreamableHttpSendResult &result, std::string_view expectedPayload, const std::optional<std::string> &expectedId = std::nullopt) -> void
{
  REQUIRE(result.response.has_value());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(*result.response));
  const auto &success = std::get<mcp::jsonrpc::SuccessResponse>(*result.response);
  REQUIRE(success.result.is_object());
  REQUIRE(success.result.contains("p"));
  REQUIRE(success.result["p"].as<std::string>() == expectedPayload);
  if (expectedId.has_value())
  {
    REQUIRE(result.lastEventId == expectedId);
  }
}

}  // namespace

TEST_CASE("Live and whole-body SSE accept events at limit - 1 and limit for single-line and multi-line data across LF, CRLF, and every chunk split",
          "[transport][http][client][F1-P-962]")
{
  static constexpr std::int64_t kRequestId = 962;
  constexpr std::size_t kSmallLimit = 64U;

  auto verifyAcceptedEverywhere = [](std::size_t limit, const ExactSizedSseCase &testCase) -> void
  {
    requireResponsePayload(runWholeBodySseSend(kRequestId, limit, testCase.framed), testCase.expectedPayload, testCase.expectedId);

    std::vector<std::string> singleBytes;
    singleBytes.reserve(testCase.framed.size());
    for (const char ch : testCase.framed)
    {
      singleBytes.emplace_back(1U, ch);
    }
    requireResponsePayload(runLiveChunkedSseSend(kRequestId, limit, {}, std::move(singleBytes)), testCase.expectedPayload, testCase.expectedId);

    for (std::size_t split = 0; split <= testCase.framed.size(); ++split)
    {
      CAPTURE(split);
      const std::string first = testCase.framed.substr(0, split);
      const std::string second = testCase.framed.substr(split);
      requireResponsePayload(runLiveChunkedSseSend(kRequestId, limit, first, {second}), testCase.expectedPayload, testCase.expectedId);
      requireResponsePayload(runLiveChunkedSseSend(kRequestId, limit, {}, {first, second}), testCase.expectedPayload, testCase.expectedId);
    }
  };

  SECTION("single-line data at limit - 1 and limit with LF and CRLF")
  {
    for (const std::size_t dataSize : {kSmallLimit - 1U, kSmallLimit})
    {
      for (const std::string_view eol : {std::string_view("\n"), std::string_view("\r\n")})
      {
        CAPTURE(dataSize, eol);
        verifyAcceptedEverywhere(kSmallLimit, makeSingleLineResponseSseCase(kRequestId, dataSize, eol));
      }
    }
  }

  SECTION("multi-line data at limit - 1 and limit with LF and CRLF")
  {
    for (const std::size_t dataSize : {kSmallLimit - 1U, kSmallLimit})
    {
      for (const std::string_view eol : {std::string_view("\n"), std::string_view("\r\n")})
      {
        CAPTURE(dataSize, eol);
        verifyAcceptedEverywhere(kSmallLimit, makeMultiLineResponseSseCase(kRequestId, dataSize, eol));
      }
    }
  }

  SECTION("combined id + event + data at limit - 1 and limit")
  {
    constexpr std::size_t kCombinedLimit = 80U;
    const std::string eventId = "evt-962";
    const std::string eventName = "message";
    for (const std::size_t totalBytes : {kCombinedLimit - 1U, kCombinedLimit})
    {
      const std::size_t dataBytes = totalBytes - eventId.size() - eventName.size();
      CAPTURE(totalBytes, dataBytes);
      verifyAcceptedEverywhere(kCombinedLimit, makeSingleLineResponseSseCase(kRequestId, dataBytes, "\r\n", eventId, eventName));
    }
  }

  SECTION("256-byte limit accepts 252-byte and 256-byte CRLF single-line and multi-line events across mid-event chunk splits")
  {
    constexpr std::size_t kLimit256 = 256U;
    const ExactSizedSseCase single252 = makeSingleLineResponseSseCase(kRequestId, 252U, "\r\n");
    requireResponsePayload(runWholeBodySseSend(kRequestId, kLimit256, single252.framed), single252.expectedPayload);
    requireResponsePayload(runLiveChunkedSseSend(kRequestId, kLimit256, {}, {single252.framed}), single252.expectedPayload);

    // Multi-line 252-byte JSON split right before final "\r\n\r\n" (triggers pendingBytes > 256 if checked).
    const std::vector<std::string> lines = {
      R"({"jsonrpc":"2.0",)",
      R"("id":962,)",
      R"("result":{)",
      R"("a":1,)",
      R"("b":2,)",
      R"("c":3,)",
      R"("d":4,)",
      R"("e":5,)",
      R"("f":6,)",
    };
    std::size_t runningDataBytes = 0U;
    for (const std::string &line : lines)
    {
      runningDataBytes += line.size() + 1U;  // line + joined '\n'
    }
    const std::string lastPrefix = R"("p":")";
    const std::string lastSuffix = R"("}})";
    const std::string tailPayload(252U - runningDataBytes - lastPrefix.size() - lastSuffix.size(), 'm');
    const std::string lastLine = lastPrefix + tailPayload + lastSuffix;

    std::string multi252;
    for (const std::string &line : lines)
    {
      multi252 += "data: " + line + "\r\n";
    }
    const std::string chunk1 = multi252 + "data: " + lastLine;
    const std::string chunk2 = "\r\n\r\n";
    requireResponsePayload(runWholeBodySseSend(kRequestId, kLimit256, chunk1 + chunk2), tailPayload);
    requireResponsePayload(runLiveChunkedSseSend(kRequestId, kLimit256, {}, {chunk1, chunk2}), tailPayload);

    // Exact 256-byte two-line event ending chunk 1 right after "\r\n" (before blank line "\r\n").
    const std::string twoLine1 = R"({"jsonrpc":"2.0","id":962,)";
    const std::string twoLine2Prefix = R"("result":{"p":")";
    const std::string twoLine2Suffix = R"("}})";
    const std::string twoPayload(256U - (twoLine1.size() + 1U + twoLine2Prefix.size() + twoLine2Suffix.size()), 't');
    const std::string twoChunk1 = "data: " + twoLine1 + "\r\ndata: " + twoLine2Prefix + twoPayload + twoLine2Suffix + "\r\n";
    const std::string twoChunk2 = "\r\n";
    requireResponsePayload(runWholeBodySseSend(kRequestId, kLimit256, twoChunk1 + twoChunk2), twoPayload);
    requireResponsePayload(runLiveChunkedSseSend(kRequestId, kLimit256, {}, {twoChunk1, twoChunk2}), twoPayload);
  }
}

TEST_CASE("Live and whole-body SSE reject events at limit + 1 and endless lines identically across single-line, multi-line, LF, CRLF, and every chunk split",
          "[transport][http][client][F1-N-963]")
{
  static constexpr std::int64_t kRequestId = 963;
  constexpr std::size_t kSmallLimit = 64U;

  auto verifyRejectedEverywhere = [](std::size_t limit, const std::string &framed) -> void
  {
    REQUIRE_THROWS_WITH(runWholeBodySseSend(kRequestId, limit, framed), Catch::Matchers::ContainsSubstring("max message size"));

    std::vector<std::string> singleBytes;
    singleBytes.reserve(framed.size());
    for (const char ch : framed)
    {
      singleBytes.emplace_back(1U, ch);
    }
    std::size_t delivered = 99U;
    REQUIRE_THROWS_WITH(runLiveChunkedSseSend(kRequestId, limit, {}, std::move(singleBytes), &delivered), Catch::Matchers::ContainsSubstring("max message size"));
    REQUIRE(delivered == 0U);

    for (std::size_t split = 0; split <= framed.size(); ++split)
    {
      CAPTURE(split);
      const std::string first = framed.substr(0, split);
      const std::string second = framed.substr(split);

      delivered = 99U;
      REQUIRE_THROWS_WITH(runLiveChunkedSseSend(kRequestId, limit, first, {second}, &delivered), Catch::Matchers::ContainsSubstring("max message size"));
      REQUIRE(delivered == 0U);

      delivered = 99U;
      REQUIRE_THROWS_WITH(runLiveChunkedSseSend(kRequestId, limit, {}, {first, second}, &delivered), Catch::Matchers::ContainsSubstring("max message size"));
      REQUIRE(delivered == 0U);
    }
  };

  SECTION("single-line data at limit + 1 is rejected on live and whole-body paths")
  {
    for (const std::string_view eol : {std::string_view("\n"), std::string_view("\r\n")})
    {
      CAPTURE(eol);
      verifyRejectedEverywhere(kSmallLimit, makeSingleLineResponseSseCase(kRequestId, kSmallLimit + 1U, eol).framed);
    }
  }

  SECTION("multi-line data at limit + 1 is rejected on live and whole-body paths")
  {
    for (const std::string_view eol : {std::string_view("\n"), std::string_view("\r\n")})
    {
      CAPTURE(eol);
      verifyRejectedEverywhere(kSmallLimit, makeMultiLineResponseSseCase(kRequestId, kSmallLimit + 1U, eol).framed);
    }
  }

  SECTION("combined id + event + data at limit + 1 is rejected on live and whole-body paths")
  {
    constexpr std::size_t kCombinedLimit = 80U;
    const std::string eventId = "evt-963";
    const std::string eventName = "message";
    const std::size_t dataBytes = (kCombinedLimit + 1U) - eventId.size() - eventName.size();
    verifyRejectedEverywhere(kCombinedLimit, makeSingleLineResponseSseCase(kRequestId, dataBytes, "\r\n", eventId, eventName).framed);
  }

  SECTION("endless comment line and oversized data-less event are rejected on both live and whole-body paths")
  {
    const std::string trailingResponse = "data: " + mcp::jsonrpc::serializeMessage(makeSuccessResponse(kRequestId)) + "\n\n";
    const std::string endlessComment = ": " + std::string(kSmallLimit + 10U, 'c') + "\n" + trailingResponse;
    const std::string oversizedDatalessEvent = "event: " + std::string(kSmallLimit + 1U, 'e') + "\n\n" + trailingResponse;

    for (const std::string &payload : {endlessComment, oversizedDatalessEvent})
    {
      REQUIRE_THROWS_WITH(runWholeBodySseSend(kRequestId, kSmallLimit, payload), Catch::Matchers::ContainsSubstring("max message size"));

      std::size_t delivered = 99U;
      REQUIRE_THROWS_WITH(runLiveChunkedSseSend(kRequestId, kSmallLimit, {}, {payload}, &delivered), Catch::Matchers::ContainsSubstring("max message size"));
      REQUIRE(delivered == 0U);
    }
  }
}

TEST_CASE("Pre-dispatch send failure does not record request id as recently completed so a pre-registration cancel aborts the retry", "[transport][http][client][F1-P-964]")
{
  auto makeEchoExecutor = [](const std::shared_ptr<std::atomic<std::size_t>> &executorCalls)
  {
    return [executorCalls](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
    {
      executorCalls->fetch_add(1, std::memory_order_relaxed);
      const mcp::jsonrpc::Message parsed = mcp::jsonrpc::parseMessage(request.body);
      const mcp::jsonrpc::RequestId id = std::get<mcp::jsonrpc::Request>(parsed).id;
      mcp::jsonrpc::SuccessResponse success;
      success.id = id;
      success.result = mcp::jsonrpc::JsonValue::object();
      mcp_http::ServerResponse response;
      response.statusCode = 200;
      mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
      response.body = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {std::move(success)});
      return response;
    };
  };

  SECTION("headerAnnotationProvider throws before dispatch")
  {
    const auto executorCalls = std::make_shared<std::atomic<std::size_t>>(0);
    const auto shouldThrow = std::make_shared<std::atomic<bool>>(true);

    mcp_http::StreamableHttpClientOptions options = makeModernClientOptions("http://localhost/mcp");
    options.headerAnnotationProvider = [shouldThrow](const mcp::jsonrpc::Message &) -> mcp_http::HeaderList
    {
      if (shouldThrow->load(std::memory_order_acquire))
      {
        throw std::runtime_error("annotation provider unavailable");
      }
      return {};
    };

    mcp_http::StreamableHttpClient client(std::move(options), makeEchoExecutor(executorCalls));
    const mcp::jsonrpc::RequestId id {std::int64_t {9641}};

    REQUIRE_THROWS_WITH(client.send(makeModernRequestWithId(id, "tools/list")), Catch::Matchers::ContainsSubstring("annotation provider unavailable"));
    REQUIRE(executorCalls->load(std::memory_order_relaxed) == 0U);

    // Cancel arrives before the retry registers; it must cancel the retry rather than be dropped.
    shouldThrow->store(false, std::memory_order_release);
    REQUIRE(client.closeRequestStream(id));
    REQUIRE_THROWS_WITH(client.send(makeModernRequestWithId(id, "tools/list")), Catch::Matchers::Equals(std::string(kR2TerminationError)));
    REQUIRE(executorCalls->load(std::memory_order_relaxed) == 0U);
  }

  SECTION("accessTokenProvider throws or returns unsendable token before dispatch")
  {
    const auto executorCalls = std::make_shared<std::atomic<std::size_t>>(0);
    const auto mode = std::make_shared<std::atomic<int>>(0);  // 0 = throw, 1 = invalid token, 2 = valid token

    mcp_http::StreamableHttpClientOptions options = makeModernClientOptions("http://localhost/mcp");
    options.accessTokenProvider = std::make_shared<ScriptedAccessTokenProvider>(
      [mode]() -> std::optional<std::string>
      {
        const int current = mode->load(std::memory_order_acquire);
        if (current == 0)
        {
          throw std::runtime_error("token provider failed");
        }
        if (current == 1)
        {
          return std::string("bad\r\ntoken");
        }
        return std::string("valid-token");
      });

    mcp_http::StreamableHttpClient client(std::move(options), makeEchoExecutor(executorCalls));

    const mcp::jsonrpc::RequestId throwId {std::int64_t {9642}};
    REQUIRE_THROWS_WITH(client.send(makeModernRequestWithId(throwId, "tools/list")), Catch::Matchers::ContainsSubstring("token provider failed"));
    REQUIRE(executorCalls->load(std::memory_order_relaxed) == 0U);

    mode->store(2, std::memory_order_release);
    REQUIRE(client.closeRequestStream(throwId));
    REQUIRE_THROWS_WITH(client.send(makeModernRequestWithId(throwId, "tools/list")), Catch::Matchers::Equals(std::string(kR2TerminationError)));
    REQUIRE(executorCalls->load(std::memory_order_relaxed) == 0U);

    mode->store(1, std::memory_order_release);
    const mcp::jsonrpc::RequestId invalidTokenId {std::string("req-9642-invalid")};
    REQUIRE_THROWS_WITH(client.send(makeModernRequestWithId(invalidTokenId, "tools/list")), Catch::Matchers::ContainsSubstring("bearer credential"));
    REQUIRE(executorCalls->load(std::memory_order_relaxed) == 0U);

    mode->store(2, std::memory_order_release);
    REQUIRE(client.closeRequestStream(invalidTokenId));
    REQUIRE_THROWS_WITH(client.send(makeModernRequestWithId(invalidTokenId, "tools/list")), Catch::Matchers::Equals(std::string(kR2TerminationError)));
    REQUIRE(executorCalls->load(std::memory_order_relaxed) == 0U);
  }

  SECTION("close already requested before dispatch does not mark id completed")
  {
    const auto executorCalls = std::make_shared<std::atomic<std::size_t>>(0);
    mcp_http::StreamableHttpClient client(makeModernClientOptions("http://localhost/mcp"), makeEchoExecutor(executorCalls));
    const mcp::jsonrpc::RequestId id {std::int64_t {9643}};

    REQUIRE(client.closeRequestStream(id));
    REQUIRE_THROWS_WITH(client.send(makeModernRequestWithId(id, "tools/list")), Catch::Matchers::Equals(std::string(kR2TerminationError)));
    REQUIRE(executorCalls->load(std::memory_order_relaxed) == 0U);

    // Another cancel targeting the retry before registration must also cancel the retry.
    REQUIRE(client.closeRequestStream(id));
    REQUIRE_THROWS_WITH(client.send(makeModernRequestWithId(id, "tools/list")), Catch::Matchers::Equals(std::string(kR2TerminationError)));
    REQUIRE(executorCalls->load(std::memory_order_relaxed) == 0U);
  }

  SECTION("pre-dispatch throw after an earlier completed request still honours cancel on the retry")
  {
    const auto executorCalls = std::make_shared<std::atomic<std::size_t>>(0);
    const auto shouldThrow = std::make_shared<std::atomic<bool>>(false);

    mcp_http::StreamableHttpClientOptions options = makeModernClientOptions("http://localhost/mcp");
    options.headerAnnotationProvider = [shouldThrow](const mcp::jsonrpc::Message &) -> mcp_http::HeaderList
    {
      if (shouldThrow->load(std::memory_order_acquire))
      {
        throw std::runtime_error("transient annotation error");
      }
      return {};
    };

    mcp_http::StreamableHttpClient client(std::move(options), makeEchoExecutor(executorCalls));
    const mcp::jsonrpc::RequestId id {std::int64_t {9644}};

    const mcp_http::StreamableHttpSendResult first = client.send(makeModernRequestWithId(id, "tools/list"));
    REQUIRE(first.response.has_value());
    REQUIRE(executorCalls->load(std::memory_order_relaxed) == 1U);

    shouldThrow->store(true, std::memory_order_release);
    REQUIRE_THROWS_WITH(client.send(makeModernRequestWithId(id, "tools/list")), Catch::Matchers::ContainsSubstring("transient annotation error"));
    REQUIRE(executorCalls->load(std::memory_order_relaxed) == 1U);

    shouldThrow->store(false, std::memory_order_release);
    REQUIRE(client.closeRequestStream(id));
    REQUIRE_THROWS_WITH(client.send(makeModernRequestWithId(id, "tools/list")), Catch::Matchers::Equals(std::string(kR2TerminationError)));
    REQUIRE(executorCalls->load(std::memory_order_relaxed) == 1U);
  }
}

TEST_CASE("Late closeRequestStream after clean live SSE stream end does not cancel a subsequent request reusing the id", "[transport][http][client][F1-N-965]")
{
  const auto executorCalls = std::make_shared<std::atomic<std::size_t>>(0);
  mcp_http::StreamableHttpClient client(makeModernClientOptions("http://localhost/mcp"),
                                        [executorCalls](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          const std::size_t call = executorCalls->fetch_add(1, std::memory_order_relaxed);
                                          if (call == 0U)
                                          {
                                            const auto source = std::make_shared<ChunkedSseStreamSource>(std::vector<std::string> {});
                                            mcp_http::ServerResponse response;
                                            response.statusCode = 200;
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            mcp_http::SseStreamResponse sse;
                                            sse.live = source;
                                            response.sse = std::move(sse);
                                            return response;
                                          }

                                          const mcp::jsonrpc::Message parsed = mcp::jsonrpc::parseMessage(request.body);
                                          const mcp::jsonrpc::RequestId id = std::get<mcp::jsonrpc::Request>(parsed).id;
                                          mcp::jsonrpc::SuccessResponse success;
                                          success.id = id;
                                          success.result = mcp::jsonrpc::JsonValue::object();
                                          mcp_http::ServerResponse response;
                                          response.statusCode = 200;
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
                                          response.body = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {std::move(success)});
                                          return response;
                                        });

  const mcp::jsonrpc::RequestId id {std::int64_t {965}};
  REQUIRE_THROWS_WITH(client.send(makeModernRequestWithId(id, "subscriptions/listen")), Catch::Matchers::Equals(std::string(kR2TerminationError)));
  REQUIRE(executorCalls->load(std::memory_order_relaxed) == 1U);

  // Late cancel arrives after the live stream ended cleanly at EOF.
  REQUIRE(client.closeRequestStream(id));

  // Reusing the id must NOT be aborted by that late cancel.
  const mcp_http::StreamableHttpSendResult next = client.send(makeModernRequestWithId(id, "tools/list"));
  REQUIRE(executorCalls->load(std::memory_order_relaxed) == 2U);
  REQUIRE(next.response.has_value());
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)
