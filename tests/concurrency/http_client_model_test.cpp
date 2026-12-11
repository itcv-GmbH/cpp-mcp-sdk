// Acceptance tests for package HCL: the HTTP client transport
// (.mydocs/plans/plan-concurrency-model.md, sections 6.8 and 8.8;
// registry tests/extensions/registry/cm_planned.json, scenarios CM-P-100..CM-N-109).
//
// The client cases run Client::connectHttp(HttpClientOptions), the wiring an application uses,
// against ScriptedPeer, a loopback HTTP/1.1 peer whose every answer the case controls. The
// transport cases run makeStreamableHttpClientTransport() over an HttpClientRuntime against
// the same peer.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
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

#include <boost/asio/post.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/access_token_provider.hpp>
#include <mcp/auth/access_token_rejection.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/detail/completion.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/request_options.hpp>
#include <mcp/lifecycle/session/session_options.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/transport/http/header_utils.hpp>
#include <mcp/transport/http/http_client_options.hpp>
#include <mcp/transport/http/http_client_runtime.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>
#include <mcp/transport/http/sse_stream_source.hpp>
#include <mcp/transport/http/streamable_http_client.hpp>
#include <mcp/transport/http/streamable_http_client_options.hpp>
#include <mcp/transport/streamable_http_client_transport.hpp>
#include <mcp/transport/transport.hpp>
#include <mcp/util/cancellation.hpp>

#include "cm_http_peer.hpp"
#include "cm_support.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

namespace mcp_http = mcp::transport::http;
using cm_http::answerDefault;
using cm_http::chunk;
using cm_http::eventually;
using cm_http::initializeResult;
using cm_http::jsonRpcResultBody;
using cm_http::kLastChunk;
using cm_http::kOpenEventStreamHead;
using cm_http::kPeerSafety;
using cm_http::Latch;
using cm_http::notificationMessage;
using cm_http::PeerRequest;
using cm_http::rawJsonRpcResult;
using cm_http::rawResponse;
using cm_http::requestMessage;
using cm_http::resultFor;
using cm_http::RpcFields;
using cm_http::rpcFieldsOf;
using cm_http::ScopeExit;
using cm_http::ScriptedPeer;
using mcp::client::Client;
using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Response;
using mcp::lifecycle::session::RequestOptions;

/// Bound for an effect that must happen.
constexpr std::chrono::milliseconds kMustHappen {5000};
/// Margin the plan allows on top of a configured wait (plan section 8.8).
constexpr std::chrono::milliseconds kBound {2000};
/// Timeout of the requests that time out.
constexpr std::chrono::milliseconds kRequestTimeout {300};

/// A client over Client::connectHttp(HttpClientOptions), started.
auto connectClient(const std::string &endpointUrl,
                   const std::function<void(mcp_http::HttpClientOptions &)> &adjust = {},
                   mcp::lifecycle::session::SessionOptions sessionOptions = {}) -> std::shared_ptr<Client>
{
  auto client = Client::create(std::move(sessionOptions));
  mcp_http::HttpClientOptions options;
  options.endpointUrl = endpointUrl;
  if (adjust)
  {
    adjust(options);
  }
  client->connectHttp(options);
  client->start();
  return client;
}

[[nodiscard]] auto initializeClient(Client &client) -> bool
{
  std::future<Response> initialized = client.initialize();
  return initialized.wait_for(kMustHappen) == std::future_status::ready && std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized.get());
}

[[nodiscard]] auto isReadyWithin(const std::future<Response> &response, std::chrono::milliseconds limit) -> bool
{
  return response.wait_for(limit) == std::future_status::ready;
}

/// A runtime with as many threads as the case names.
auto makeRuntime(std::size_t ioThreads, std::size_t handlerThreads, std::size_t blockingThreads) -> std::shared_ptr<mcp::runtime::Runtime>
{
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = ioThreads;
  options.handlerThreads = handlerThreads;
  options.blockingThreads = blockingThreads;
  return mcp::runtime::Runtime::create(options);
}

/// Runs `call` on a thread of its own. When it is still running after `limit`, runs `release` (which must make it
/// return), waits for it to return and fails the case; when even that does not end it, abandons the process.
template<typename Call, typename Release>
auto requireReturnsWithin(std::chrono::milliseconds limit, Call call, const Release &release, std::string_view what) -> void
{
  const auto returned = std::make_shared<Latch>();
  const bool inTime = cm_support::completesWithin(limit,
                                                  [call = std::move(call), returned]() mutable -> void
                                                  {
                                                    const ScopeExit markReturned([returned]() -> void { returned->open(); });
                                                    call();
                                                  });
  if (inTime)
  {
    return;
  }

  release();
  if (!returned->waitFor(kMustHappen))
  {
    const std::string reason = std::string(what) + "; it did not return after its peer was released either";
    cm_support::failAndAbandon(reason);
  }
  FAIL(what);
}

/// The failures a transport or a client reported.
struct Reports
{
  [[nodiscard]] auto count() const -> std::size_t
  {
    const std::scoped_lock lock(mutex);
    return messages.size();
  }

  [[nodiscard]] auto reporter() -> mcp::ErrorReporter
  {
    return [this](const mcp::ErrorEvent &event) -> void
    {
      const std::scoped_lock lock(mutex);
      messages.push_back(std::string(event.component()) + ": " + std::string(event.message()));
    };
  }

  mutable std::mutex mutex;
  std::vector<std::string> messages;
};

// ---------------------------------------------------------------------------
// Transport fixture: makeStreamableHttpClientTransport() over an HttpClientRuntime
// ---------------------------------------------------------------------------

enum class GetAnswer : std::uint8_t
{
  /// The connection is closed without an answer: the exchange fails.
  kFail,
  /// 404: the server has ended the session.
  kNotFound,
  /// The exchange stays open until the case releases it.
  kHold,
  /// 405: the server offers no GET stream. Ends the listen loop for good.
  kNotOffered,
  /// A stream with one event that names its id and a long retry time, and then ends: the
  /// loop keeps the stream and polls it only after that time.
  kEnds,
};

/// What a peer of the transport cases saw, and how it answers the GETs of the listen stream.
struct ListenPeerState
{
  explicit ListenPeerState(std::function<GetAnswer(std::size_t)> answerIn)
    : answer(std::move(answerIn))
  {
  }

  [[nodiscard]] auto getCount() const -> std::size_t
  {
    const std::scoped_lock lock(mutex);
    return gets;
  }

  [[nodiscard]] auto waitForGets(std::size_t count, std::chrono::milliseconds limit) const -> bool
  {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, limit, [this, count]() -> bool { return gets >= count; });
  }

  /// Says how the GET with this number (from 1) is answered.
  const std::function<GetAnswer(std::size_t)> answer;
  mutable std::mutex mutex;
  mutable std::condition_variable changed;
  std::size_t gets = 0;
  Latch releaseHeld;
};

auto listenPeerScript(const std::shared_ptr<ListenPeerState> &state) -> ScriptedPeer::Script
{
  return [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
  {
    if (request.method != "GET")
    {
      answerDefault(request, write);
      return;
    }

    std::size_t index = 0;
    {
      const std::scoped_lock lock(state->mutex);
      index = ++state->gets;
    }
    state->changed.notify_all();

    switch (state->answer(index))
    {
      case GetAnswer::kFail:
        return;
      case GetAnswer::kNotFound:
        write(rawResponse(404, "Not Found"));
        return;
      case GetAnswer::kHold:
        static_cast<void>(state->releaseHeld.waitFor(kPeerSafety));
        return;
      case GetAnswer::kEnds:
        write(rawResponse(200, "OK", "Content-Type: text/event-stream\r\n", "id: " + std::to_string(index) + "\nretry: 60000\ndata:\n\n"));
        return;
      case GetAnswer::kNotOffered:
        break;
    }
    write(rawResponse(405, "Method Not Allowed"));
  };
}

constexpr std::uint32_t kListenRetryMilliseconds = 50;

auto makePeerTransport(const ScriptedPeer &peer,
                       const std::shared_ptr<Reports> &reports,
                       std::uint32_t retryMilliseconds = kListenRetryMilliseconds,
                       const std::function<void(mcp_http::StreamableHttpClientOptions &)> &adjust = {}) -> std::shared_ptr<mcp::transport::Transport>
{
  mcp_http::HttpClientOptions exchangeOptions;
  exchangeOptions.endpointUrl = peer.endpointUrl();
  const auto exchanges = std::make_shared<mcp_http::HttpClientRuntime>(std::move(exchangeOptions));

  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = peer.endpointUrl();
  options.defaultRetryMilliseconds = retryMilliseconds;
  options.errorReporter = reports->reporter();
  if (adjust)
  {
    adjust(options);
  }
  return mcp::transport::makeStreamableHttpClientTransport(
    std::move(options),
    [exchanges](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return exchanges->execute(request); },
    [](const mcp::jsonrpc::Message &) -> void {});
}

/// The initialize handshake as a client sends it; notifications/initialized starts the GET listen loop.
auto initializeTransport(mcp::transport::Transport &transport, std::int64_t id) -> void
{
  transport.send(requestMessage(id, "initialize"));
  transport.send(notificationMessage("notifications/initialized"));
}

/// The thread that runs what is posted to @p executor, for an executor of one thread.
template<typename Executor>
auto threadOf(const Executor &executor) -> std::thread::id
{
  const auto id = std::make_shared<std::promise<std::thread::id>>();
  std::future<std::thread::id> posted = id->get_future();
  boost::asio::post(executor, [id]() -> void { id->set_value(std::this_thread::get_id()); });
  return posted.get();
}

}  // namespace

// ---------------------------------------------------------------------------
// CM-09: one cancellation reaches everything; a cancel never waits behind its victim
// ---------------------------------------------------------------------------

TEST_CASE("http client: a timed-out request is cancelled on the wire while its exchange is still open", "[concurrency][cm][CM-P-100]")
{
  struct PeerState
  {
    Latch victimParked;
    Latch releaseVictim;
    Latch cancelArrived;
    std::atomic<bool> cancelArrivedWhileVictimOpen {false};
    std::mutex mutex;
    std::optional<JsonValue> victimId;
    std::optional<JsonValue> cancelledId;
  };
  const auto state = std::make_shared<PeerState>();
  ScriptedPeer peer(
    [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      if (request.isPost("tools/list"))
      {
        {
          const std::scoped_lock lock(state->mutex);
          state->victimId = request.rpcId;
        }
        state->victimParked.open();
        static_cast<void>(state->releaseVictim.waitFor(kPeerSafety));
        write(rawJsonRpcResult(request, resultFor(request.rpcMethod)));
        return;
      }

      if (request.isPost("notifications/cancelled"))
      {
        const JsonValue document = JsonValue::parse(request.body);
        {
          const std::scoped_lock lock(state->mutex);
          state->cancelledId = document.at("params").at("requestId");
        }
        state->cancelArrivedWhileVictimOpen.store(!state->releaseVictim.isOpen());
        state->cancelArrived.open();
      }
      answerDefault(request, write);
    });

  const std::shared_ptr<Client> client = connectClient(peer.endpointUrl());
  REQUIRE(initializeClient(*client));
  const ScopeExit cleanup(
    [&state, &client]() -> void
    {
      state->releaseVictim.open();
      client->stop();
    });

  RequestOptions options;
  options.timeout = kRequestTimeout;
  const auto handedOver = std::chrono::steady_clock::now();
  const std::future<Response> response = client->sendRequest("tools/list", JsonValue::object(), options);
  const auto sendRequestTook = std::chrono::steady_clock::now() - handedOver;

  REQUIRE(state->victimParked.waitFor(kMustHappen));
  const bool ready = isReadyWithin(response, kRequestTimeout + kBound);
  const bool cancelArrived = state->cancelArrived.waitFor(kRequestTimeout + kBound);

  // sendRequest() hands the request over and returns: it does not wait for the exchange.
  CHECK(sendRequestTook < kRequestTimeout);
  CHECK(ready);
  REQUIRE(cancelArrived);
  CHECK(state->cancelArrivedWhileVictimOpen.load());
  CHECK_FALSE(state->releaseVictim.isOpen());
  const std::scoped_lock lock(state->mutex);
  REQUIRE(state->victimId.has_value());
  REQUIRE(state->cancelledId.has_value());
  CHECK(*state->cancelledId == *state->victimId);
}

TEST_CASE("http client: no byte of a late response reaches a handler after its request was cancelled", "[concurrency][cm][CM-N-106]")
{
  struct PeerState
  {
    Latch victimParked;
    Latch releaseVictim;
    Latch lateAnswerRead;
  };
  const auto state = std::make_shared<PeerState>();
  ScriptedPeer peer(
    [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      if (request.isPost("tools/list"))
      {
        state->victimParked.open();
        static_cast<void>(state->releaseVictim.waitFor(kPeerSafety));
        // The answer the request no longer waits for. The client closes its end once it has read it.
        write(rawJsonRpcResult(request, resultFor(request.rpcMethod)));
        if (write.clientClosedWithin(kMustHappen))
        {
          state->lateAnswerRead.open();
        }
        return;
      }
      answerDefault(request, write);
    });

  const std::shared_ptr<Client> client = connectClient(peer.endpointUrl());
  REQUIRE(initializeClient(*client));
  const ScopeExit cleanup(
    [&state, &client]() -> void
    {
      state->releaseVictim.open();
      client->stop();
    });

  struct Calls
  {
    std::atomic<int> count {0};
    std::atomic<bool> firstWasError {false};
  };
  const auto calls = std::make_shared<Calls>();
  RequestOptions options;
  options.timeout = kRequestTimeout;
  client->sendRequestAsync(
    "tools/list",
    JsonValue::object(),
    [calls](const Response &response) -> void
    {
      if (calls->count.fetch_add(1) == 0)
      {
        calls->firstWasError.store(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response));
      }
    },
    options);

  REQUIRE(state->victimParked.waitFor(kMustHappen));
  REQUIRE(eventually([&calls]() -> bool { return calls->count.load() == 1; }, kRequestTimeout + kBound));
  CHECK(calls->firstWasError.load());

  state->releaseVictim.open();
  REQUIRE(state->lateAnswerRead.waitFor(kMustHappen));

  // Response callbacks run in the order of arrival: one for the late answer would run before this one.
  const auto followUp = std::make_shared<std::promise<void>>();
  std::future<void> followUpDone = followUp->get_future();
  client->sendRequestAsync("prompts/list", JsonValue::object(), [followUp](const Response &) -> void { followUp->set_value(); });
  REQUIRE(followUpDone.wait_for(kMustHappen) == std::future_status::ready);
  CHECK(calls->count.load() == 1);
}

// ---------------------------------------------------------------------------
// CM-11: HTTP client exchanges are concurrent by default
// ---------------------------------------------------------------------------

TEST_CASE("http client: the peer answers the second POST first and the second future is ready first", "[concurrency][cm][CM-P-101]")
{
  struct PeerState
  {
    Latch firstParked;
    Latch releaseFirst;
    std::atomic<bool> secondArrivedWhileFirstOpen {false};
  };
  const auto state = std::make_shared<PeerState>();
  ScriptedPeer peer(
    [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      if (request.isPost("tools/list"))
      {
        state->firstParked.open();
        static_cast<void>(state->releaseFirst.waitFor(kPeerSafety));
      }
      else if (request.isPost("prompts/list"))
      {
        state->secondArrivedWhileFirstOpen.store(!state->releaseFirst.isOpen());
      }
      answerDefault(request, write);
    });

  const std::shared_ptr<Client> client = connectClient(peer.endpointUrl());
  REQUIRE(initializeClient(*client));
  const ScopeExit cleanup(
    [&state, &client]() -> void
    {
      state->releaseFirst.open();
      client->stop();
    });

  std::future<Response> first = client->sendRequest("tools/list", JsonValue::object());
  REQUIRE(state->firstParked.waitFor(kMustHappen));
  std::future<Response> second = client->sendRequest("prompts/list", JsonValue::object());

  const bool secondReady = isReadyWithin(second, kBound);
  const bool firstStillOpen = !isReadyWithin(first, std::chrono::milliseconds {0});
  state->releaseFirst.open();
  const bool firstReady = isReadyWithin(first, kMustHappen);

  CHECK(secondReady);
  CHECK(firstStillOpen);
  CHECK(state->secondArrivedWhileFirstOpen.load());
  REQUIRE(firstReady);
  CHECK(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(first.get()));
  if (secondReady)
  {
    CHECK(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(second.get()));
  }
}

TEST_CASE("http client: a GET stream the server keeps open does not delay a POST", "[concurrency][cm][CM-P-102]")
{
  const auto state = std::make_shared<ListenPeerState>([](std::size_t index) -> GetAnswer { return index == 1 ? GetAnswer::kHold : GetAnswer::kNotOffered; });
  ScriptedPeer peer(listenPeerScript(state));

  const std::shared_ptr<Client> client = connectClient(peer.endpointUrl());
  REQUIRE(initializeClient(*client));
  const ScopeExit cleanup(
    [&state, &client]() -> void
    {
      state->releaseHeld.open();
      client->stop();
    });
  REQUIRE(state->waitForGets(1, kMustHappen));

  const std::future<Response> response = client->sendRequest("tools/list", JsonValue::object());
  const bool ready = isReadyWithin(response, kBound);

  CHECK(ready);
  CHECK_FALSE(state->releaseHeld.isOpen());
  CHECK(state->getCount() == 1);
}

TEST_CASE("http client: no exchange waits for another exchange on the built-in path", "[concurrency][cm][CM-N-108]")
{
  constexpr std::size_t kRequests = 8;

  struct PeerState
  {
    std::mutex mutex;
    std::condition_variable changed;
    std::size_t parked = 0;
    Latch release;
  };
  const auto state = std::make_shared<PeerState>();
  ScriptedPeer peer(
    [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      if (request.isPost("tools/list"))
      {
        {
          const std::scoped_lock lock(state->mutex);
          ++state->parked;
        }
        state->changed.notify_all();
        static_cast<void>(state->release.waitFor(kPeerSafety));
      }
      answerDefault(request, write);
    });

  // One thread per executor: an exchange that held a thread, or the client's attention, would hold the next one back.
  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = makeRuntime(1, 1, 1);
  const std::shared_ptr<Client> client = connectClient(peer.endpointUrl(), {}, sessionOptions);
  REQUIRE(initializeClient(*client));
  const ScopeExit cleanup(
    [&state, &client]() -> void
    {
      state->release.open();
      client->stop();
    });

  std::vector<std::future<Response>> responses;
  responses.reserve(kRequests);
  for (std::size_t index = 0; index < kRequests; ++index)
  {
    responses.push_back(client->sendRequest("tools/list", JsonValue::object()));
  }

  bool allOpenAtOnce = false;
  {
    std::unique_lock lock(state->mutex);
    allOpenAtOnce = state->changed.wait_for(lock, kMustHappen, [&state, kRequests]() -> bool { return state->parked == kRequests; });
  }
  CHECK(allOpenAtOnce);
  CHECK_FALSE(state->release.isOpen());

  state->release.open();
  for (std::future<Response> &response : responses)
  {
    REQUIRE(isReadyWithin(response, kMustHappen));
    CHECK(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response.get()));
  }
}

TEST_CASE("http client: the initialize handshake completes on a manual runtime that its caller polls", "[concurrency][cm]")
{
  struct PeerState
  {
    std::mutex mutex;
    std::vector<std::string> posts;
    int deletes = 0;
  };
  const auto state = std::make_shared<PeerState>();
  ScriptedPeer peer(
    [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      {
        const std::scoped_lock lock(state->mutex);
        if (request.method == "POST")
        {
          state->posts.push_back(request.rpcMethod);
        }
        else if (request.method == "DELETE")
        {
          ++state->deletes;
        }
      }
      answerDefault(request, write);
    });

  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::manual();
  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = runtime;
  const std::shared_ptr<Client> client = connectClient(peer.endpointUrl(), {}, sessionOptions);

  // Nothing runs unless a thread polls: a step of the handshake that waited for another step would never end.
  const auto initialized = std::make_shared<std::future<Response>>(client->initialize());
  const bool polled = cm_support::completesWithin(kMustHappen + kBound,
                                                  [runtime, initialized]() -> void
                                                  {
                                                    const auto deadline = std::chrono::steady_clock::now() + kMustHappen;
                                                    while (!isReadyWithin(*initialized, std::chrono::milliseconds(0)) && std::chrono::steady_clock::now() < deadline)
                                                    {
                                                      if (runtime->poll() == 0U)
                                                      {
                                                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                                                      }
                                                    }
                                                  });
  if (!polled)
  {
    cm_support::failAndAbandon("Runtime::poll() did not return while the client initialized over HTTP");
  }
  REQUIRE(isReadyWithin(*initialized, std::chrono::milliseconds(0)));
  CHECK(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized->get()));
  {
    // The request is answered after the notification has reached the peer.
    const std::scoped_lock lock(state->mutex);
    CHECK(state->posts == std::vector<std::string> {"initialize", "notifications/initialized"});
  }

  // stop() runs nothing of the runtime: work that is ready stays where it is until the owner of
  // the runtime polls. The DELETE that ends the session would need such a poll, so none is sent.
  const auto ran = std::make_shared<std::atomic<bool>>(false);
  boost::asio::post(runtime->handlerExecutor(), [ran]() -> void { ran->store(true); });
  requireReturnsWithin(kMustHappen, [client]() -> void { client->stop(); }, []() -> void {}, "Client::stop() did not return on a manual runtime");
  CHECK_FALSE(ran->load());
  while (runtime->poll() > 0U)
  {
  }
  CHECK(ran->load());
  const std::scoped_lock lock(state->mutex);
  CHECK(state->deletes == 0);
}

// ---------------------------------------------------------------------------
// The GET listen loop
// ---------------------------------------------------------------------------

TEST_CASE("http client: the GET listen loop restarts after an error, after re-initialisation and after stop and start", "[concurrency][cm][CM-P-103]")
{
  const auto reports = std::make_shared<Reports>();

  SECTION("after a GET that failed")
  {
    const auto state = std::make_shared<ListenPeerState>([](std::size_t index) -> GetAnswer { return index == 1 ? GetAnswer::kFail : GetAnswer::kNotOffered; });
    ScriptedPeer peer(listenPeerScript(state));
    const std::shared_ptr<mcp::transport::Transport> transport = makePeerTransport(peer, reports);
    transport->start();
    const ScopeExit cleanup([&transport]() -> void { transport->stop(); });

    initializeTransport(*transport, 1);

    const bool retried = state->waitForGets(2, std::chrono::milliseconds {kListenRetryMilliseconds} + kBound);
    CHECK(retried);
    // The failure was reported, once.
    CHECK(eventually([&reports]() -> bool { return reports->count() == 1; }, kBound));
  }

  SECTION("after the server ended the session and the client initialized again")
  {
    const auto state = std::make_shared<ListenPeerState>([](std::size_t index) -> GetAnswer { return index == 1 ? GetAnswer::kNotFound : GetAnswer::kNotOffered; });
    ScriptedPeer peer(listenPeerScript(state));
    const std::shared_ptr<mcp::transport::Transport> transport = makePeerTransport(peer, reports);
    transport->start();
    const ScopeExit cleanup([&transport]() -> void { transport->stop(); });

    initializeTransport(*transport, 1);
    REQUIRE(state->waitForGets(1, kMustHappen));

    // The first initialized notification started the loop; the 404 ended it. The next one starts it again. The
    // loop ends on another thread, so the handshake is repeated until its GET arrives.
    bool restarted = false;
    for (std::int64_t id = 2; id < 50 && !restarted; ++id)
    {
      initializeTransport(*transport, id);
      restarted = state->waitForGets(2, std::chrono::milliseconds {100});
    }
    CHECK(restarted);
  }

  SECTION("after stop() and start()")
  {
    const auto state = std::make_shared<ListenPeerState>([](std::size_t index) -> GetAnswer { return index == 1 ? GetAnswer::kHold : GetAnswer::kNotOffered; });
    ScriptedPeer peer(listenPeerScript(state));
    const std::shared_ptr<mcp::transport::Transport> transport = makePeerTransport(peer, reports);
    transport->start();
    const ScopeExit cleanup(
      [&state, &transport]() -> void
      {
        state->releaseHeld.open();
        transport->stop();
      });

    initializeTransport(*transport, 1);
    REQUIRE(state->waitForGets(1, kMustHappen));

    requireReturnsWithin(
      mcp_http::detail::kDefaultSessionTerminationTimeout + kBound,
      [transport]() -> void { transport->stop(); },
      [&state]() -> void { state->releaseHeld.open(); },
      "stop() did not return while the server kept the GET of the listen stream open");
    CHECK_FALSE(state->releaseHeld.isOpen());

    transport->start();
    initializeTransport(*transport, 2);
    CHECK(state->waitForGets(2, kMustHappen));
  }
}

TEST_CASE("http client: the error reporter of the transport runs on the handler executor", "[concurrency][cm]")
{
  const auto state = std::make_shared<ListenPeerState>([](std::size_t index) -> GetAnswer { return index == 1 ? GetAnswer::kFail : GetAnswer::kNotOffered; });
  ScriptedPeer peer(listenPeerScript(state));

  // One thread per executor: the thread a report arrives on says which executor ran it.
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeRuntime(1, 1, 1);
  const auto handlerThreadId = std::make_shared<std::promise<std::thread::id>>();
  std::future<std::thread::id> handlerThread = handlerThreadId->get_future();
  boost::asio::post(runtime->handlerExecutor(), [handlerThreadId]() -> void { handlerThreadId->set_value(std::this_thread::get_id()); });

  struct Reported
  {
    std::mutex mutex;
    std::vector<std::thread::id> threads;
  };
  const auto reported = std::make_shared<Reported>();

  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = runtime;
  const std::shared_ptr<Client> client = connectClient(
    peer.endpointUrl(),
    [reported](mcp_http::HttpClientOptions &options) -> void
    {
      options.errorReporter = [reported](const mcp::ErrorEvent &) -> void
      {
        const std::scoped_lock lock(reported->mutex);
        reported->threads.push_back(std::this_thread::get_id());
      };
    },
    sessionOptions);
  const ScopeExit cleanup([&client]() -> void { client->stop(); });

  // notifications/initialized starts the GET listen loop; its first GET fails, on an I/O thread.
  REQUIRE(initializeClient(*client));
  REQUIRE(state->waitForGets(1, kMustHappen));
  REQUIRE(eventually(
    [&reported]() -> bool
    {
      const std::scoped_lock lock(reported->mutex);
      return !reported->threads.empty();
    },
    kMustHappen));

  const std::scoped_lock lock(reported->mutex);
  CHECK(reported->threads == std::vector<std::thread::id>(reported->threads.size(), handlerThread.get()));
}

TEST_CASE("http client: no listen attempt starts after stop returned", "[concurrency][cm][CM-N-109]")
{
  constexpr std::uint32_t kRetryMilliseconds = 300;

  // Every GET fails: the loop would try again after each retry delay.
  const auto state = std::make_shared<ListenPeerState>([](std::size_t) -> GetAnswer { return GetAnswer::kFail; });
  ScriptedPeer peer(listenPeerScript(state));
  const auto reports = std::make_shared<Reports>();
  const std::shared_ptr<mcp::transport::Transport> transport = makePeerTransport(peer, reports, kRetryMilliseconds);
  transport->start();

  initializeTransport(*transport, 1);
  REQUIRE(state->waitForGets(1, kMustHappen));
  // The failure has been reported: the next attempt is due after the retry delay.
  REQUIRE(eventually([&reports]() -> bool { return reports->count() >= 1; }));

  transport->stop();
  const std::size_t getsAtStop = state->getCount();
  const std::size_t reportsAtStop = reports->count();

  std::this_thread::sleep_for(std::chrono::milliseconds {2 * kRetryMilliseconds});
  CHECK(state->getCount() == getsAtStop);
  CHECK(reports->count() == reportsAtStop);
  CHECK_FALSE(transport->isRunning());
}

// ---------------------------------------------------------------------------
// reconnectDelay: the pause of the listen loop after a failure
// ---------------------------------------------------------------------------

TEST_CASE("http client: reconnectDelay is asked on the blocking executor with the number of the failure in a row", "[concurrency][cm]")
{
  // Two GETs fail; the third says that the server offers no listen stream, which ends the loop.
  const auto state = std::make_shared<ListenPeerState>([](std::size_t index) -> GetAnswer { return index <= 2 ? GetAnswer::kFail : GetAnswer::kNotOffered; });
  ScriptedPeer peer(listenPeerScript(state));

  // One thread per executor: the thread a call arrives on says which executor made it. The
  // failures themselves are found on the I/O thread.
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeRuntime(1, 1, 1);
  const std::thread::id blockingThread = threadOf(runtime->blockingExecutor());

  struct Asked
  {
    std::mutex mutex;
    std::vector<std::uint32_t> attempts;
    std::vector<std::thread::id> threads;
  };
  const auto asked = std::make_shared<Asked>();

  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = runtime;
  const std::shared_ptr<Client> client = connectClient(
    peer.endpointUrl(),
    [asked](mcp_http::HttpClientOptions &options) -> void
    {
      options.reconnectDelay = [asked](std::uint32_t attempt) -> std::chrono::milliseconds
      {
        const std::scoped_lock lock(asked->mutex);
        asked->attempts.push_back(attempt);
        asked->threads.push_back(std::this_thread::get_id());
        return std::chrono::milliseconds {1};
      };
    },
    sessionOptions);
  const ScopeExit cleanup([&client]() -> void { client->stop(); });

  REQUIRE(initializeClient(*client));
  REQUIRE(state->waitForGets(3, kMustHappen));

  const std::scoped_lock lock(asked->mutex);
  CHECK(asked->attempts == std::vector<std::uint32_t> {1, 2});
  CHECK(asked->threads == std::vector<std::thread::id>(asked->threads.size(), blockingThread));
}

TEST_CASE("http client: the listen loop pauses as long as reconnectDelay says and no longer than limits.maxRetryDelayMilliseconds", "[concurrency][cm]")
{
  const auto reports = std::make_shared<Reports>();
  const auto state = std::make_shared<ListenPeerState>([](std::size_t index) -> GetAnswer { return index <= 2 ? GetAnswer::kFail : GetAnswer::kNotOffered; });
  ScriptedPeer peer(listenPeerScript(state));

  SECTION("the answer of the hook, not the default")
  {
    // The default pause is a minute: a third GET within the bound came after the hook's pauses.
    constexpr std::uint32_t kDefaultPauseMilliseconds = 60000;
    const std::shared_ptr<mcp::transport::Transport> transport =
      makePeerTransport(peer,
                        reports,
                        kDefaultPauseMilliseconds,
                        [](mcp_http::StreamableHttpClientOptions &options) -> void
                        { options.reconnectDelay = [](std::uint32_t) -> std::chrono::milliseconds { return std::chrono::milliseconds {1}; }; });
    transport->start();
    const ScopeExit cleanup([&transport]() -> void { transport->stop(); });

    initializeTransport(*transport, 1);
    CHECK(state->waitForGets(3, kMustHappen));
  }

  SECTION("an answer above the limit")
  {
    const std::shared_ptr<mcp::transport::Transport> transport =
      makePeerTransport(peer,
                        reports,
                        kListenRetryMilliseconds,
                        [](mcp_http::StreamableHttpClientOptions &options) -> void
                        {
                          options.limits.maxRetryDelayMilliseconds = 20;
                          options.reconnectDelay = [](std::uint32_t) -> std::chrono::milliseconds { return std::chrono::hours {1}; };
                        });
    transport->start();
    const ScopeExit cleanup([&transport]() -> void { transport->stop(); });

    initializeTransport(*transport, 1);
    CHECK(state->waitForGets(3, kMustHappen));
  }
}

TEST_CASE("http client: the pause that reconnectDelay chose keeps no thread and does not delay stop", "[concurrency][cm]")
{
  const auto state = std::make_shared<ListenPeerState>([](std::size_t) -> GetAnswer { return GetAnswer::kFail; });
  ScriptedPeer peer(listenPeerScript(state));

  // One thread for the hooks of the application: the pause is not made on it.
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeRuntime(1, 1, 1);
  const auto asked = std::make_shared<Latch>();
  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = runtime;
  const std::shared_ptr<Client> client = connectClient(
    peer.endpointUrl(),
    [asked](mcp_http::HttpClientOptions &options) -> void
    {
      options.reconnectDelay = [asked](std::uint32_t) -> std::chrono::milliseconds
      {
        asked->open();
        return std::chrono::seconds {30};
      };
    },
    sessionOptions);

  REQUIRE(initializeClient(*client));
  REQUIRE(asked->waitFor(kMustHappen));

  const auto ran = std::make_shared<Latch>();
  boost::asio::post(runtime->blockingExecutor(), [ran]() -> void { ran->open(); });
  CHECK(ran->waitFor(kMustHappen));

  requireReturnsWithin(
    mcp_http::detail::kDefaultSessionTerminationTimeout + kBound,
    [client]() -> void { client->stop(); },
    []() -> void {},
    "Client::stop() waited for the pause of the listen loop");
  CHECK(state->getCount() == 1);
}

TEST_CASE("http client: stop waits for a call of reconnectDelay that is in progress", "[concurrency][cm]")
{
  const auto state = std::make_shared<ListenPeerState>([](std::size_t) -> GetAnswer { return GetAnswer::kFail; });
  ScriptedPeer peer(listenPeerScript(state));

  struct Hook
  {
    Latch entered;
    Latch release;
  };
  const auto hook = std::make_shared<Hook>();
  const ScopeExit cleanup([&hook]() -> void { hook->release.open(); });

  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = makeRuntime(1, 1, 1);
  const std::shared_ptr<Client> client = connectClient(
    peer.endpointUrl(),
    [hook](mcp_http::HttpClientOptions &options) -> void
    {
      options.reconnectDelay = [hook](std::uint32_t) -> std::chrono::milliseconds
      {
        hook->entered.open();
        static_cast<void>(hook->release.waitFor(kPeerSafety));
        return std::chrono::milliseconds {1};
      };
    },
    sessionOptions);

  REQUIRE(initializeClient(*client));
  REQUIRE(hook->entered.waitFor(kMustHappen));

  // The application may free what the hook uses once stop() has returned.
  const auto stopped = std::make_shared<Latch>();
  std::thread stopper(
    [client, stopped]() -> void
    {
      client->stop();
      stopped->open();
    });
  CHECK_FALSE(stopped->waitFor(std::chrono::milliseconds {300}));

  hook->release.open();
  if (!stopped->waitFor(kMustHappen + mcp_http::detail::kDefaultSessionTerminationTimeout))
  {
    cm_support::failAndAbandon("Client::stop() did not return after the reconnectDelay call it waited for had returned");
  }
  stopper.join();
}

TEST_CASE("http client: stop with a timeout returns false while reconnectDelay is being called and the next stop waits for the call", "[concurrency][cm]")
{
  constexpr std::chrono::milliseconds kStopTimeout {100};

  struct Deletes
  {
    std::atomic<int> count {0};
  };
  const auto deletes = std::make_shared<Deletes>();
  const auto state = std::make_shared<ListenPeerState>([](std::size_t) -> GetAnswer { return GetAnswer::kFail; });
  ScriptedPeer peer(
    [deletes, script = listenPeerScript(state)](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      if (request.method == "DELETE")
      {
        deletes->count.fetch_add(1);
      }
      script(request, write);
    });

  struct Hook
  {
    Latch entered;
    Latch release;
    std::atomic<bool> returned {false};
  };
  const auto hook = std::make_shared<Hook>();
  const ScopeExit cleanup([&hook]() -> void { hook->release.open(); });

  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = makeRuntime(1, 1, 1);
  const std::shared_ptr<Client> client = connectClient(
    peer.endpointUrl(),
    [hook](mcp_http::HttpClientOptions &options) -> void
    {
      options.reconnectDelay = [hook](std::uint32_t) -> std::chrono::milliseconds
      {
        hook->entered.open();
        static_cast<void>(hook->release.waitFor(kPeerSafety));
        hook->returned.store(true);
        return std::chrono::milliseconds {1};
      };
    },
    sessionOptions);

  REQUIRE(initializeClient(*client));
  REQUIRE(hook->entered.waitFor(kMustHappen));

  const auto stopped = std::make_shared<std::atomic<int>>(-1);
  requireReturnsWithin(
    kBound,
    [client, stopped, kStopTimeout]() -> void { stopped->store(client->stop(kStopTimeout) ? 1 : 0); },
    [&hook]() -> void { hook->release.open(); },
    "Client::stop(timeout) waited for a hook of the transport past its timeout");
  CHECK(stopped->load() == 0);
  CHECK_FALSE(hook->returned.load());
  CHECK(deletes->count.load() == 0);

  const auto stopReturned = std::make_shared<Latch>();
  std::thread stopper(
    [client, stopReturned]() -> void
    {
      client->stop();
      stopReturned->open();
    });
  CHECK_FALSE(stopReturned->waitFor(std::chrono::milliseconds {300}));

  hook->release.open();
  if (!stopReturned->waitFor(kMustHappen + mcp_http::detail::kDefaultSessionTerminationTimeout))
  {
    cm_support::failAndAbandon("Client::stop() did not return after the reconnectDelay call it waited for had returned");
  }
  stopper.join();
  CHECK(hook->returned.load());
  // The stop that saw the hook return has ended the session.
  CHECK(deletes->count.load() == 1);
}

TEST_CASE("http transport: stop called inside reconnectDelay and inside a RequestExecutor at once returns from both", "[concurrency][cm]")
{
  bool hookStopsFirst = true;
  SECTION("the stop inside reconnectDelay comes first")
  {
    hookStopsFirst = true;
  }
  SECTION("the stop inside the RequestExecutor comes first")
  {
    hookStopsFirst = false;
  }

  const auto reports = std::make_shared<Reports>();
  const auto peerState = std::make_shared<ListenPeerState>([](std::size_t) -> GetAnswer { return GetAnswer::kFail; });
  ScriptedPeer peer(listenPeerScript(peerState));

  struct Calls
  {
    std::mutex mutex;
    std::weak_ptr<mcp::transport::Transport> transport;
    Latch hookEntered;
    Latch executorEntered;
    Latch hookStopReturned;
    Latch executorStopReturned;
  };
  const auto calls = std::make_shared<Calls>();
  const auto stopTransport = [calls]() -> void
  {
    std::shared_ptr<mcp::transport::Transport> transport;
    {
      const std::scoped_lock lock(calls->mutex);
      transport = calls->transport.lock();
    }
    if (transport != nullptr)
    {
      transport->stop();
    }
  };
  // Each side waits until the other is inside its call too; the second one stops a little later.
  constexpr std::chrono::milliseconds kSecondStopDelay {100};

  mcp_http::HttpClientOptions exchangeOptions;
  exchangeOptions.endpointUrl = peer.endpointUrl();
  const auto exchanges = std::make_shared<mcp_http::HttpClientRuntime>(std::move(exchangeOptions));

  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = peer.endpointUrl();
  options.defaultRetryMilliseconds = kListenRetryMilliseconds;
  options.errorReporter = reports->reporter();
  options.reconnectDelay = [calls, stopTransport, hookStopsFirst, kSecondStopDelay](std::uint32_t) -> std::chrono::milliseconds
  {
    if (calls->hookEntered.isOpen())
    {
      return std::chrono::milliseconds {1};
    }
    calls->hookEntered.open();
    static_cast<void>(calls->executorEntered.waitFor(kPeerSafety));
    if (!hookStopsFirst)
    {
      std::this_thread::sleep_for(kSecondStopDelay);
    }
    stopTransport();
    calls->hookStopReturned.open();
    return std::chrono::milliseconds {1};
  };
  const std::shared_ptr<mcp::transport::Transport> transport = mcp::transport::makeStreamableHttpClientTransport(
    std::move(options),
    [exchanges, calls, stopTransport, hookStopsFirst, kSecondStopDelay](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
    {
      if (request.body.find("test/block") == std::string::npos)
      {
        return exchanges->execute(request);
      }
      calls->executorEntered.open();
      static_cast<void>(calls->hookEntered.waitFor(kPeerSafety));
      if (hookStopsFirst)
      {
        std::this_thread::sleep_for(kSecondStopDelay);
      }
      stopTransport();
      calls->executorStopReturned.open();
      throw std::runtime_error("the transport was stopped inside the executor");
    },
    [](const mcp::jsonrpc::Message &) -> void {});
  {
    const std::scoped_lock lock(calls->mutex);
    calls->transport = transport;
  }

  transport->start();
  initializeTransport(*transport, 1);
  std::thread sender(
    [transport]() -> void
    {
      try
      {
        transport->send(requestMessage(2, "test/block"));
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - the executor throws once it has stopped the transport
      {
      }
    });

  // The stop that comes first waits for the call the other one is made in; the other one must
  // not wait for the call the first is made in. One of them may wait for the session DELETE.
  const std::chrono::milliseconds limit = kMustHappen + 2 * mcp_http::detail::kDefaultSessionTerminationTimeout;
  if (!calls->hookStopReturned.waitFor(limit) || !calls->executorStopReturned.waitFor(limit))
  {
    cm_support::failAndAbandon("two stop() calls of the transport, inside reconnectDelay and inside the RequestExecutor, waited for each other");
  }
  sender.join();
  CHECK_FALSE(transport->isRunning());
}

TEST_CASE("http transport: a stop inside a call of an earlier run does not wait for a stop inside a RequestExecutor of the next run", "[concurrency][cm]")
{
  constexpr std::chrono::milliseconds kStopTimeout {100};
  constexpr std::chrono::milliseconds kSecondStopDelay {100};
  constexpr std::chrono::milliseconds kTermination {200};

  const auto peerState = std::make_shared<ListenPeerState>([](std::size_t) -> GetAnswer { return GetAnswer::kFail; });
  ScriptedPeer peer(listenPeerScript(peerState));

  struct Calls
  {
    std::mutex mutex;
    std::weak_ptr<mcp::transport::Transport> transport;
    std::weak_ptr<Client> client;
    Latch hookEntered;
    Latch executorEntered;
    Latch hookStopReturned;
    Latch executorStopReturned;
  };
  const auto calls = std::make_shared<Calls>();
  const ScopeExit cleanup([&calls]() -> void { calls->executorEntered.open(); });
  const auto stopTransport = [calls]() -> void
  {
    std::shared_ptr<mcp::transport::Transport> transport;
    {
      const std::scoped_lock lock(calls->mutex);
      transport = calls->transport.lock();
    }
    if (transport != nullptr)
    {
      transport->stop();
    }
  };

  mcp_http::HttpClientOptions exchangeOptions;
  exchangeOptions.endpointUrl = peer.endpointUrl();
  const auto exchanges = std::make_shared<mcp_http::HttpClientRuntime>(std::move(exchangeOptions));

  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = peer.endpointUrl();
  options.defaultRetryMilliseconds = kListenRetryMilliseconds;
  options.sessionTerminationTimeout = kTermination;
  // The call of the first run: it is still inside when the transport runs again, and stops
  // the transport a little after the executor of the second run did.
  options.reconnectDelay = [calls, stopTransport, kSecondStopDelay](std::uint32_t) -> std::chrono::milliseconds
  {
    if (calls->hookEntered.isOpen())
    {
      return std::chrono::milliseconds {1};
    }
    calls->hookEntered.open();
    static_cast<void>(calls->executorEntered.waitFor(kPeerSafety));
    std::this_thread::sleep_for(kSecondStopDelay);
    stopTransport();
    calls->hookStopReturned.open();
    return std::chrono::milliseconds {1};
  };
  const std::shared_ptr<mcp::transport::Transport> transport = mcp::transport::makeStreamableHttpClientTransport(
    std::move(options),
    [exchanges, calls, stopTransport](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
    {
      if (request.body.find("test/block") == std::string::npos)
      {
        return exchanges->execute(request);
      }
      calls->executorEntered.open();
      stopTransport();
      calls->executorStopReturned.open();
      throw std::runtime_error("the transport was stopped inside the executor");
    },
    [calls](const mcp::jsonrpc::Message &message) -> void
    {
      std::shared_ptr<Client> client;
      {
        const std::scoped_lock lock(calls->mutex);
        client = calls->client.lock();
      }
      if (client != nullptr)
      {
        client->handleMessage(mcp::jsonrpc::RequestContext {}, message);
      }
    });

  const std::shared_ptr<Client> client = Client::create();
  {
    const std::scoped_lock lock(calls->mutex);
    calls->transport = transport;
    calls->client = client;
  }
  client->attachTransport(transport);
  client->start();
  REQUIRE(initializeClient(*client));
  REQUIRE(calls->hookEntered.waitFor(kMustHappen));

  // The stop of the client gives up on the reconnectDelay call; the application then runs the
  // transport again, with that call still inside.
  const auto stopped = std::make_shared<std::atomic<int>>(-1);
  requireReturnsWithin(
    kBound,
    [client, stopped, kStopTimeout]() -> void { stopped->store(client->stop(kStopTimeout) ? 1 : 0); },
    [&calls]() -> void { calls->executorEntered.open(); },
    "Client::stop(timeout) waited for a hook of the transport past its timeout");
  REQUIRE(stopped->load() == 0);

  transport->start();
  std::thread sender(
    [transport]() -> void
    {
      try
      {
        transport->send(requestMessage(2, "test/block"));
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - the executor throws once it has stopped the transport
      {
      }
    });

  // The executor's stop waits for the call of the first run; the stop made inside that call
  // must not wait for the executor. The executor's stop then gives the DELETE up, which needs
  // the turn its own call holds.
  const std::chrono::milliseconds limit = kMustHappen + 2 * kTermination;
  if (!calls->hookStopReturned.waitFor(limit) || !calls->executorStopReturned.waitFor(limit))
  {
    cm_support::failAndAbandon("a stop() inside reconnectDelay of an earlier run and a stop() inside the RequestExecutor waited for each other");
  }
  sender.join();
  CHECK_FALSE(transport->isRunning());
  client->stop();
}

TEST_CASE("http transport: stop waits for the inbound handler call that send makes and send hands over nothing after it", "[concurrency][cm]")
{
  struct Inbound
  {
    std::mutex mutex;
    std::vector<std::string> calls;
    Latch entered;
    Latch release;
  };
  const auto inbound = std::make_shared<Inbound>();
  const ScopeExit cleanup([&inbound]() -> void { inbound->release.open(); });

  // The answer to test/two is an event stream that holds a notification and then the response.
  ScriptedPeer peer(
    [](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      if (!request.isPost("test/two") || !request.rpcId.has_value())
      {
        answerDefault(request, write);
        return;
      }
      const std::string body =
        "data: " + cm_http::jsonRpcNotificationBody("notifications/test/one", JsonValue::object()) + "\n\ndata: " + jsonRpcResultBody(*request.rpcId, JsonValue::object()) + "\n\n";
      static_cast<void>(write(rawResponse(200, "OK", "Content-Type: text/event-stream\r\n", body)));
    });

  mcp_http::HttpClientOptions exchangeOptions;
  exchangeOptions.endpointUrl = peer.endpointUrl();
  const auto exchanges = std::make_shared<mcp_http::HttpClientRuntime>(std::move(exchangeOptions));

  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = peer.endpointUrl();
  options.enableGetListen = false;
  const std::shared_ptr<mcp::transport::Transport> transport = mcp::transport::makeStreamableHttpClientTransport(
    std::move(options),
    [exchanges](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return exchanges->execute(request); },
    [inbound](const mcp::jsonrpc::Message &message) -> void
    {
      const bool isNotification = std::holds_alternative<mcp::jsonrpc::Notification>(message);
      {
        const std::scoped_lock lock(inbound->mutex);
        inbound->calls.emplace_back(isNotification ? "notification" : "response");
      }
      if (isNotification)
      {
        inbound->entered.open();
        static_cast<void>(inbound->release.waitFor(kPeerSafety));
      }
    });

  transport->start();
  std::thread sender(
    [transport]() -> void
    {
      try
      {
        transport->send(requestMessage(2, "test/two"));
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - the case looks at what the handler got
      {
      }
    });
  if (!inbound->entered.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("send() did not hand the notification of its response stream to the inbound handler");
  }

  const auto stopReturned = std::make_shared<Latch>();
  std::thread stopper(
    [transport, stopReturned]() -> void
    {
      transport->stop();
      stopReturned->open();
    });
  const bool returnedWhileInside = stopReturned->waitFor(std::chrono::milliseconds {300});

  inbound->release.open();
  if (!stopReturned->waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("stop() did not return after the inbound handler call of send() had returned");
  }
  stopper.join();
  sender.join();

  CHECK_FALSE(returnedWhileInside);
  const std::scoped_lock lock(inbound->mutex);
  CHECK(inbound->calls == std::vector<std::string> {"notification"});
}

TEST_CASE("http client: stop ends the session with a DELETE that carries the token of the provider", "[concurrency][cm]")
{
  class FixedProvider final : public mcp::auth::AccessTokenProvider
  {
  public:
    [[nodiscard]] auto accessToken() -> std::optional<std::string> override { return std::string("model-token"); }

    auto handleUnauthorized(const mcp::auth::AccessTokenRejection & /*rejection*/) -> void override {}

    [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override { return std::string("model-context"); }
  };

  struct Deletes
  {
    std::atomic<int> count {0};
    std::atomic<int> withToken {0};
  };
  const auto deletes = std::make_shared<Deletes>();
  ScriptedPeer peer(
    [deletes](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      if (request.method == "DELETE")
      {
        deletes->count.fetch_add(1);
        if (request.head.find("Bearer model-token") != std::string::npos)
        {
          deletes->withToken.fetch_add(1);
        }
      }
      answerDefault(request, write);
    });

  const std::shared_ptr<Client> client = connectClient(peer.endpointUrl(),
                                                       [](mcp_http::HttpClientOptions &options) -> void
                                                       {
                                                         options.accessTokenProvider = std::make_shared<FixedProvider>();
                                                         options.enableGetListen = false;
                                                       });
  REQUIRE(initializeClient(*client));

  requireReturnsWithin(kMustHappen + kBound, [client]() -> void { client->stop(); }, []() -> void {}, "Client::stop() did not return");
  CHECK(deletes->count.load() == 1);
  CHECK(deletes->withToken.load() == 1);
}

TEST_CASE("http transport: a run opens its listen stream instead of polling the stream of the run before it", "[concurrency][cm]")
{
  // Every GET is answered with a stream that ends and is to be polled a minute later. The
  // DELETE of stop() is refused, so nothing tells the client that the session has ended.
  const auto reports = std::make_shared<Reports>();
  const auto state = std::make_shared<ListenPeerState>([](std::size_t) -> GetAnswer { return GetAnswer::kEnds; });
  ScriptedPeer peer(
    [script = listenPeerScript(state)](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      if (request.method == "DELETE")
      {
        static_cast<void>(write(rawResponse(405, "Method Not Allowed")));
        return;
      }
      script(request, write);
    });
  const std::shared_ptr<mcp::transport::Transport> transport = makePeerTransport(peer, reports);

  transport->start();
  const ScopeExit cleanup([&transport]() -> void { transport->stop(); });
  initializeTransport(*transport, 1);
  REQUIRE(state->waitForGets(1, kMustHappen));
  // The stream has ended, and the loop waits for the time to poll it.
  std::this_thread::sleep_for(std::chrono::milliseconds {2 * kListenRetryMilliseconds});

  transport->stop();
  transport->start();
  initializeTransport(*transport, 2);

  // A poll of the stream stop() ended would fail without a GET, be reported, and cost a pause.
  REQUIRE(state->waitForGets(2, kMustHappen));
  std::this_thread::sleep_for(std::chrono::milliseconds {2 * kListenRetryMilliseconds});
  CHECK(reports->count() == 0);
  CHECK(state->getCount() == 2);
}

TEST_CASE("http client: stop called inside reconnectDelay returns", "[concurrency][cm]")
{
  const auto state = std::make_shared<ListenPeerState>([](std::size_t) -> GetAnswer { return GetAnswer::kFail; });
  ScriptedPeer peer(listenPeerScript(state));

  struct Hook
  {
    std::mutex mutex;
    std::weak_ptr<Client> client;
    Latch stopReturned;
  };
  const auto hook = std::make_shared<Hook>();

  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = makeRuntime(1, 1, 1);
  const std::shared_ptr<Client> client = connectClient(
    peer.endpointUrl(),
    [hook](mcp_http::HttpClientOptions &options) -> void
    {
      options.reconnectDelay = [hook](std::uint32_t) -> std::chrono::milliseconds
      {
        std::shared_ptr<Client> owner;
        {
          const std::scoped_lock lock(hook->mutex);
          owner = hook->client.lock();
        }
        if (owner != nullptr)
        {
          owner->stop();
        }
        hook->stopReturned.open();
        return std::chrono::milliseconds {1};
      };
    },
    sessionOptions);
  {
    const std::scoped_lock lock(hook->mutex);
    hook->client = client;
  }

  REQUIRE(initializeClient(*client));
  if (!hook->stopReturned.waitFor(kMustHappen + mcp_http::detail::kDefaultSessionTerminationTimeout + kBound))
  {
    cm_support::failAndAbandon("Client::stop() called inside reconnectDelay did not return");
  }

  // The loop does not go on after the pause the hook chose: the client has stopped.
  client->stop();
  std::this_thread::sleep_for(std::chrono::milliseconds {100});
  CHECK(state->getCount() == 1);
}

TEST_CASE("http client: what reconnectDelay throws is reported and ends the listen loop", "[concurrency][cm]")
{
  const auto reports = std::make_shared<Reports>();
  const auto state = std::make_shared<ListenPeerState>([](std::size_t) -> GetAnswer { return GetAnswer::kFail; });
  ScriptedPeer peer(listenPeerScript(state));
  const std::shared_ptr<mcp::transport::Transport> transport =
    makePeerTransport(peer,
                      reports,
                      kListenRetryMilliseconds,
                      [](mcp_http::StreamableHttpClientOptions &options) -> void
                      { options.reconnectDelay = [](std::uint32_t) -> std::chrono::milliseconds { throw std::runtime_error("no pause today"); }; });
  transport->start();
  const ScopeExit cleanup([&transport]() -> void { transport->stop(); });

  initializeTransport(*transport, 1);
  REQUIRE(state->waitForGets(1, kMustHappen));

  // Two reports: the GET that failed, and what the hook threw.
  REQUIRE(eventually([&reports]() -> bool { return reports->count() == 2; }));
  {
    const std::scoped_lock lock(reports->mutex);
    const bool named =
      std::any_of(reports->messages.begin(), reports->messages.end(), [](const std::string &message) -> bool { return message.find("no pause today") != std::string::npos; });
    CHECK(named);
  }

  // With the default pause the next GET would have arrived by now.
  std::this_thread::sleep_for(std::chrono::milliseconds {4 * kListenRetryMilliseconds});
  CHECK(state->getCount() == 1);
  CHECK(reports->count() == 2);
}

// ---------------------------------------------------------------------------
// CM-07: stop() is bounded
// ---------------------------------------------------------------------------

TEST_CASE("http client: stop returns within the session termination timeout when the peer never answers the DELETE", "[concurrency][cm][CM-P-104]")
{
  struct PeerState
  {
    Latch deleteArrived;
    Latch releaseDelete;
    bool holdDelete = false;
  };
  const auto state = std::make_shared<PeerState>();
  const auto script = [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
  {
    if (request.method == "DELETE")
    {
      state->deleteArrived.open();
      if (state->holdDelete)
      {
        static_cast<void>(state->releaseDelete.waitFor(kPeerSafety));
      }
    }
    answerDefault(request, write);
  };

  SECTION("a DELETE that is never answered is given up after the timeout")
  {
    constexpr std::chrono::milliseconds kTermination {400};
    state->holdDelete = true;
    ScriptedPeer peer(script);
    const std::shared_ptr<Client> client =
      connectClient(peer.endpointUrl(), [kTermination](mcp_http::HttpClientOptions &options) -> void { options.sessionTerminationTimeout = kTermination; });
    REQUIRE(initializeClient(*client));
    const ScopeExit releaseDelete([&state]() -> void { state->releaseDelete.open(); });

    const auto started = std::chrono::steady_clock::now();
    requireReturnsWithin(
      kTermination + kBound,
      [client]() -> void { client->stop(); },
      [&state]() -> void { state->releaseDelete.open(); },
      "stop() did not return within sessionTerminationTimeout plus the bound while the peer held the session DELETE");
    const auto took = std::chrono::steady_clock::now() - started;

    CHECK(state->deleteArrived.isOpen());
    CHECK_FALSE(state->releaseDelete.isOpen());
    // The server got its time to answer.
    CHECK(took >= kTermination);
  }

  SECTION("a DELETE that is answered ends stop() at once")
  {
    constexpr std::chrono::milliseconds kTermination {10000};
    ScriptedPeer peer(script);
    const std::shared_ptr<Client> client =
      connectClient(peer.endpointUrl(), [kTermination](mcp_http::HttpClientOptions &options) -> void { options.sessionTerminationTimeout = kTermination; });
    REQUIRE(initializeClient(*client));

    const auto started = std::chrono::steady_clock::now();
    requireReturnsWithin(kBound, [client]() -> void { client->stop(); }, []() -> void {}, "stop() waited although the peer had answered the session DELETE");
    const auto took = std::chrono::steady_clock::now() - started;

    CHECK(state->deleteArrived.isOpen());
    CHECK(took < kTermination);
  }
}

// ---------------------------------------------------------------------------
// CM-02: a live stream holds no thread and no more memory than its limit
// ---------------------------------------------------------------------------

TEST_CASE("http client: a live SSE stream with a slow consumer stays within the buffer limit", "[concurrency][cm][CM-P-105]")
{
  constexpr std::size_t kEvents = 10000;
  constexpr std::size_t kPadding = 4000;
  constexpr std::size_t kBufferLimit = static_cast<std::size_t>(256) * 1024;
  /// What the two socket buffers of a loopback connection can hold at most (they grow on demand).
  constexpr std::size_t kSocketBuffers = static_cast<std::size_t>(16) * 1024 * 1024;

  struct PeerState
  {
    std::atomic<std::size_t> bytesWritten {0};
    std::atomic<std::size_t> bytesInAll {0};
    std::atomic<bool> finished {false};
  };
  const auto state = std::make_shared<PeerState>();
  ScriptedPeer peer(
    [state, kPadding, kEvents](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      if (request.method != "POST")
      {
        answerDefault(request, write);
        return;
      }

      const std::string padding(kPadding, 'x');
      std::size_t total = 0;
      for (std::size_t index = 0; index < kEvents; ++index)
      {
        total += chunk("data: " + std::to_string(index) + ":" + padding + "\n\n").size();
      }
      state->bytesInAll.store(total);

      if (!write(kOpenEventStreamHead))
      {
        return;
      }
      for (std::size_t index = 0; index < kEvents; ++index)
      {
        const std::string event = chunk("data: " + std::to_string(index) + ":" + padding + "\n\n");
        if (!write(event))
        {
          return;
        }
        state->bytesWritten.fetch_add(event.size());
      }
      write(kLastChunk);
      state->finished.store(true);
    });

  mcp_http::HttpClientOptions options;
  options.endpointUrl = peer.endpointUrl();
  options.limits.maxSseBufferedBytes = kBufferLimit;
  const mcp_http::HttpClientRuntime client(std::move(options));

  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kPost;
  request.path = "/mcp";
  request.body = "{}";
  request.streamResponse = true;
  mcp_http::ServerResponse response = client.execute(request);
  REQUIRE(response.statusCode == 200);
  REQUIRE(response.sse.has_value());
  const std::shared_ptr<mcp_http::SseStreamSource> live = response.sse->live;
  REQUIRE(live != nullptr);
  REQUIRE(eventually([&state]() -> bool { return state->bytesInAll.load() > 0; }));
  const std::size_t bytesInAll = state->bytesInAll.load();
  REQUIRE(bytesInAll > 2 * (kBufferLimit + kSocketBuffers));

  // The consumer reads nothing. The peer gets no further than what the client's buffer and the socket buffers hold.
  std::size_t stalledAt = 0;
  const bool stalled = eventually(
    [&state, &stalledAt]() -> bool
    {
      const std::size_t before = state->bytesWritten.load();
      std::this_thread::sleep_for(std::chrono::milliseconds {300});
      stalledAt = state->bytesWritten.load();
      return stalledAt == before && stalledAt > 0;
    },
    std::chrono::milliseconds {20000});
  CHECK(stalled);
  CHECK_FALSE(state->finished.load());
  CHECK(stalledAt <= kBufferLimit + kSocketBuffers);

  // Now it reads: every event arrives, in order.
  std::string pending = std::move(response.body);
  std::size_t next = 0;
  bool inOrder = true;
  const auto consume = [&pending, &next, &inOrder, kPadding]() -> void
  {
    std::size_t end = 0;
    while ((end = pending.find("\n\n")) != std::string::npos)
    {
      const std::string_view event = std::string_view(pending).substr(0, end);
      const std::string expected = "data: " + std::to_string(next) + ":";
      inOrder = inOrder && event.substr(0, expected.size()) == expected && event.size() == expected.size() + kPadding;
      ++next;
      pending.erase(0, end + 2);
    }
  };
  consume();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {120};
  bool ended = false;
  while (!ended && std::chrono::steady_clock::now() < deadline)
  {
    const std::optional<std::string> bytes = live->read(std::chrono::milliseconds {1000});
    if (!bytes.has_value())
    {
      ended = true;
      break;
    }
    pending += *bytes;
    consume();
  }

  CHECK(ended);
  CHECK(inOrder);
  CHECK(next == kEvents);
  CHECK(pending.empty());
  CHECK(state->finished.load());
}

// ---------------------------------------------------------------------------
// CM-16: serializeExecutorCalls for a RequestExecutor of the application
// ---------------------------------------------------------------------------

TEST_CASE("http client: a user RequestExecutor with serializeExecutorCalls is never called concurrently", "[concurrency][cm][CM-N-107]")
{
  constexpr int kRequests = 6;

  struct ExecutorState
  {
    std::atomic<int> inside {0};
    std::atomic<int> mostInside {0};
    std::atomic<int> listCalls {0};
    Latch firstListEntered;
    Latch releaseFirstList;
  };
  const auto state = std::make_shared<ExecutorState>();
  const mcp_http::StreamableHttpClient::RequestExecutor executor = [state](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
  {
    const int inside = state->inside.fetch_add(1) + 1;
    int most = state->mostInside.load();
    while (inside > most && !state->mostInside.compare_exchange_weak(most, inside))
    {
    }
    const ScopeExit leave([&state]() -> void { state->inside.fetch_sub(1); });

    mcp_http::ServerResponse response;
    if (request.method == mcp_http::ServerRequestMethod::kGet)
    {
      response.statusCode = 405;
      return response;
    }
    if (request.method == mcp_http::ServerRequestMethod::kDelete)
    {
      response.statusCode = 200;
      return response;
    }

    const RpcFields fields = rpcFieldsOf(request.body);
    if (!fields.id.has_value())
    {
      response.statusCode = 202;
      return response;
    }
    if (fields.method == "tools/list" && state->listCalls.fetch_add(1) == 0)
    {
      state->firstListEntered.open();
      static_cast<void>(state->releaseFirstList.waitFor(kPeerSafety));
    }

    response.statusCode = 200;
    mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
    if (fields.method == "initialize")
    {
      mcp_http::setHeader(response.headers, mcp_http::kHeaderMcpSessionId, "executor-session");
      response.body = jsonRpcResultBody(*fields.id, initializeResult());
    }
    else
    {
      response.body = jsonRpcResultBody(*fields.id, resultFor(fields.method));
    }
    return response;
  };

  // Two threads for the hooks of the application: one is in the executor, the other must stay free.
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeRuntime(1, 2, 2);
  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = runtime;
  const std::shared_ptr<Client> client = Client::create(sessionOptions);
  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:9/mcp";
  REQUIRE(options.serializeExecutorCalls);
  client->connectHttp(std::move(options), executor);
  client->start();
  REQUIRE(initializeClient(*client));
  const ScopeExit cleanup(
    [&state, &client]() -> void
    {
      state->releaseFirstList.open();
      client->stop();
    });

  const auto answered = std::make_shared<std::atomic<int>>(0);
  for (int index = 0; index < kRequests; ++index)
  {
    client->sendRequestAsync("tools/list", JsonValue::object(), [answered](const Response &) -> void { answered->fetch_add(1); });
  }
  REQUIRE(state->firstListEntered.waitFor(kMustHappen));

  // One call is in the executor and the others wait for it. They hold no thread while they wait.
  const auto probe = std::make_shared<std::promise<void>>();
  std::future<void> probeRan = probe->get_future();
  boost::asio::post(runtime->blockingExecutor(), [probe]() -> void { probe->set_value(); });
  const bool blockingExecutorFree = probeRan.wait_for(kBound) == std::future_status::ready;
  const int listCallsWhileHeld = state->listCalls.load();

  state->releaseFirstList.open();
  const bool allAnswered = eventually([&answered, kRequests]() -> bool { return answered->load() == kRequests; });

  CHECK(blockingExecutorFree);
  CHECK(listCallsWhileHeld == 1);
  REQUIRE(allAnswered);
  CHECK(state->listCalls.load() == kRequests);
  CHECK(state->mostInside.load() == 1);
}

TEST_CASE("http client: stop() in a token provider returns while another thread is stopping the client", "[concurrency][cm]")
{
  struct State
  {
    std::weak_ptr<Client> client;
    std::atomic<bool> armed {false};
    std::atomic<bool> threw {false};
    Latch providerEntered;
    Latch otherStopStarted;
    Latch providerStopReturned;
  };

  /// Its first call after arming waits until another thread stops the client, then stops it too.
  class StoppingProvider final : public mcp::auth::AccessTokenProvider
  {
  public:
    explicit StoppingProvider(std::shared_ptr<State> state)
      : state_(std::move(state))
    {
    }

    [[nodiscard]] auto accessToken() -> std::optional<std::string> override
    {
      if (state_->armed.exchange(false))
      {
        state_->providerEntered.open();
        static_cast<void>(state_->otherStopStarted.waitFor(kMustHappen));
        // The other stop has to reach the point where it waits for this call.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (const std::shared_ptr<Client> client = state_->client.lock())
        {
          try
          {
            client->stop();
          }
          catch (...)
          {
            state_->threw.store(true);
          }
        }
        state_->providerStopReturned.open();
      }
      return std::string("model-token");
    }

    auto handleUnauthorized(const mcp::auth::AccessTokenRejection & /*rejection*/) -> void override {}

    [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override { return std::string("model-context"); }

  private:
    std::shared_ptr<State> state_;
  };

  const auto state = std::make_shared<State>();
  ScriptedPeer peer([](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void { answerDefault(request, write); });
  const std::shared_ptr<Client> client =
    connectClient(peer.endpointUrl(), [state](mcp_http::HttpClientOptions &options) -> void { options.accessTokenProvider = std::make_shared<StoppingProvider>(state); });
  REQUIRE(initializeClient(*client));

  state->client = client;
  state->armed.store(true);
  // The exchange of this request, or one of the listen stream, asks the provider for a token.
  const std::future<Response> pending = client->sendRequest("tools/list", JsonValue::object());
  REQUIRE(state->providerEntered.waitFor(kMustHappen));

  requireReturnsWithin(
    kMustHappen + kBound,
    [client, state]() -> void
    {
      state->otherStopStarted.open();
      client->stop();
    },
    []() -> void {},
    "Client::stop() did not return while a token provider of the client was calling stop() too");

  CHECK(state->providerStopReturned.waitFor(kMustHappen));
  CHECK_FALSE(state->threw.load());
  CHECK(isReadyWithin(pending, kMustHappen));
}

TEST_CASE("http client: the legacy HTTP+SSE fallback completes while another executor call waits behind the initialize POST", "[concurrency][cm]")
{
  struct PeerState
  {
    Latch initializeParked;
    Latch releaseInitialize;
  };
  const auto state = std::make_shared<PeerState>();
  // A legacy HTTP+SSE server: no Streamable HTTP endpoint at /mcp, an SSE stream that names /rpc.
  const mcp_http::StreamableHttpClient::RequestExecutor executor = [state](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
  {
    mcp_http::ServerResponse response;
    response.statusCode = 200;
    if (request.method == mcp_http::ServerRequestMethod::kGet)
    {
      mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
      response.body = "event: endpoint\ndata: /rpc\n\n";
      return response;
    }
    if (request.method != mcp_http::ServerRequestMethod::kPost)
    {
      return response;
    }

    const RpcFields fields = rpcFieldsOf(request.body);
    if (request.path == "/mcp")
    {
      if (fields.method == "initialize")
      {
        state->initializeParked.open();
        static_cast<void>(state->releaseInitialize.waitFor(kPeerSafety));
      }
      response.statusCode = 404;
      return response;
    }
    if (!fields.id.has_value())
    {
      response.statusCode = 202;
      return response;
    }

    mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
    response.body = jsonRpcResultBody(*fields.id, fields.method == "initialize" ? initializeResult() : resultFor(fields.method));
    return response;
  };

  // One thread for the hooks of the application: whatever waits for another call of the
  // executor must not hold it.
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeRuntime(1, 1, 1);
  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = runtime;
  const std::shared_ptr<Client> client = Client::create(sessionOptions);
  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:9/mcp";
  options.enableLegacyHttpSseFallback = true;
  options.enableGetListen = false;
  REQUIRE(options.serializeExecutorCalls);
  client->connectHttp(std::move(options), executor);
  client->start();
  const ScopeExit cleanup(
    [&state, &client]() -> void
    {
      state->releaseInitialize.open();
      client->stop();
    });

  std::future<Response> initialized = client->initialize();
  REQUIRE(state->initializeParked.waitFor(kMustHappen));
  // Allowed while the session initializes. Its call of the executor waits for the POST that is
  // parked, and is due before the calls the fallback makes.
  std::future<Response> pinged = client->sendRequest("ping", JsonValue::object());
  state->releaseInitialize.open();

  REQUIRE(isReadyWithin(initialized, kMustHappen));
  CHECK(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized.get()));
  CHECK(isReadyWithin(pinged, kMustHappen));
}

TEST_CASE("http client: executor calls that wait for their turn end when the runtime is shut down", "[concurrency][cm]")
{
  // As many as the router keeps in flight at most, less the one that is parked.
  constexpr int kQueued = 1000;

  struct ExecutorState
  {
    Latch parked;
    Latch release;
  };
  const auto state = std::make_shared<ExecutorState>();
  const mcp_http::StreamableHttpClient::RequestExecutor executor = [state](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
  {
    mcp_http::ServerResponse response;
    if (request.method == mcp_http::ServerRequestMethod::kGet)
    {
      response.statusCode = 405;
      return response;
    }
    response.statusCode = 200;
    if (request.method != mcp_http::ServerRequestMethod::kPost)
    {
      return response;
    }

    const RpcFields fields = rpcFieldsOf(request.body);
    if (!fields.id.has_value())
    {
      response.statusCode = 202;
      return response;
    }
    if (fields.method == "test/park")
    {
      state->parked.open();
      static_cast<void>(state->release.waitFor(kPeerSafety));
    }

    mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
    response.body = jsonRpcResultBody(*fields.id, fields.method == "initialize" ? initializeResult() : resultFor(fields.method));
    return response;
  };

  // Two threads for the hooks of the application: one is in the executor, the other gives
  // every call that follows its first attempt, which finds the turn taken.
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeRuntime(1, 1, 2);
  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = runtime;
  const std::shared_ptr<Client> client = Client::create(sessionOptions);
  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:9/mcp";
  options.enableGetListen = false;
  REQUIRE(options.serializeExecutorCalls);
  client->connectHttp(std::move(options), executor);
  client->start();
  const ScopeExit cleanup(
    [&state, &client]() -> void
    {
      state->release.open();
      client->stop();
    });
  REQUIRE(initializeClient(*client));

  const auto answered = std::make_shared<std::atomic<int>>(0);
  client->sendRequestAsync("test/park", JsonValue::object(), [answered](const Response &) -> void { answered->fetch_add(1); });
  REQUIRE(state->parked.waitFor(kMustHappen));
  for (int index = 0; index < kQueued; ++index)
  {
    client->sendRequestAsync("test/queued", JsonValue::object(), [answered](const Response &) -> void { answered->fetch_add(1); });
  }
  // Two hops through the blocking executor: every call has asked for the turn and waits for it.
  const auto allWait = std::make_shared<Latch>();
  boost::asio::post(runtime->blockingExecutor(), [runtime, allWait]() -> void { boost::asio::post(runtime->blockingExecutor(), [allWait]() -> void { allWait->open(); }); });
  REQUIRE(allWait->waitFor(kMustHappen));

  // None of the calls that wait gets a thread any more: each is let go of when it is called
  // back, which is when the one before it was let go of. That must not nest a thousand deep.
  std::thread shutter([runtime]() -> void { runtime->shutdown(); });
  static_cast<void>(eventually([&runtime]() -> bool { return runtime->isShutdown(); }));
  state->release.open();
  if (!cm_support::completesWithin(kMustHappen, [&shutter]() -> void { shutter.join(); }))
  {
    cm_support::failAndAbandon("Runtime::shutdown() did not return after the executor call it waited for had returned");
  }

  requireReturnsWithin(
    kMustHappen, [client]() -> void { client->stop(); }, []() -> void {}, "Client::stop() did not return after the runtime was shut down with executor calls waiting");
  CHECK(answered->load() == kQueued + 1);
}

TEST_CASE("http client: a synchronous call is not kept waiting by an executor call that waits for a thread of the runtime", "[concurrency][cm]")
{
  struct ExecutorState
  {
    Latch holdParked;
    Latch releaseHold;
  };
  const auto state = std::make_shared<ExecutorState>();
  const mcp_http::StreamableHttpClient::RequestExecutor executor = [state](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
  {
    mcp_http::ServerResponse response;
    if (request.method == mcp_http::ServerRequestMethod::kGet)
    {
      response.statusCode = 405;
      return response;
    }
    response.statusCode = 200;
    if (request.method != mcp_http::ServerRequestMethod::kPost)
    {
      return response;
    }

    const RpcFields fields = rpcFieldsOf(request.body);
    if (!fields.id.has_value())
    {
      if (fields.method == "notifications/test/hold")
      {
        state->holdParked.open();
        static_cast<void>(state->releaseHold.waitFor(kPeerSafety));
      }
      response.statusCode = 202;
      return response;
    }

    mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
    response.body = jsonRpcResultBody(*fields.id, fields.method == "initialize" ? initializeResult() : resultFor(fields.method));
    return response;
  };

  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeRuntime(1, 1, 1);
  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = runtime;
  const std::shared_ptr<Client> client = Client::create(sessionOptions);
  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:9/mcp";
  options.enableGetListen = false;
  REQUIRE(options.serializeExecutorCalls);
  client->connectHttp(std::move(options), executor);
  client->start();
  REQUIRE(initializeClient(*client));

  const auto notify = [client](const char *method) -> void
  {
    try
    {
      client->sendNotification(method, JsonValue::object());
    }
    catch (const std::exception &)  // NOLINT(bugprone-empty-catch)
    {
      // The case asks whether the call returns, not how.
    }
  };

  // 1. A thread of the application has the turn of the executor calls: its call is in the executor.
  std::thread holder([notify]() -> void { notify("notifications/test/hold"); });
  const ScopeExit cleanup(
    [&state, &holder, &client]() -> void
    {
      state->releaseHold.open();
      if (holder.joinable())
      {
        holder.join();
      }
      client->stop();
    });
  REQUIRE(state->holdParked.waitFor(kMustHappen));

  // 2. A call the runtime drives finds the turn taken and gives its thread back.
  const auto pinged = std::make_shared<Latch>();
  client->sendRequestAsync("ping", JsonValue::object(), [pinged](const Response &) -> void { pinged->open(); });
  const auto pingWaits = std::make_shared<Latch>();
  boost::asio::post(runtime->blockingExecutor(), [runtime, pingWaits]() -> void { boost::asio::post(runtime->blockingExecutor(), [pingWaits]() -> void { pingWaits->open(); }); });
  REQUIRE(pingWaits->waitFor(kMustHappen));

  // 3. Work of the application on the one blocking thread makes a synchronous call of its own.
  const auto secondEntered = std::make_shared<Latch>();
  const auto secondReturned = std::make_shared<Latch>();
  boost::asio::post(runtime->blockingExecutor(),
                    [notify, secondEntered, secondReturned]() -> void
                    {
                      secondEntered->open();
                      notify("notifications/test/second");
                      secondReturned->open();
                    });
  REQUIRE(secondEntered->waitFor(kMustHappen));
  // Time for it to ask for the turn; without it the case still holds, with a turn that is free.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  // 4. The first call ends. The call of step 2 is handed to the blocking executor, whose one
  // thread waits in the call of step 3: that call gets the turn without it.
  state->releaseHold.open();
  holder.join();
  if (!secondReturned->waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("a synchronous call waited for an executor call that waited for the thread the synchronous call was made on");
  }
  CHECK(pinged->waitFor(kMustHappen));
}

/// A legacy HTTP+SSE server: no Streamable HTTP endpoint at /mcp, and an SSE answer that names
/// /rpc, where the messages are posted.
static auto legacyPeerScript() -> ScriptedPeer::Script
{
  return [](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
  {
    if (request.method == "GET")
    {
      static_cast<void>(write(rawResponse(200, "OK", "Content-Type: text/event-stream\r\n", "event: endpoint\ndata: /rpc\n\n")));
      return;
    }
    if (request.method == "POST" && request.target == "/mcp")
    {
      static_cast<void>(write(rawResponse(404, "Not Found")));
      return;
    }
    answerDefault(request, write);
  };
}

TEST_CASE("http client: a legacy HTTP+SSE send of the built-in executor needs no second blocking thread for the address filter", "[concurrency][cm]")
{
  const ScriptedPeer peer(legacyPeerScript());

  // One thread for the hooks of the application. The legacy send has it; its exchanges, the
  // address filter included, must not need another one.
  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = makeRuntime(1, 1, 1);
  const auto filterCalls = std::make_shared<std::atomic<int>>(0);
  const std::shared_ptr<Client> client = connectClient(
    peer.endpointUrl(),
    [filterCalls](mcp_http::HttpClientOptions &options) -> void
    {
      options.enableLegacyHttpSseFallback = true;
      options.enableGetListen = false;
      options.addressFilter = [filterCalls](std::string_view) -> bool
      {
        filterCalls->fetch_add(1);
        return true;
      };
    },
    sessionOptions);

  std::future<Response> initialized = client->initialize();
  if (!isReadyWithin(initialized, kMustHappen))
  {
    cm_support::failAndAbandon("a legacy send waited on the blocking executor for work it had handed to the blocking executor");
  }
  CHECK(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized.get()));
  CHECK(filterCalls->load() > 0);
  client->stop();
}

TEST_CASE("http client: a legacy HTTP+SSE handshake of the built-in executor completes on a manual runtime that another thread polls", "[concurrency][cm]")
{
  const ScriptedPeer peer(legacyPeerScript());

  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::manual();
  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = runtime;
  const std::shared_ptr<Client> client = connectClient(
    peer.endpointUrl(),
    [](mcp_http::HttpClientOptions &options) -> void
    {
      options.enableLegacyHttpSseFallback = true;
      options.enableGetListen = false;
    },
    sessionOptions);

  // The application only polls. The legacy send runs inside poll() and must not wait there
  // for anything that only a poll could run.
  const auto polling = std::make_shared<std::atomic<bool>>(true);
  std::thread poller(
    [runtime, polling]() -> void
    {
      while (polling->load())
      {
        if (runtime->poll() == 0U)
        {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      }
    });

  std::future<Response> initialized = client->initialize();
  if (!isReadyWithin(initialized, kMustHappen))
  {
    cm_support::failAndAbandon("a legacy send inside poll() waited for an exchange that only poll() could run");
  }
  CHECK(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized.get()));

  polling->store(false);
  poller.join();
  client->stop();
}

TEST_CASE("http client: stop returns while the peer holds the first GET of the legacy HTTP+SSE fallback", "[concurrency][cm]")
{
  struct PeerState
  {
    Latch getArrived;
    Latch release;
  };
  const auto state = std::make_shared<PeerState>();
  const ScriptedPeer peer(
    [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      if (request.method == "GET")
      {
        // The GET that asks for the endpoint of the fallback is not answered.
        state->getArrived.open();
        static_cast<void>(state->release.waitFor(kPeerSafety));
        return;
      }
      if (request.method == "POST" && request.target == "/mcp")
      {
        static_cast<void>(write(rawResponse(404, "Not Found")));
        return;
      }
      answerDefault(request, write);
    });
  const ScopeExit cleanup([&state]() -> void { state->release.open(); });

  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = makeRuntime(1, 1, 1);
  const std::shared_ptr<Client> client = connectClient(
    peer.endpointUrl(),
    [](mcp_http::HttpClientOptions &options) -> void
    {
      options.enableLegacyHttpSseFallback = true;
      options.enableGetListen = false;
    },
    sessionOptions);

  std::future<Response> initialized = client->initialize();
  REQUIRE(state->getArrived.waitFor(kMustHappen));

  // The send waits for that GET on a thread of the blocking executor. stop() ends the exchange.
  requireReturnsWithin(
    mcp_http::detail::kDefaultSessionTerminationTimeout + kBound,
    [client]() -> void { client->stop(); },
    [&state]() -> void { state->release.open(); },
    "Client::stop() did not return while the peer held the first GET of the legacy fallback");
  CHECK_FALSE(state->release.isOpen());
  REQUIRE(isReadyWithin(initialized, kMustHappen));
  CHECK(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(initialized.get()));
}

// ---------------------------------------------------------------------------
// 2026-07-28: a subscriptions/listen is cancelled by ending its response stream
// ---------------------------------------------------------------------------

namespace
{

constexpr std::int64_t kListenId = 7;

/// What a 2026-07-28 peer saw of the subscriptions/listen request it got.
struct ListenCancelPeerState
{
  /// The listen is answered with a stream that stays open; otherwise it gets no answer.
  std::atomic<bool> opensStream {false};
  Latch listenArrived;
  Latch listenClosedByClient;
  /// Makes the peer give the listen up.
  Latch release;
  std::atomic<int> cancelsPosted {0};
};

auto listenCancelScript(const std::shared_ptr<ListenCancelPeerState> &state) -> ScriptedPeer::Script
{
  return [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
  {
    if (request.isPost("server/discover"))
    {
      JsonValue result = JsonValue::object();
      result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
      result["supportedVersions"] = JsonValue::array();
      result["supportedVersions"].push_back(std::string(mcp::sdk::kProtocolVersion20260728));
      result["capabilities"] = JsonValue::object();
      static_cast<void>(write(rawJsonRpcResult(request, std::move(result))));
      return;
    }

    if (request.isPost("subscriptions/listen"))
    {
      if (state->opensStream.load())
      {
        static_cast<void>(write(kOpenEventStreamHead));
        static_cast<void>(write(chunk("data: " + cm_http::jsonRpcNotificationBody("notifications/test/stream", JsonValue::object()) + "\n\n")));
      }
      state->listenArrived.open();

      const auto deadline = std::chrono::steady_clock::now() + kPeerSafety;
      while (!state->release.isOpen() && std::chrono::steady_clock::now() < deadline)
      {
        if (write.clientClosedWithin(std::chrono::milliseconds {10}))
        {
          state->listenClosedByClient.open();
          return;
        }
      }
      return;
    }

    if (request.isPost("notifications/cancelled"))
    {
      state->cancelsPosted.fetch_add(1);
    }
    answerDefault(request, write);
  };
}

/// makeStreamableHttpClientTransport() on 2026-07-28, over an HttpClientRuntime against @p peer.
auto makeModernPeerTransport(const ScriptedPeer &peer, std::function<void(const mcp::jsonrpc::Message &)> inbound, bool serializeExecutorCalls = true)
  -> std::shared_ptr<mcp::transport::Transport>
{
  mcp_http::HttpClientOptions exchangeOptions;
  exchangeOptions.endpointUrl = peer.endpointUrl();
  const auto exchanges = std::make_shared<mcp_http::HttpClientRuntime>(std::move(exchangeOptions));

  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = peer.endpointUrl();
  options.enableGetListen = false;
  options.serializeExecutorCalls = serializeExecutorCalls;
  options.headerState->setProtocolVersion(mcp::sdk::kProtocolVersion20260728);
  return mcp::transport::makeStreamableHttpClientTransport(
    std::move(options), [exchanges](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return exchanges->execute(request); }, std::move(inbound));
}

auto cancelledMessage(std::int64_t id) -> mcp::jsonrpc::Message
{
  return mcp::jsonrpc::Message {mcp::util::cancellation::makeCancelledNotification(mcp::jsonrpc::RequestId {id})};
}

/// A transport of an application that sends through the SDK's Streamable HTTP transport.
class ForwardingTransport final : public mcp::transport::Transport
{
public:
  explicit ForwardingTransport(std::shared_ptr<mcp::transport::Transport> inner)
    : inner_(std::move(inner))
  {
  }

  auto attach(std::weak_ptr<mcp::lifecycle::Session> session) -> void override { inner_->attach(std::move(session)); }
  auto start() -> void override { inner_->start(); }
  auto stop() noexcept -> void override { inner_->stop(); }
  auto isRunning() const noexcept -> bool override { return inner_->isRunning(); }
  auto send(mcp::jsonrpc::Message message) -> void override { inner_->send(std::move(message)); }
  auto asyncSend(mcp::jsonrpc::Message message, mcp::detail::Completion<void> completion) -> void override { inner_->asyncSend(std::move(message), std::move(completion)); }

private:
  std::shared_ptr<mcp::transport::Transport> inner_;
};

}  // namespace

TEST_CASE("http transport: notifications/cancelled for a subscriptions/listen in flight ends its stream and is not posted", "[concurrency][cm]")
{
  const auto state = std::make_shared<ListenCancelPeerState>();
  SECTION("while the server withholds its answer")
  {
    state->opensStream.store(false);
  }
  SECTION("once the stream is open")
  {
    state->opensStream.store(true);
  }

  ScriptedPeer peer(listenCancelScript(state));
  const auto streamed = std::make_shared<Latch>();
  const std::shared_ptr<mcp::transport::Transport> transport = makeModernPeerTransport(peer, [streamed](const mcp::jsonrpc::Message &) -> void { streamed->open(); });
  transport->start();
  const ScopeExit cleanup(
    [&state, &transport]() -> void
    {
      state->release.open();
      transport->stop();
    });

  const auto ended = std::make_shared<std::promise<bool>>();
  std::future<bool> listenFailed = ended->get_future();
  transport->asyncSend(requestMessage(kListenId, "subscriptions/listen"),
                       mcp::detail::Completion<void>([ended](const mcp::detail::Completion<void>::Result &result) -> void
                                                     { ended->set_value(std::holds_alternative<mcp::detail::Completion<void>::Error>(result)); }));
  REQUIRE(state->listenArrived.waitFor(kMustHappen));
  if (state->opensStream.load())
  {
    REQUIRE(streamed->waitFor(kMustHappen));
  }

  // The executor calls take turns (serializeExecutorCalls), and the one of the listen has the
  // turn until its answer comes: a cancellation that had to be posted would wait for that.
  requireReturnsWithin(
    kBound,
    [transport]() -> void { transport->send(cancelledMessage(kListenId)); },
    [&state]() -> void { state->release.open(); },
    "the cancellation of a listen waited for the server's answer to the listen");

  CHECK(state->listenClosedByClient.waitFor(kMustHappen));
  REQUIRE(listenFailed.wait_for(kMustHappen) == std::future_status::ready);
  CHECK(listenFailed.get());
  CHECK(state->cancelsPosted.load() == 0);
}

TEST_CASE("http transport: notifications/cancelled for a request whose answer is no stream is posted", "[concurrency][cm]")
{
  struct PeerState
  {
    Latch arrived;
    Latch release;
    std::atomic<int> cancelsPosted {0};
  };
  const auto state = std::make_shared<PeerState>();
  ScriptedPeer peer(
    [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      if (request.isPost("tools/list"))
      {
        state->arrived.open();
        static_cast<void>(state->release.waitFor(kPeerSafety));
      }
      else if (request.isPost("notifications/cancelled"))
      {
        state->cancelsPosted.fetch_add(1);
      }
      answerDefault(request, write);
    });

  // Without turns, so that the notification does not wait for the request it names.
  const std::shared_ptr<mcp::transport::Transport> transport = makeModernPeerTransport(peer, [](const mcp::jsonrpc::Message &) -> void {}, /*serializeExecutorCalls=*/false);
  transport->start();
  const ScopeExit cleanup(
    [&state, &transport]() -> void
    {
      state->release.open();
      transport->stop();
    });

  constexpr std::int64_t kRequestId = 8;
  transport->asyncSend(requestMessage(kRequestId, "tools/list"), mcp::detail::Completion<void>([](const mcp::detail::Completion<void>::Result &) -> void {}));
  REQUIRE(state->arrived.waitFor(kMustHappen));

  transport->send(cancelledMessage(kRequestId));
  CHECK(state->cancelsPosted.load() == 1);
}

TEST_CASE("http client: stop returns while the server withholds the answer to a listen sent through a transport of the application", "[concurrency][cm]")
{
  const auto state = std::make_shared<ListenCancelPeerState>();
  ScriptedPeer peer(listenCancelScript(state));
  const ScopeExit cleanup([&state]() -> void { state->release.open(); });

  const std::shared_ptr<Client> client = Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  client->attachTransport(std::make_shared<ForwardingTransport>(makeModernPeerTransport(peer,
                                                                                        [weakClient = std::weak_ptr<Client>(client)](const mcp::jsonrpc::Message &message) -> void
                                                                                        {
                                                                                          if (const std::shared_ptr<Client> owner = weakClient.lock())
                                                                                          {
                                                                                            owner->handleMessage(mcp::jsonrpc::RequestContext {}, message);
                                                                                          }
                                                                                        })));
  client->start();

  JsonValue params = JsonValue::object();
  params["notifications"] = JsonValue::object();
  params["notifications"]["toolsListChanged"] = true;
  auto listen = client->dispatchSubscriptionListen(std::move(params));
  REQUIRE(state->listenArrived.waitFor(kMustHappen));

  // stop() cancels the listen with notifications/cancelled, which a transport of the
  // application sends like any other message.
  requireReturnsWithin(
    mcp_http::detail::kDefaultSessionTerminationTimeout + kBound,
    [client]() -> void { client->stop(); },
    [&state]() -> void { state->release.open(); },
    "Client::stop() waited for the server's answer to a listen");

  CHECK(state->listenClosedByClient.waitFor(kMustHappen));
  CHECK(state->cancelsPosted.load() == 0);
  CHECK(listen.second.wait_for(kMustHappen) == std::future_status::ready);
}

TEST_CASE("http transport: stop inside a RequestExecutor returns while an inbound handler waits in send for the turn of the executor", "[concurrency][cm]")
{
  const auto peerState = std::make_shared<ListenCancelPeerState>();
  peerState->opensStream.store(true);
  ScriptedPeer peer(listenCancelScript(peerState));
  const ScopeExit cleanup([&peerState]() -> void { peerState->release.open(); });

  struct Calls
  {
    std::mutex mutex;
    std::weak_ptr<mcp::transport::Transport> transport;
    Latch executorEntered;
    Latch nestedSendStarted;
    Latch nestedSendEnded;
    Latch executorStopReturned;
    std::atomic<bool> nestedSendThrew {false};

    [[nodiscard]] auto lockTransport() -> std::shared_ptr<mcp::transport::Transport>
    {
      const std::scoped_lock lock(mutex);
      return transport.lock();
    }
  };
  const auto calls = std::make_shared<Calls>();

  mcp_http::HttpClientOptions exchangeOptions;
  exchangeOptions.endpointUrl = peer.endpointUrl();
  const auto exchanges = std::make_shared<mcp_http::HttpClientRuntime>(std::move(exchangeOptions));

  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = peer.endpointUrl();
  options.enableGetListen = false;
  REQUIRE(options.serializeExecutorCalls);
  options.headerState->setProtocolVersion(mcp::sdk::kProtocolVersion20260728);
  const std::shared_ptr<mcp::transport::Transport> transport = mcp::transport::makeStreamableHttpClientTransport(
    std::move(options),
    [exchanges, calls](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
    {
      if (request.body.find("test/stopper") == std::string::npos)
      {
        return exchanges->execute(request);
      }
      // This call has the turn of the executor. The handler's send has to reach the point
      // where it waits for that turn.
      calls->executorEntered.open();
      static_cast<void>(calls->nestedSendStarted.waitFor(kPeerSafety));
      std::this_thread::sleep_for(std::chrono::milliseconds {100});
      if (const std::shared_ptr<mcp::transport::Transport> owner = calls->lockTransport())
      {
        owner->stop();
      }
      calls->executorStopReturned.open();
      throw std::runtime_error("the transport was stopped inside the executor");
    },
    [calls](const mcp::jsonrpc::Message &message) -> void
    {
      if (!std::holds_alternative<mcp::jsonrpc::Notification>(message) || calls->nestedSendStarted.isOpen())
      {
        return;
      }
      static_cast<void>(calls->executorEntered.waitFor(kPeerSafety));
      const std::shared_ptr<mcp::transport::Transport> owner = calls->lockTransport();
      calls->nestedSendStarted.open();
      if (owner != nullptr)
      {
        try
        {
          owner->send(notificationMessage("notifications/test/nested"));
        }
        catch (const std::exception &)
        {
          calls->nestedSendThrew.store(true);
        }
      }
      calls->nestedSendEnded.open();
    });
  {
    const std::scoped_lock lock(calls->mutex);
    calls->transport = transport;
  }

  transport->start();
  // The handler is called for the notification of the stream, inside this send().
  std::thread listener(
    [transport]() -> void
    {
      try
      {
        transport->send(requestMessage(41, "subscriptions/listen"));
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - the stop ends the stream
      {
      }
    });
  if (!peerState->listenArrived.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("the listen did not reach the peer");
  }
  std::thread stopper(
    [transport]() -> void
    {
      try
      {
        transport->send(requestMessage(42, "test/stopper"));
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - the executor throws once it has stopped the transport
      {
      }
    });

  if (!calls->executorStopReturned.waitFor(kMustHappen + mcp_http::detail::kDefaultSessionTerminationTimeout))
  {
    cm_support::failAndAbandon("stop() inside the RequestExecutor waited for an inbound handler that waited in send() for the turn of that executor");
  }
  const bool nestedEnded = calls->nestedSendEnded.waitFor(kMustHappen);
  peerState->release.open();
  stopper.join();
  listener.join();

  CHECK(nestedEnded);
  CHECK(calls->nestedSendThrew.load());
  CHECK_FALSE(transport->isRunning());
}

TEST_CASE("http transport: a send made inside the RequestExecutor call it would have to wait for throws", "[concurrency][cm]")
{
  ScriptedPeer peer([](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void { answerDefault(request, write); });

  struct Inner
  {
    std::mutex mutex;
    std::weak_ptr<mcp::transport::Transport> transport;
    std::atomic<bool> threw {false};
    Latch ended;
  };
  const auto inner = std::make_shared<Inner>();

  mcp_http::HttpClientOptions exchangeOptions;
  exchangeOptions.endpointUrl = peer.endpointUrl();
  const auto exchanges = std::make_shared<mcp_http::HttpClientRuntime>(std::move(exchangeOptions));

  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = peer.endpointUrl();
  options.enableGetListen = false;
  REQUIRE(options.serializeExecutorCalls);
  const std::shared_ptr<mcp::transport::Transport> transport = mcp::transport::makeStreamableHttpClientTransport(
    std::move(options),
    [exchanges, inner](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
    {
      if (request.body.find("test/outer") != std::string::npos)
      {
        std::shared_ptr<mcp::transport::Transport> owner;
        {
          const std::scoped_lock lock(inner->mutex);
          owner = inner->transport.lock();
        }
        if (owner != nullptr)
        {
          try
          {
            owner->send(notificationMessage("notifications/test/inner"));
          }
          catch (const std::exception &)
          {
            inner->threw.store(true);
          }
        }
        inner->ended.open();
      }
      return exchanges->execute(request);
    },
    [](const mcp::jsonrpc::Message &) -> void {});
  {
    const std::scoped_lock lock(inner->mutex);
    inner->transport = transport;
  }

  transport->start();
  requireReturnsWithin(
    kMustHappen,
    [transport]() -> void { transport->send(requestMessage(2, "test/outer")); },
    []() -> void {},
    "a send() made inside the RequestExecutor waited for the call it was made in");
  CHECK(inner->ended.isOpen());
  CHECK(inner->threw.load());
  transport->stop();
}

TEST_CASE("http transport: stop waits for the inbound handler call that send makes for a message it reads live", "[concurrency][cm]")
{
  const auto peerState = std::make_shared<ListenCancelPeerState>();
  peerState->opensStream.store(true);
  ScriptedPeer peer(listenCancelScript(peerState));

  struct Inbound
  {
    std::atomic<int> calls {0};
    Latch entered;
    Latch release;
  };
  const auto inbound = std::make_shared<Inbound>();
  const ScopeExit cleanup(
    [&peerState, &inbound]() -> void
    {
      inbound->release.open();
      peerState->release.open();
    });

  const std::shared_ptr<mcp::transport::Transport> transport = makeModernPeerTransport(peer,
                                                                                       [inbound](const mcp::jsonrpc::Message &) -> void
                                                                                       {
                                                                                         inbound->calls.fetch_add(1);
                                                                                         inbound->entered.open();
                                                                                         static_cast<void>(inbound->release.waitFor(kPeerSafety));
                                                                                       });
  transport->start();
  std::thread sender(
    [transport]() -> void
    {
      try
      {
        transport->send(requestMessage(41, "subscriptions/listen"));
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - the stop ends the stream
      {
      }
    });
  if (!inbound->entered.waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("send() did not hand the notification of the stream it reads live to the inbound handler");
  }

  const auto stopReturned = std::make_shared<Latch>();
  std::thread stopper(
    [transport, stopReturned]() -> void
    {
      transport->stop();
      stopReturned->open();
    });
  const bool returnedWhileInside = stopReturned->waitFor(std::chrono::milliseconds {300});

  inbound->release.open();
  if (!stopReturned->waitFor(kMustHappen))
  {
    cm_support::failAndAbandon("stop() did not return after the inbound handler call of send() had returned");
  }
  stopper.join();
  sender.join();

  CHECK_FALSE(returnedWhileInside);
  CHECK(inbound->calls.load() == 1);
}

TEST_CASE("http client: a token provider that outlasts the session DELETE is not asked for its context after stop returned", "[concurrency][cm]")
{
  struct State
  {
    std::atomic<bool> armed {false};
    std::atomic<int> contextCalls {0};
    Latch entered;
    Latch release;
    Latch tokenReturned;
  };

  /// Its first accessToken() call after arming returns only when the case releases it.
  class SlowProvider final : public mcp::auth::AccessTokenProvider
  {
  public:
    explicit SlowProvider(std::shared_ptr<State> state)
      : state_(std::move(state))
    {
    }

    [[nodiscard]] auto accessToken() -> std::optional<std::string> override
    {
      if (state_->armed.exchange(false))
      {
        state_->entered.open();
        static_cast<void>(state_->release.waitFor(kPeerSafety));
        state_->tokenReturned.open();
      }
      return std::string("model-token");
    }

    auto handleUnauthorized(const mcp::auth::AccessTokenRejection & /*rejection*/) -> void override {}

    [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override
    {
      state_->contextCalls.fetch_add(1);
      return std::string("model-context");
    }

  private:
    std::shared_ptr<State> state_;
  };

  const auto state = std::make_shared<State>();
  const ScopeExit cleanup([&state]() -> void { state->release.open(); });
  ScriptedPeer peer([](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void { answerDefault(request, write); });
  const std::shared_ptr<Client> client = connectClient(peer.endpointUrl(),
                                                       [state](mcp_http::HttpClientOptions &options) -> void
                                                       {
                                                         options.accessTokenProvider = std::make_shared<SlowProvider>(state);
                                                         options.enableGetListen = false;
                                                         options.sessionTerminationTimeout = std::chrono::milliseconds {200};
                                                       });
  REQUIRE(initializeClient(*client));

  // The next token is the one of the session DELETE; stop() gives that DELETE up after 200 ms.
  state->armed.store(true);
  requireReturnsWithin(
    kMustHappen, [client]() -> void { client->stop(); }, [&state]() -> void { state->release.open(); }, "Client::stop() waited for the token of the session DELETE");
  REQUIRE(state->entered.isOpen());
  CHECK_FALSE(state->tokenReturned.isOpen());

  const int contextCallsAtStop = state->contextCalls.load();
  state->release.open();
  REQUIRE(state->tokenReturned.waitFor(kMustHappen));
  std::this_thread::sleep_for(std::chrono::milliseconds {200});
  CHECK(state->contextCalls.load() == contextCallsAtStop);
}

TEST_CASE("http client: stop inside a RequestExecutor returns while a request handler waits in sendNotification for the turn of the executor", "[concurrency][cm]")
{
  struct State
  {
    std::mutex mutex;
    std::weak_ptr<Client> client;
    Latch executorEntered;
    Latch handlerSending;
    Latch handlerEnded;
    Latch executorStopReturned;
    std::atomic<bool> handlerSendThrew {false};

    [[nodiscard]] auto lockClient() -> std::shared_ptr<Client>
    {
      const std::scoped_lock lock(mutex);
      return client.lock();
    }
  };
  const auto state = std::make_shared<State>();

  const mcp_http::StreamableHttpClient::RequestExecutor executor = [state](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
  {
    mcp_http::ServerResponse response;
    if (request.method == mcp_http::ServerRequestMethod::kGet)
    {
      response.statusCode = 405;
      return response;
    }
    response.statusCode = 200;
    if (request.method != mcp_http::ServerRequestMethod::kPost)
    {
      return response;
    }

    const RpcFields fields = rpcFieldsOf(request.body);
    if (!fields.id.has_value() || fields.method.empty())
    {
      if (fields.method == "notifications/test/stopper")
      {
        // This call has the turn of the executor. The handler's sendNotification() has to
        // reach the point where it waits for that turn.
        state->executorEntered.open();
        static_cast<void>(state->handlerSending.waitFor(kPeerSafety));
        std::this_thread::sleep_for(std::chrono::milliseconds {100});
        if (const std::shared_ptr<Client> owner = state->lockClient())
        {
          owner->stop();
        }
        state->executorStopReturned.open();
      }
      response.statusCode = 202;
      return response;
    }

    mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
    response.body = jsonRpcResultBody(*fields.id, fields.method == "initialize" ? initializeResult() : resultFor(fields.method));
    return response;
  };

  const std::shared_ptr<Client> client = Client::create();
  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:9/mcp";
  options.enableGetListen = false;
  REQUIRE(options.serializeExecutorCalls);
  client->connectHttp(std::move(options), executor);
  client->start();
  {
    const std::scoped_lock lock(state->mutex);
    state->client = client;
  }
  REQUIRE(initializeClient(*client));

  client->registerRequestHandler("test/act",
                                 [state](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<Response>
                                 {
                                   static_cast<void>(state->executorEntered.waitFor(kPeerSafety));
                                   const std::shared_ptr<Client> owner = state->lockClient();
                                   state->handlerSending.open();
                                   if (owner != nullptr)
                                   {
                                     try
                                     {
                                       owner->sendNotification("notifications/test/nested");
                                     }
                                     catch (const std::exception &)
                                     {
                                       state->handlerSendThrew.store(true);
                                     }
                                   }
                                   state->handlerEnded.open();

                                   mcp::jsonrpc::SuccessResponse ok;
                                   ok.id = request.id;
                                   ok.result = JsonValue::object();
                                   std::promise<Response> answer;
                                   answer.set_value(Response {std::move(ok)});
                                   return answer.get_future();
                                 });
  // The handler runs on the handler executor and waits there for the executor call below.
  client->handleMessage(mcp::jsonrpc::RequestContext {}, requestMessage(7, "test/act"));
  std::thread sender(
    [client]() -> void
    {
      try
      {
        client->sendNotification("notifications/test/stopper");
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - the client was stopped inside the executor of this send
      {
      }
    });

  if (!state->executorStopReturned.waitFor(kMustHappen + mcp_http::detail::kDefaultSessionTerminationTimeout))
  {
    cm_support::failAndAbandon("Client::stop() inside the RequestExecutor waited for a request handler that waited in sendNotification() for the turn of that executor");
  }
  sender.join();

  CHECK(state->handlerEnded.waitFor(kMustHappen));
  CHECK(state->handlerSendThrew.load());
}

namespace
{

/// What a CountingProvider was asked, and the call the case holds back.
struct ProviderCalls
{
  std::atomic<int> token {0};
  std::atomic<int> withContext {0};
  std::atomic<int> context {0};
  /// The next accessTokenWithContext() call returns only when the case releases it.
  std::atomic<bool> holdWithContext {false};
  Latch held;
  Latch release;
  Latch heldReturned;
};

/// A provider that overrides accessTokenWithContext() and has no pair to give.
class CountingProvider final : public mcp::auth::AccessTokenProvider
{
public:
  explicit CountingProvider(std::shared_ptr<ProviderCalls> calls)
    : calls_(std::move(calls))
  {
  }

  [[nodiscard]] auto accessToken() -> std::optional<std::string> override
  {
    calls_->token.fetch_add(1);
    return std::string("model-token");
  }

  auto handleUnauthorized(const mcp::auth::AccessTokenRejection & /*rejection*/) -> void override {}

  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override
  {
    calls_->context.fetch_add(1);
    return std::string("model-context");
  }

  [[nodiscard]] auto accessTokenWithContext() -> std::optional<TokenWithContext> override
  {
    calls_->withContext.fetch_add(1);
    if (calls_->holdWithContext.exchange(false))
    {
      calls_->held.open();
      static_cast<void>(calls_->release.waitFor(kPeerSafety));
      calls_->heldReturned.open();
    }
    return std::nullopt;
  }

private:
  std::shared_ptr<ProviderCalls> calls_;
};

}  // namespace

TEST_CASE("http client: the token of the session DELETE is asked for with one accessToken call of the provider", "[concurrency][cm]")
{
  const auto calls = std::make_shared<ProviderCalls>();
  const ScopeExit cleanup([&calls]() -> void { calls->release.open(); });

  const auto deletesWithToken = std::make_shared<std::atomic<int>>(0);
  ScriptedPeer peer(
    [deletesWithToken](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      if (request.method == "DELETE" && request.head.find("Bearer model-token") != std::string::npos)
      {
        deletesWithToken->fetch_add(1);
      }
      answerDefault(request, write);
    });
  const std::shared_ptr<Client> client = connectClient(peer.endpointUrl(),
                                                       [calls](mcp_http::HttpClientOptions &options) -> void
                                                       {
                                                         options.accessTokenProvider = std::make_shared<CountingProvider>(calls);
                                                         options.enableGetListen = false;
                                                       });
  REQUIRE(initializeClient(*client));

  // An accessTokenWithContext() call for the DELETE would outlast the stop, and a call of
  // accessToken() would follow it once stop() has returned.
  calls->holdWithContext.store(true);
  const int tokenCalls = calls->token.load();
  const int withContextCalls = calls->withContext.load();
  const int contextCalls = calls->context.load();
  requireReturnsWithin(kMustHappen, [client]() -> void { client->stop(); }, [&calls]() -> void { calls->release.open(); }, "Client::stop() did not return");

  CHECK(calls->token.load() == tokenCalls + 1);
  CHECK(calls->withContext.load() == withContextCalls);
  CHECK(calls->context.load() == contextCalls);
  CHECK(deletesWithToken->load() == 1);
}

TEST_CASE("http client: a provider call that returns to a stopped client is followed by no other call of the provider", "[concurrency][cm]")
{
  const auto calls = std::make_shared<ProviderCalls>();
  const ScopeExit cleanup([&calls]() -> void { calls->release.open(); });
  ScriptedPeer peer([](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void { answerDefault(request, write); });
  const std::shared_ptr<Client> client = connectClient(peer.endpointUrl(),
                                                       [calls](mcp_http::HttpClientOptions &options) -> void
                                                       {
                                                         options.accessTokenProvider = std::make_shared<CountingProvider>(calls);
                                                         options.enableGetListen = false;
                                                       });
  REQUIRE(initializeClient(*client));

  calls->holdWithContext.store(true);
  const std::future<Response> pending = client->sendRequest("tools/list", JsonValue::object());
  REQUIRE(calls->held.waitFor(kMustHappen));
  const int tokenCalls = calls->token.load();
  const int contextCalls = calls->context.load();

  // The provider call is a hook that stop() waits for; with a timeout it gives up.
  CHECK_FALSE(client->stop(std::chrono::milliseconds {100}));
  calls->release.open();
  REQUIRE(calls->heldReturned.waitFor(kMustHappen));
  std::this_thread::sleep_for(std::chrono::milliseconds {200});
  CHECK(calls->token.load() == tokenCalls);
  CHECK(calls->context.load() == contextCalls);
  CHECK(isReadyWithin(pending, kMustHappen));

  client->stop();
}

namespace
{

/// What the resolver and the address filter of a client were asked, and the resolver call
/// that the case holds back.
struct AddressCalls
{
  /// The next dnsResolver call returns only when the case releases it.
  std::atomic<bool> holdResolver {false};
  /// Set by the case once the stop it looks at has returned.
  std::atomic<bool> stopReturned {false};
  std::atomic<int> filterCalls {0};
  std::atomic<int> resolverCallsAfterStop {0};
  std::atomic<int> filterCallsAfterStop {0};
  Latch held;
  Latch release;
  Latch heldReturned;
  /// What the held call does before it waits for the release. Set before the call is held.
  std::function<void()> insideResolver;
};

/// A client over Client::connectHttp(HttpClientOptions) whose endpoint is a host name: every
/// exchange asks the resolver for its address and then the filter.
auto connectClientByName(const ScriptedPeer &peer, const std::shared_ptr<AddressCalls> &calls) -> std::shared_ptr<Client>
{
  std::string endpointUrl = peer.endpointUrl();
  const std::string literal = "127.0.0.1";
  endpointUrl.replace(endpointUrl.find(literal), literal.size(), "model-peer.test");
  return connectClient(endpointUrl,
                       [calls](mcp_http::HttpClientOptions &options) -> void
                       {
                         options.enableGetListen = false;
                         options.dnsResolver = [calls](std::string_view) -> std::vector<std::string>
                         {
                           if (calls->stopReturned.load())
                           {
                             calls->resolverCallsAfterStop.fetch_add(1);
                           }
                           if (calls->holdResolver.exchange(false))
                           {
                             calls->held.open();
                             if (calls->insideResolver)
                             {
                               calls->insideResolver();
                             }
                             static_cast<void>(calls->release.waitFor(kPeerSafety));
                             calls->heldReturned.open();
                           }
                           return {"127.0.0.1"};
                         };
                         options.addressFilter = [calls](std::string_view) -> bool
                         {
                           calls->filterCalls.fetch_add(1);
                           if (calls->stopReturned.load())
                           {
                             calls->filterCallsAfterStop.fetch_add(1);
                           }
                           return true;
                         };
                       });
}

}  // namespace

TEST_CASE("http client: stop waits for a dnsResolver call on the blocking executor and the exchange it ended does not ask the filter", "[concurrency][cm]")
{
  bool timeoutFirst = false;
  SECTION("stop from another thread")
  {
    timeoutFirst = false;
  }
  SECTION("stop with a timeout gives up first")
  {
    timeoutFirst = true;
  }

  const auto calls = std::make_shared<AddressCalls>();
  const ScopeExit cleanup([&calls]() -> void { calls->release.open(); });
  ScriptedPeer peer([](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void { answerDefault(request, write); });
  const std::shared_ptr<Client> client = connectClientByName(peer, calls);
  REQUIRE(initializeClient(*client));

  // The exchange of this request asks the resolver on the blocking executor of the runtime.
  calls->holdResolver.store(true);
  const std::future<Response> pending = client->sendRequest("tools/list", JsonValue::object());
  REQUIRE(calls->held.waitFor(kMustHappen));

  if (timeoutFirst)
  {
    CHECK_FALSE(client->stop(std::chrono::milliseconds {100}));
  }

  const auto stopReturned = std::make_shared<Latch>();
  std::thread stopper(
    [client, calls, stopReturned]() -> void
    {
      client->stop();
      calls->stopReturned.store(true);
      stopReturned->open();
    });
  const bool returnedWhileInside = stopReturned->waitFor(std::chrono::milliseconds {300});

  const int filterCallsAtRelease = calls->filterCalls.load();
  calls->release.open();
  if (!stopReturned->waitFor(kMustHappen + mcp_http::detail::kDefaultSessionTerminationTimeout))
  {
    cm_support::failAndAbandon("Client::stop() did not return after the dnsResolver call it waited for had returned");
  }
  stopper.join();
  REQUIRE(calls->heldReturned.waitFor(kMustHappen));
  std::this_thread::sleep_for(std::chrono::milliseconds {200});

  CHECK_FALSE(returnedWhileInside);
  // One call of the filter since: for the exchange of the session DELETE, not for the one
  // that the stop ended.
  CHECK(calls->filterCalls.load() == filterCallsAtRelease + 1);
  CHECK(calls->resolverCallsAfterStop.load() == 0);
  CHECK(calls->filterCallsAfterStop.load() == 0);
  CHECK(isReadyWithin(pending, kMustHappen));
}

TEST_CASE("http client: stop called inside dnsResolver returns while another thread is stopping the client", "[concurrency][cm]")
{
  struct Inside
  {
    std::weak_ptr<Client> client;
    Latch otherStopStarted;
    Latch stopReturned;
  };
  const auto inside = std::make_shared<Inside>();
  const auto calls = std::make_shared<AddressCalls>();
  // The held call returns as soon as its own stop has.
  calls->release.open();
  ScriptedPeer peer([](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void { answerDefault(request, write); });
  const std::shared_ptr<Client> client = connectClientByName(peer, calls);
  REQUIRE(initializeClient(*client));

  inside->client = client;
  calls->insideResolver = [inside]() -> void
  {
    static_cast<void>(inside->otherStopStarted.waitFor(kMustHappen));
    // The other stop has to reach the point where it waits for this call.
    std::this_thread::sleep_for(std::chrono::milliseconds {200});
    if (const std::shared_ptr<Client> owner = inside->client.lock())
    {
      owner->stop();
    }
    inside->stopReturned.open();
  };
  calls->holdResolver.store(true);
  const std::future<Response> pending = client->sendRequest("tools/list", JsonValue::object());
  REQUIRE(calls->held.waitFor(kMustHappen));

  requireReturnsWithin(
    kMustHappen + mcp_http::detail::kDefaultSessionTerminationTimeout,
    [client, inside]() -> void
    {
      inside->otherStopStarted.open();
      client->stop();
    },
    []() -> void {},
    "Client::stop() did not return while dnsResolver was calling stop() too");

  CHECK(inside->stopReturned.waitFor(kMustHappen));
  CHECK(isReadyWithin(pending, kMustHappen));
}

TEST_CASE("http transport: a send made inside the executor call of a legacy HTTP+SSE send throws", "[concurrency][cm]")
{
  struct Inner
  {
    std::mutex mutex;
    std::weak_ptr<mcp::transport::Transport> transport;
    std::atomic<bool> threw {false};
    Latch ended;
  };
  const auto inner = std::make_shared<Inner>();

  // A legacy HTTP+SSE server: no Streamable HTTP endpoint at /mcp, an SSE stream that names /rpc.
  const mcp_http::StreamableHttpClient::RequestExecutor executor = [inner](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
  {
    mcp_http::ServerResponse response;
    response.statusCode = 200;
    if (request.method == mcp_http::ServerRequestMethod::kGet)
    {
      mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
      response.body = "event: endpoint\ndata: /rpc\n\n";
      return response;
    }
    if (request.method != mcp_http::ServerRequestMethod::kPost)
    {
      return response;
    }

    const RpcFields fields = rpcFieldsOf(request.body);
    if (request.path == "/mcp")
    {
      response.statusCode = 404;
      return response;
    }
    if (fields.method == "test/outer")
    {
      // This call is made by a legacy send, which has the turn of the legacy sends.
      std::shared_ptr<mcp::transport::Transport> owner;
      {
        const std::scoped_lock lock(inner->mutex);
        owner = inner->transport.lock();
      }
      if (owner != nullptr)
      {
        try
        {
          owner->send(notificationMessage("notifications/test/inner"));
        }
        catch (const std::exception &)
        {
          inner->threw.store(true);
        }
      }
      inner->ended.open();
    }
    if (!fields.id.has_value())
    {
      response.statusCode = 202;
      return response;
    }

    mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
    response.body = jsonRpcResultBody(*fields.id, fields.method == "initialize" ? initializeResult() : resultFor(fields.method));
    return response;
  };

  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:9/mcp";
  options.enableLegacyHttpSseFallback = true;
  options.enableGetListen = false;
  REQUIRE(options.serializeExecutorCalls);
  const std::shared_ptr<mcp::transport::Transport> transport =
    mcp::transport::makeStreamableHttpClientTransport(std::move(options), executor, [](const mcp::jsonrpc::Message &) -> void {});
  {
    const std::scoped_lock lock(inner->mutex);
    inner->transport = transport;
  }

  transport->start();
  requireReturnsWithin(
    kMustHappen,
    [transport]() -> void
    {
      transport->send(requestMessage(1, "initialize"));
      transport->send(requestMessage(2, "test/outer"));
    },
    []() -> void {},
    "a send() made inside the executor call of a legacy HTTP+SSE send waited for that send");
  CHECK(inner->ended.isOpen());
  CHECK(inner->threw.load());
  transport->stop();
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
