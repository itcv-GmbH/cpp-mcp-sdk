// Regressions for the HTTP client rows of the gap inventory
// (.mydocs/plans/plan-concurrency-model.md, Appendix A: G-03, G-09, G-10, G-12,
// G-29, G-32; audit: .docs/requirements/concurrency-audit-2026-12-06/http-client-transport.md).
//
// Every case asserts the behaviour the plan wants after its fix (sections 6.8
// and 8.8). Cases tagged [cm-prefix] do not pass on today's code.
//
// The client cases run Client::connectHttp(HttpClientOptions), the wiring an
// application uses (serializeExecutorCalls keeps its default, true), against
// ScriptedPeer, a loopback HTTP/1.1 peer whose every answer the case controls.
// The "serializeExecutorCalls off" cases run the same runtime with the option
// off; they show that the option's default is what the prefix cases trip on.

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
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

#include <boost/asio/buffer.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/client/client.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/request_options.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/transport/http/header_utils.hpp>
#include <mcp/transport/http/http_client_options.hpp>
#include <mcp/transport/http/http_client_runtime.hpp>
#include <mcp/transport/http/request_cancellation.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>
#include <mcp/transport/http/sse_stream_channel.hpp>
#include <mcp/transport/http/streamable_http_client.hpp>
#include <mcp/transport/http/streamable_http_client_options.hpp>
#include <mcp/transport/streamable_http_client_transport.hpp>
#include <mcp/transport/transport.hpp>

#include "cm_support.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

namespace asio = boost::asio;
namespace mcp_http = mcp::transport::http;
using mcp::jsonrpc::JsonValue;

/// Bound for an effect that must happen.
constexpr std::chrono::milliseconds kMustHappen {5000};
/// Margin the plan allows on top of a configured wait (plan section 8.8).
constexpr std::chrono::milliseconds kBound {2000};
/// The plan's default sessionTerminationTimeout (plan section 6.8).
constexpr std::chrono::milliseconds kSessionTerminationTimeout {2000};
/// Timeout of the requests that time out.
constexpr std::chrono::milliseconds kRequestTimeout {300};
/// Safety net of every wait inside a scripted peer or executor; the cases release them long before.
constexpr std::chrono::milliseconds kPeerSafety {30000};

constexpr std::string_view kListenFailure = "gap: the listen GET failed";
constexpr std::string_view kUnusedEndpoint = "http://127.0.0.1:9/mcp";

/// One-shot latch with bounded waits.
class Latch
{
public:
  auto open() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      open_ = true;
    }
    cv_.notify_all();
  }

  [[nodiscard]] auto isOpen() const -> bool
  {
    const std::scoped_lock lock(mutex_);
    return open_;
  }

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit) const -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, limit, [this]() -> bool { return open_; });
  }

private:
  mutable std::mutex mutex_;
  mutable std::condition_variable cv_;
  bool open_ = false;
};

/// Runs its function when the scope ends, also while a failed REQUIRE unwinds.
class ScopeExit
{
public:
  explicit ScopeExit(std::function<void()> onExit)
    : onExit_(std::move(onExit))
  {
  }

  ~ScopeExit()
  {
    try
    {
      onExit_();
    }
    catch (...)  // NOLINT(bugprone-empty-catch) - cleanup must not throw from a destructor
    {
    }
  }

  ScopeExit(const ScopeExit &) = delete;
  ScopeExit(ScopeExit &&) = delete;
  auto operator=(const ScopeExit &) -> ScopeExit & = delete;
  auto operator=(ScopeExit &&) -> ScopeExit & = delete;

private:
  std::function<void()> onExit_;
};

/// Waits until `predicate` holds, checking it every millisecond, for at most `limit`.
template<typename Predicate>
[[nodiscard]] auto eventually(Predicate predicate, std::chrono::milliseconds limit = kMustHappen) -> bool
{
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (!predicate())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

/// Runs `call` through cm_support::completesWithin(). When it is still running after `limit`, runs `release` (which must
/// make it return), waits for it to return and fails the case; when even that does not end it, abandons the process.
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

// ---------------------------------------------------------------------------
// JSON-RPC helpers
// ---------------------------------------------------------------------------

struct RpcFields
{
  std::string method;
  std::optional<JsonValue> id;
};

auto rpcFieldsOf(const std::string &body) -> RpcFields
{
  RpcFields fields;
  if (body.empty())
  {
    return fields;
  }

  try
  {
    const JsonValue document = JsonValue::parse(body);
    if (!document.is_object())
    {
      return fields;
    }
    if (document.contains("method") && document.at("method").is_string())
    {
      fields.method = document.at("method").as<std::string>();
    }
    if (document.contains("id"))
    {
      fields.id = document.at("id");
    }
  }
  catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - a body that is not JSON has no JSON-RPC fields
  {
  }
  return fields;
}

auto jsonRpcResultBody(const JsonValue &id, JsonValue result) -> std::string
{
  JsonValue document = JsonValue::object();
  document["jsonrpc"] = "2.0";
  document["id"] = id;
  document["result"] = std::move(result);
  return document.to_string();
}

auto initializeResult() -> JsonValue
{
  JsonValue result = JsonValue::object();
  result["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  result["capabilities"] = JsonValue::object();
  result["serverInfo"] = JsonValue::object();
  result["serverInfo"]["name"] = "gap-peer";
  result["serverInfo"]["version"] = "1.0.0";
  return result;
}

/// Result of a non-initialize request: an empty list for the list methods.
auto resultFor(std::string_view method) -> JsonValue
{
  JsonValue result = JsonValue::object();
  if (method == "tools/list")
  {
    result["tools"] = JsonValue::array();
  }
  else if (method == "prompts/list")
  {
    result["prompts"] = JsonValue::array();
  }
  return result;
}

auto requestMessage(std::int64_t id, std::string method) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::move(method);
  request.params = JsonValue::object();
  return mcp::jsonrpc::Message {std::move(request)};
}

auto notificationMessage(std::string method) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Notification notification;
  notification.method = std::move(method);
  return mcp::jsonrpc::Message {std::move(notification)};
}

// ---------------------------------------------------------------------------
// ScriptedPeer: a loopback HTTP/1.1 peer driven by the case
// ---------------------------------------------------------------------------

struct PeerRequest
{
  std::string method;
  std::string target;
  std::string body;
  std::string rpcMethod;
  std::optional<JsonValue> rpcId;

  [[nodiscard]] auto isPost(std::string_view jsonRpcMethod) const -> bool { return method == "POST" && rpcMethod == jsonRpcMethod; }
};

auto equalsIgnoreCase(std::string_view left, std::string_view right) -> bool
{
  if (left.size() != right.size())
  {
    return false;
  }
  for (std::size_t index = 0; index < left.size(); ++index)
  {
    if (std::tolower(static_cast<unsigned char>(left[index])) != std::tolower(static_cast<unsigned char>(right[index])))
    {
      return false;
    }
  }
  return true;
}

auto trimmed(std::string_view text) -> std::string_view
{
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
  {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
  {
    text.remove_suffix(1);
  }
  return text;
}

/// Fills method and target from the request head; returns its Content-Length.
auto parseRequestHead(std::string_view head, PeerRequest &request) -> std::size_t
{
  const std::size_t lineEnd = std::min(head.find("\r\n"), head.size());
  const std::string_view requestLine = head.substr(0, lineEnd);
  const std::size_t firstSpace = requestLine.find(' ');
  const std::size_t secondSpace = requestLine.find(' ', firstSpace + 1);
  request.method = std::string(requestLine.substr(0, firstSpace));
  request.target = std::string(requestLine.substr(firstSpace + 1, secondSpace - firstSpace - 1));

  std::size_t contentLength = 0;
  std::size_t cursor = lineEnd + 2;
  while (cursor < head.size())
  {
    const std::size_t next = std::min(head.find("\r\n", cursor), head.size());
    const std::string_view line = head.substr(cursor, next - cursor);
    const std::size_t colon = line.find(':');
    if (colon != std::string_view::npos && equalsIgnoreCase(trimmed(line.substr(0, colon)), "content-length"))
    {
      contentLength = static_cast<std::size_t>(std::stoull(std::string(trimmed(line.substr(colon + 1)))));
    }
    cursor = next + 2;
  }
  return contentLength;
}

auto rawResponse(unsigned status, std::string_view reason, std::string_view headers = {}, std::string_view body = {}) -> std::string
{
  std::string out = "HTTP/1.1 " + std::to_string(status) + " " + std::string(reason) + "\r\n";
  out += headers;
  out += "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
  out += body;
  return out;
}

auto rawJsonRpcResult(const PeerRequest &request, JsonValue result, std::string_view extraHeaders = {}) -> std::string
{
  return rawResponse(
    200, "OK", "Content-Type: application/json\r\n" + std::string(extraHeaders), jsonRpcResultBody(request.rpcId.value_or(JsonValue::object()), std::move(result)));
}

/// Head of an SSE response that stays open (chunked framing, no Content-Length).
constexpr std::string_view kOpenEventStreamHead = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nTransfer-Encoding: chunked\r\n\r\n";
constexpr std::string_view kLastChunk = "0\r\n\r\n";

auto chunk(std::string_view data) -> std::string
{
  std::array<char, 32> size {};
  const int written = std::snprintf(size.data(), size.size(), "%zx", data.size());
  return std::string(size.data(), static_cast<std::size_t>(written)) + "\r\n" + std::string(data) + "\r\n";
}

class ScriptedPeer
{
public:
  using Writer = std::function<void(std::string_view)>;
  /// Answers one request on the connection's own thread; may block on the case's latches. The
  /// connection is closed when it returns.
  using Script = std::function<void(const PeerRequest &, const Writer &)>;

  explicit ScriptedPeer(Script script)
    : script_(std::move(script))
    , acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0))
    , port_(acceptor_.local_endpoint().port())
  {
    acceptThread_ = std::thread([this]() -> void { acceptLoop(); });
  }

  ~ScriptedPeer() { stop(); }

  ScriptedPeer(const ScriptedPeer &) = delete;
  ScriptedPeer(ScriptedPeer &&) = delete;
  auto operator=(const ScriptedPeer &) -> ScriptedPeer & = delete;
  auto operator=(ScriptedPeer &&) -> ScriptedPeer & = delete;

  [[nodiscard]] auto endpointUrl() const -> std::string { return "http://127.0.0.1:" + std::to_string(port_) + "/mcp"; }

  auto stop() -> void
  {
    if (stopping_.exchange(true))
    {
      return;
    }

    {
      // Wakes the blocking accept().
      boost::system::error_code ignored;
      asio::ip::tcp::socket waker(io_);
      waker.connect(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), port_), ignored);
      acceptThread_.join();
    }

    std::vector<std::thread> threads;
    {
      const std::scoped_lock lock(mutex_);
      for (const std::shared_ptr<Connection> &connection : connections_)
      {
        const std::scoped_lock connectionLock(connection->mutex);
        if (!connection->closed)
        {
          boost::system::error_code ignored;
          connection->socket.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
        }
      }
      threads = std::move(threads_);
    }
    for (std::thread &thread : threads)
    {
      thread.join();
    }
  }

private:
  struct Connection
  {
    explicit Connection(asio::io_context &io)
      : socket(io)
    {
    }

    asio::ip::tcp::socket socket;
    std::mutex mutex;
    bool closed = false;
  };

  auto acceptLoop() -> void
  {
    while (true)
    {
      auto connection = std::make_shared<Connection>(io_);
      boost::system::error_code error;
      acceptor_.accept(connection->socket, error);
      if (stopping_.load() || error)
      {
        return;
      }

      const std::scoped_lock lock(mutex_);
      connections_.push_back(connection);
      threads_.emplace_back([this, connection]() -> void { serve(*connection); });
    }
  }

  auto serve(Connection &connection) -> void
  {
    const ScopeExit close(
      [&connection]() -> void
      {
        const std::scoped_lock lock(connection.mutex);
        boost::system::error_code ignored;
        connection.socket.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
        connection.socket.close(ignored);
        connection.closed = true;
      });

    std::string received;
    std::array<char, 4096> scratch {};
    const auto readMore = [&connection, &received, &scratch]() -> bool
    {
      boost::system::error_code error;
      const std::size_t bytes = connection.socket.read_some(asio::buffer(scratch), error);
      if (error)
      {
        return false;
      }
      received.append(scratch.data(), bytes);
      return true;
    };

    std::size_t headEnd = std::string::npos;
    while ((headEnd = received.find("\r\n\r\n")) == std::string::npos)
    {
      if (!readMore())
      {
        return;
      }
    }

    PeerRequest request;
    const std::size_t contentLength = parseRequestHead(std::string_view(received).substr(0, headEnd), request);
    const std::size_t total = headEnd + 4 + contentLength;
    while (received.size() < total)
    {
      if (!readMore())
      {
        return;
      }
    }
    request.body = received.substr(headEnd + 4, contentLength);
    RpcFields fields = rpcFieldsOf(request.body);
    request.rpcMethod = std::move(fields.method);
    request.rpcId = std::move(fields.id);

    const Writer write = [&connection](std::string_view bytes) -> void
    {
      boost::system::error_code ignored;
      asio::write(connection.socket, asio::buffer(bytes.data(), bytes.size()), ignored);
    };
    try
    {
      script_(request, write);
    }
    catch (...)  // NOLINT(bugprone-empty-catch) - a script failure only ends this connection
    {
    }
  }

  Script script_;
  asio::io_context io_;
  asio::ip::tcp::acceptor acceptor_;
  std::uint16_t port_ = 0;
  std::atomic<bool> stopping_ {false};
  std::mutex mutex_;
  std::vector<std::shared_ptr<Connection>> connections_;
  std::vector<std::thread> threads_;
  std::thread acceptThread_;
};

/// Answers what every client case needs: initialize (with a session), notifications (202), other requests (their
/// result), the session DELETE (200) and GET (405).
auto answerDefault(const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
{
  if (request.isPost("initialize"))
  {
    write(rawJsonRpcResult(request, initializeResult(), "Mcp-Session-Id: gap-session\r\n"));
    return;
  }
  if (request.method == "POST" && !request.rpcId.has_value())
  {
    write(rawResponse(202, "Accepted"));
    return;
  }
  if (request.method == "POST")
  {
    write(rawJsonRpcResult(request, resultFor(request.rpcMethod)));
    return;
  }
  if (request.method == "DELETE")
  {
    write(rawResponse(200, "OK"));
    return;
  }
  write(rawResponse(405, "Method Not Allowed"));
}

// ---------------------------------------------------------------------------
// Client wiring
// ---------------------------------------------------------------------------

enum class ClientWiring : std::uint8_t
{
  /// Client::connectHttp(HttpClientOptions): what an application uses; serializeExecutorCalls keeps its default (true).
  kDefault,
  /// Client::connectHttp(StreamableHttpClientOptions, executor) over the same HttpClientRuntime, serializeExecutorCalls off.
  kUnserialized,
};

auto connectClient(const std::string &endpointUrl, ClientWiring wiring) -> std::shared_ptr<mcp::client::Client>
{
  auto client = mcp::client::Client::create();
  mcp_http::HttpClientOptions runtimeOptions;
  runtimeOptions.endpointUrl = endpointUrl;
  if (wiring == ClientWiring::kDefault)
  {
    client->connectHttp(runtimeOptions);
  }
  else
  {
    auto runtime = std::make_shared<mcp_http::HttpClientRuntime>(std::move(runtimeOptions));
    mcp_http::StreamableHttpClientOptions options;
    options.endpointUrl = endpointUrl;
    options.serializeExecutorCalls = false;
    client->connectHttp(std::move(options), [runtime](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return runtime->execute(request); });
  }
  client->start();
  return client;
}

[[nodiscard]] auto initializeClient(mcp::client::Client &client) -> bool
{
  std::future<mcp::jsonrpc::Response> initialized = client.initialize();
  return initialized.wait_for(kMustHappen) == std::future_status::ready && std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized.get());
}

/// Calls Client::sendRequest() on its own thread: today it blocks its caller for the whole exchange.
class RequestOnThread
{
public:
  RequestOnThread(std::shared_ptr<mcp::client::Client> client, std::string method, mcp::lifecycle::session::RequestOptions options)
    : handed_(handoff_.get_future())
  {
    thread_ = std::thread(
      [this, client = std::move(client), method = std::move(method), options = std::move(options)]() mutable -> void
      {
        try
        {
          handoff_.set_value(client->sendRequest(std::move(method), JsonValue::object(), std::move(options)));
        }
        catch (...)
        {
          handoff_.set_exception(std::current_exception());
        }
      });
  }

  ~RequestOnThread() { join(); }

  RequestOnThread(const RequestOnThread &) = delete;
  RequestOnThread(RequestOnThread &&) = delete;
  auto operator=(const RequestOnThread &) -> RequestOnThread & = delete;
  auto operator=(RequestOnThread &&) -> RequestOnThread & = delete;

  /// True when sendRequest() has returned its future and that future is ready, both within `limit`.
  [[nodiscard]] auto readyWithin(std::chrono::milliseconds limit) -> bool
  {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    if (!future_.has_value())
    {
      if (handed_.wait_until(deadline) != std::future_status::ready)
      {
        return false;
      }
      future_ = handed_.get();
    }
    return future_->wait_until(deadline) == std::future_status::ready;
  }

  /// The response; only after readyWithin() returned true.
  [[nodiscard]] auto response() -> mcp::jsonrpc::Response { return future_->get(); }

  auto join() -> void
  {
    if (thread_.joinable())
    {
      thread_.join();
    }
  }

private:
  std::promise<std::future<mcp::jsonrpc::Response>> handoff_;
  std::future<std::future<mcp::jsonrpc::Response>> handed_;
  std::optional<std::future<mcp::jsonrpc::Response>> future_;
  std::thread thread_;
};

/// Peer that holds the first `tools/list` exchange open until released.
struct HeldRequestPeerState
{
  Latch victimParked;
  Latch releaseVictim;
  Latch cancelArrived;
  std::atomic<bool> cancelArrivedWhileVictimOpen {false};
  Latch secondArrived;
  std::atomic<bool> secondArrivedWhileVictimOpen {false};
  Latch deleteArrived;
};

auto heldRequestScript(const std::shared_ptr<HeldRequestPeerState> &state) -> ScriptedPeer::Script
{
  return [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
  {
    if (request.isPost("tools/list"))
    {
      state->victimParked.open();
      static_cast<void>(state->releaseVictim.waitFor(kPeerSafety));
      write(rawJsonRpcResult(request, resultFor(request.rpcMethod)));
      return;
    }
    if (request.isPost("notifications/cancelled"))
    {
      state->cancelArrivedWhileVictimOpen.store(!state->releaseVictim.isOpen());
      state->cancelArrived.open();
    }
    if (request.isPost("prompts/list"))
    {
      state->secondArrivedWhileVictimOpen.store(!state->releaseVictim.isOpen());
      state->secondArrived.open();
    }
    if (request.method == "DELETE")
    {
      state->deleteArrived.open();
    }
    answerDefault(request, write);
  };
}

/// Peer that holds the first GET (the listen stream) open until released; later GETs get 405.
struct HeldListenPeerState
{
  std::atomic<std::size_t> gets {0};
  Latch getHeld;
  Latch releaseGet;
  Latch deleteArrived;
};

auto heldListenScript(const std::shared_ptr<HeldListenPeerState> &state) -> ScriptedPeer::Script
{
  return [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
  {
    if (request.method == "GET" && state->gets.fetch_add(1) == 0)
    {
      write(std::string(kOpenEventStreamHead) + chunk(": held open\n\n"));
      state->getHeld.open();
      static_cast<void>(state->releaseGet.waitFor(kPeerSafety));
      write(kLastChunk);
      return;
    }
    if (request.method == "DELETE")
    {
      state->deleteArrived.open();
    }
    answerDefault(request, write);
  };
}

auto timedOutRequestOptions() -> mcp::lifecycle::session::RequestOptions
{
  mcp::lifecycle::session::RequestOptions options;
  options.timeout = kRequestTimeout;
  return options;
}

/// G-03 (a), cancel half: the timeout's notifications/cancelled reaches the peer while the timed-out exchange is open.
auto checkCancelReachesPeerWhileExchangeOpen(ClientWiring wiring) -> void
{
  const auto state = std::make_shared<HeldRequestPeerState>();
  ScriptedPeer peer(heldRequestScript(state));
  const auto client = connectClient(peer.endpointUrl(), wiring);
  REQUIRE(initializeClient(*client));

  RequestOnThread request(client, "tools/list", timedOutRequestOptions());
  const ScopeExit cleanup(
    [&state, &request, &client]() -> void
    {
      state->releaseVictim.open();
      request.join();
      client->stop();
    });

  REQUIRE(state->victimParked.waitFor(kMustHappen));
  const bool cancelArrived = state->cancelArrived.waitFor(kRequestTimeout + kBound);
  CHECK(cancelArrived);
  CHECK(state->cancelArrivedWhileVictimOpen.load());
}

/// G-03 (b): a request the peer answers at once is ready while an earlier one is still open.
auto checkSecondRequestReadyWhileFirstOpen(ClientWiring wiring) -> void
{
  const auto state = std::make_shared<HeldRequestPeerState>();
  ScriptedPeer peer(heldRequestScript(state));
  const auto client = connectClient(peer.endpointUrl(), wiring);
  REQUIRE(initializeClient(*client));

  RequestOnThread first(client, "tools/list", {});
  std::optional<RequestOnThread> second;
  const ScopeExit cleanup(
    [&state, &first, &second, &client]() -> void
    {
      state->releaseVictim.open();
      first.join();
      if (second.has_value())
      {
        second->join();
      }
      client->stop();
    });

  REQUIRE(state->victimParked.waitFor(kMustHappen));
  second.emplace(client, "prompts/list", mcp::lifecycle::session::RequestOptions {});

  const bool secondReady = second->readyWithin(kBound);
  CHECK(secondReady);
  CHECK(state->secondArrivedWhileVictimOpen.load());
  CHECK_FALSE(first.readyWithin(std::chrono::milliseconds(0)));
}

/// G-03 (c): a request is answered while the peer keeps the GET listen stream open.
auto checkRequestAnsweredWhileListenStreamHeld(ClientWiring wiring) -> void
{
  const auto state = std::make_shared<HeldListenPeerState>();
  ScriptedPeer peer(heldListenScript(state));
  const auto client = connectClient(peer.endpointUrl(), wiring);
  REQUIRE(initializeClient(*client));
  const ScopeExit releaseGet([&state]() -> void { state->releaseGet.open(); });
  REQUIRE(state->getHeld.waitFor(kMustHappen));

  RequestOnThread request(client, "tools/list", {});
  const ScopeExit cleanup(
    [&state, &request, &client]() -> void
    {
      state->releaseGet.open();
      request.join();
      client->stop();
    });

  const bool ready = request.readyWithin(kBound);
  CHECK(ready);
  CHECK_FALSE(state->releaseGet.isOpen());
}

// ---------------------------------------------------------------------------
// Scripted RequestExecutor for the transport cases
// ---------------------------------------------------------------------------

enum class FirstListenAnswer : std::uint8_t
{
  kThrow,
  kNotFound,
  kMethodNotAllowed,
};

auto statusResponse(std::uint16_t status) -> mcp_http::ServerResponse
{
  mcp_http::ServerResponse response;
  response.statusCode = status;
  return response;
}

auto jsonRpcResponse(const JsonValue &id, JsonValue result, const std::optional<std::string> &sessionId = std::nullopt) -> mcp_http::ServerResponse
{
  mcp_http::ServerResponse response;
  response.statusCode = 200;
  mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
  if (sessionId.has_value())
  {
    mcp_http::setHeader(response.headers, mcp_http::kHeaderMcpSessionId, *sessionId);
  }
  response.body = jsonRpcResultBody(id, std::move(result));
  return response;
}

/// Executor log and the first GET's answer; later GETs get 405, so a run of the listen loop ends after one more GET.
struct ExecutorState
{
  explicit ExecutorState(FirstListenAnswer answer)
    : firstGet(answer)
  {
  }

  [[nodiscard]] auto waitForGets(std::size_t count, std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, limit, [this, count]() -> bool { return gets >= count; });
  }

  const FirstListenAnswer firstGet;
  std::mutex mutex;
  std::condition_variable changed;
  std::size_t gets = 0;
  std::size_t initializes = 0;
};

auto scriptedExecutor(const std::shared_ptr<ExecutorState> &state) -> mcp_http::StreamableHttpClient::RequestExecutor
{
  return [state](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
  {
    if (request.method == mcp_http::ServerRequestMethod::kGet)
    {
      std::size_t index = 0;
      {
        const std::scoped_lock lock(state->mutex);
        index = ++state->gets;
      }
      state->changed.notify_all();
      if (index > 1)
      {
        return statusResponse(405);
      }
      switch (state->firstGet)
      {
        case FirstListenAnswer::kThrow:
          throw std::runtime_error(std::string(kListenFailure));
        case FirstListenAnswer::kNotFound:
          return statusResponse(404);
        case FirstListenAnswer::kMethodNotAllowed:
          return statusResponse(405);
      }
      return statusResponse(405);
    }

    if (request.method == mcp_http::ServerRequestMethod::kDelete)
    {
      return statusResponse(200);
    }

    const RpcFields fields = rpcFieldsOf(request.body);
    if (!fields.id.has_value())
    {
      return statusResponse(202);
    }
    if (fields.method == "initialize")
    {
      std::size_t index = 0;
      {
        const std::scoped_lock lock(state->mutex);
        index = ++state->initializes;
      }
      return jsonRpcResponse(*fields.id, initializeResult(), "gap-session-" + std::to_string(index));
    }
    return jsonRpcResponse(*fields.id, resultFor(fields.method));
  };
}

auto transportOptions() -> mcp_http::StreamableHttpClientOptions
{
  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = std::string(kUnusedEndpoint);
  return options;
}

auto makeTransport(const std::shared_ptr<ExecutorState> &state, mcp_http::StreamableHttpClientOptions options) -> std::shared_ptr<mcp::transport::Transport>
{
  return mcp::transport::makeStreamableHttpClientTransport(std::move(options), scriptedExecutor(state), [](const mcp::jsonrpc::Message &) -> void {});
}

/// The initialize handshake as the Client sends it; notifications/initialized starts the GET listen loop.
auto initializeTransport(mcp::transport::Transport &transport, std::int64_t id) -> void
{
  transport.send(requestMessage(id, "initialize"));
  transport.send(notificationMessage("notifications/initialized"));
}

}  // namespace

// ---------------------------------------------------------------------------
// G-03: requestExecutorMutex spans a whole exchange and is on by default
// ---------------------------------------------------------------------------

TEST_CASE("HTTP client: a timed-out request's future is ready while the peer still holds its exchange open", "[concurrency][gap][cm-prefix][GAP-P-201]")
{
  const auto state = std::make_shared<HeldRequestPeerState>();
  ScriptedPeer peer(heldRequestScript(state));
  const auto client = connectClient(peer.endpointUrl(), ClientWiring::kDefault);
  REQUIRE(initializeClient(*client));

  RequestOnThread request(client, "tools/list", timedOutRequestOptions());
  const ScopeExit cleanup(
    [&state, &request, &client]() -> void
    {
      state->releaseVictim.open();
      request.join();
      client->stop();
    });

  REQUIRE(state->victimParked.waitFor(kMustHappen));
  const bool ready = request.readyWithin(kRequestTimeout + kBound);
  REQUIRE(ready);
  CHECK_FALSE(state->releaseVictim.isOpen());
  CHECK(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(request.response()));
}

TEST_CASE("HTTP client: the cancel of a timed-out request reaches the peer while its exchange is still open", "[concurrency][gap][cm-prefix][GAP-P-202]")
{
  checkCancelReachesPeerWhileExchangeOpen(ClientWiring::kDefault);
}

TEST_CASE("HTTP client: with serializeExecutorCalls off, the cancel of a timed-out request reaches the peer while its exchange is still open", "[concurrency][gap][GAP-P-203]")
{
  checkCancelReachesPeerWhileExchangeOpen(ClientWiring::kUnserialized);
}

TEST_CASE("HTTP client: a request the peer answers at once is ready while an earlier request is still open", "[concurrency][gap][cm-prefix][GAP-P-204]")
{
  checkSecondRequestReadyWhileFirstOpen(ClientWiring::kDefault);
}

TEST_CASE("HTTP client: a request is answered while the peer holds the GET listen stream open", "[concurrency][gap][cm-prefix][GAP-P-205]")
{
  checkRequestAnsweredWhileListenStreamHeld(ClientWiring::kDefault);
}

TEST_CASE("HTTP client: stop() returns while the peer holds a request exchange open", "[concurrency][gap][GAP-P-206]")
{
  const auto state = std::make_shared<HeldRequestPeerState>();
  ScriptedPeer peer(heldRequestScript(state));
  const auto client = connectClient(peer.endpointUrl(), ClientWiring::kDefault);
  REQUIRE(initializeClient(*client));

  RequestOnThread request(client, "tools/list", {});
  const ScopeExit cleanup(
    [&state, &request, &client]() -> void
    {
      state->releaseVictim.open();
      request.join();
      client->stop();
    });

  REQUIRE(state->victimParked.waitFor(kMustHappen));
  requireReturnsWithin(
    kSessionTerminationTimeout + kBound,
    [client]() -> void { client->stop(); },
    [&state]() -> void { state->releaseVictim.open(); },
    "Client::stop() did not return while the peer held a request exchange open");
  CHECK_FALSE(state->releaseVictim.isOpen());
  CHECK(state->deleteArrived.isOpen());
  CHECK(request.readyWithin(kBound));
}

TEST_CASE("HTTP client: with serializeExecutorCalls off, a request the peer answers at once is ready while an earlier request is still open", "[concurrency][gap][GAP-P-207]")
{
  checkSecondRequestReadyWhileFirstOpen(ClientWiring::kUnserialized);
}

TEST_CASE("HTTP client: with serializeExecutorCalls off, a request is answered while the peer holds the GET listen stream open", "[concurrency][gap][GAP-P-208]")
{
  checkRequestAnsweredWhileListenStreamHeld(ClientWiring::kUnserialized);
}

// ---------------------------------------------------------------------------
// G-12: transport stop() has unbounded waits
// ---------------------------------------------------------------------------

TEST_CASE("HTTP client: stop() returns within the termination bound when the peer never answers the session DELETE", "[concurrency][gap][cm-prefix][GAP-P-210]")
{
  struct DeletePeerState
  {
    Latch deleteArrived;
    Latch releaseDelete;
  };
  const auto state = std::make_shared<DeletePeerState>();
  ScriptedPeer peer(
    [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
    {
      if (request.method == "DELETE")
      {
        state->deleteArrived.open();
        static_cast<void>(state->releaseDelete.waitFor(kPeerSafety));
      }
      answerDefault(request, write);
    });
  const auto client = connectClient(peer.endpointUrl(), ClientWiring::kDefault);
  REQUIRE(initializeClient(*client));
  const ScopeExit cleanup(
    [&state, &client]() -> void
    {
      state->releaseDelete.open();
      client->stop();
    });

  requireReturnsWithin(
    kSessionTerminationTimeout + kBound,
    [client]() -> void { client->stop(); },
    [&state]() -> void { state->releaseDelete.open(); },
    "Client::stop() did not return within the termination bound while the peer held the session DELETE");
  CHECK(state->deleteArrived.isOpen());
  CHECK_FALSE(state->releaseDelete.isOpen());
}

TEST_CASE("HTTP client: stop() returns while the peer holds the GET listen stream open", "[concurrency][gap][GAP-P-211]")
{
  const auto state = std::make_shared<HeldListenPeerState>();
  ScriptedPeer peer(heldListenScript(state));
  const auto client = connectClient(peer.endpointUrl(), ClientWiring::kDefault);
  REQUIRE(initializeClient(*client));
  const ScopeExit cleanup(
    [&state, &client]() -> void
    {
      state->releaseGet.open();
      client->stop();
    });
  REQUIRE(state->getHeld.waitFor(kMustHappen));

  requireReturnsWithin(
    kSessionTerminationTimeout + kBound,
    [client]() -> void { client->stop(); },
    [&state]() -> void { state->releaseGet.open(); },
    "Client::stop() did not return while the peer held the GET listen stream open");
  CHECK_FALSE(state->releaseGet.isOpen());
  CHECK(state->deleteArrived.isOpen());
}

// ---------------------------------------------------------------------------
// G-10: the GET listen loop is one-shot
// ---------------------------------------------------------------------------

TEST_CASE("HTTP transport: the listen loop sends a new GET after a GET failed with an exception", "[concurrency][gap][cm-prefix][GAP-P-215]")
{
  const auto state = std::make_shared<ExecutorState>(FirstListenAnswer::kThrow);
  const auto transport = makeTransport(state, transportOptions());
  transport->start();
  const ScopeExit stop([&transport]() -> void { transport->stop(); });

  initializeTransport(*transport, 1);
  REQUIRE(state->waitForGets(1, kMustHappen));
  CHECK(state->waitForGets(2, kMustHappen));
}

TEST_CASE("HTTP transport: a new listen GET is sent after a GET got 404 and the session was re-initialised", "[concurrency][gap][cm-prefix][GAP-P-216]")
{
  const auto state = std::make_shared<ExecutorState>(FirstListenAnswer::kNotFound);
  mcp_http::StreamableHttpClientOptions options = transportOptions();
  const auto headerState = options.headerState;
  const auto transport = makeTransport(state, std::move(options));
  transport->start();
  const ScopeExit stop([&transport]() -> void { transport->stop(); });

  initializeTransport(*transport, 1);
  REQUIRE(state->waitForGets(1, kMustHappen));
  // The 404 has been handled once the session it ended is forgotten.
  REQUIRE(eventually([&headerState]() -> bool { return !headerState->sessionId().has_value(); }));

  initializeTransport(*transport, 2);
  REQUIRE(headerState->sessionId() == std::optional<std::string>("gap-session-2"));
  CHECK(state->waitForGets(2, kMustHappen));
}

TEST_CASE("HTTP transport: a listen GET is sent after stop() and start() although the previous run's GET got 405", "[concurrency][gap][cm-prefix][GAP-P-217]")
{
  const auto state = std::make_shared<ExecutorState>(FirstListenAnswer::kMethodNotAllowed);
  const auto transport = makeTransport(state, transportOptions());
  transport->start();
  const ScopeExit stop([&transport]() -> void { transport->stop(); });

  initializeTransport(*transport, 1);
  REQUIRE(state->waitForGets(1, kMustHappen));
  transport->stop();
  transport->start();

  initializeTransport(*transport, 2);
  CHECK(state->waitForGets(2, kMustHappen));
}

TEST_CASE("HTTP transport: a listen GET is sent after stop() and start() when the previous run's GET failed", "[concurrency][gap][GAP-P-218]")
{
  const auto state = std::make_shared<ExecutorState>(FirstListenAnswer::kThrow);
  const auto transport = makeTransport(state, transportOptions());
  transport->start();
  const ScopeExit stop([&transport]() -> void { transport->stop(); });

  initializeTransport(*transport, 1);
  REQUIRE(state->waitForGets(1, kMustHappen));
  transport->stop();
  transport->start();

  initializeTransport(*transport, 2);
  CHECK(state->waitForGets(2, kMustHappen));
}

// ---------------------------------------------------------------------------
// G-09: options_ is read after being moved from
// ---------------------------------------------------------------------------

TEST_CASE("HTTP transport: the options' error reporter is called when the listen loop fails", "[concurrency][gap][cm-prefix][GAP-P-220]")
{
  struct ReporterLog
  {
    Latch called;
    std::mutex mutex;
    std::string component;
    std::string message;
  };
  const auto log = std::make_shared<ReporterLog>();

  mcp_http::StreamableHttpClientOptions options = transportOptions();
  // A reporter as applications write it: it captures more than a pointer. A closure of at most
  // three pointers would stay in a moved-from std::function on libc++ (its small-object buffer
  // is copied, not emptied); libstdc++ and MSVC empty the source either way.
  options.errorReporter = [log, origin = std::string("application listen-loop reporter")](const mcp::sdk::ErrorEvent &event) -> void
  {
    static_cast<void>(origin);
    {
      const std::scoped_lock lock(log->mutex);
      log->component = event.component();
      log->message = event.message();
    }
    log->called.open();
  };

  const auto state = std::make_shared<ExecutorState>(FirstListenAnswer::kThrow);
  const auto transport = makeTransport(state, std::move(options));
  transport->start();
  const ScopeExit stop([&transport]() -> void { transport->stop(); });

  initializeTransport(*transport, 1);
  REQUIRE(state->waitForGets(1, kMustHappen));
  REQUIRE(log->called.waitFor(kMustHappen));
  const std::scoped_lock lock(log->mutex);
  CHECK(log->component == "StreamableHttpClientTransport");
  CHECK(log->message == kListenFailure);
}

// ---------------------------------------------------------------------------
// G-29: legacy mode holds Impl::mutex across I/O; the POST 404 branch does not bump the listen epoch
// ---------------------------------------------------------------------------

TEST_CASE("HTTP client legacy mode: hasActiveListenStream() returns while a legacy POST is in the executor", "[concurrency][gap][cm-prefix][GAP-P-225]")
{
  struct LegacyPeerState
  {
    Latch postParked;
    Latch releasePost;
  };
  const auto state = std::make_shared<LegacyPeerState>();

  mcp_http::StreamableHttpClientOptions options = transportOptions();
  options.enableLegacyHttpSseFallback = true;
  const auto client = std::make_shared<mcp_http::StreamableHttpClient>(std::move(options),
                                                                       [state](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                                                       {
                                                                         if (request.method == mcp_http::ServerRequestMethod::kGet)
                                                                         {
                                                                           mcp_http::ServerResponse events;
                                                                           events.statusCode = 200;
                                                                           mcp_http::setHeader(events.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                                                           events.body = "event: endpoint\ndata: /rpc\n\n";
                                                                           return events;
                                                                         }
                                                                         if (request.method != mcp_http::ServerRequestMethod::kPost)
                                                                         {
                                                                           return statusResponse(200);
                                                                         }
                                                                         if (request.path == "/mcp")
                                                                         {
                                                                           // A legacy HTTP+SSE server: the Streamable HTTP endpoint does not exist.
                                                                           return statusResponse(404);
                                                                         }

                                                                         const RpcFields fields = rpcFieldsOf(request.body);
                                                                         if (!fields.id.has_value())
                                                                         {
                                                                           return statusResponse(202);
                                                                         }
                                                                         if (fields.method == "initialize")
                                                                         {
                                                                           return jsonRpcResponse(*fields.id, initializeResult());
                                                                         }
                                                                         state->postParked.open();
                                                                         static_cast<void>(state->releasePost.waitFor(kPeerSafety));
                                                                         return jsonRpcResponse(*fields.id, resultFor(fields.method));
                                                                       });

  REQUIRE(client->send(requestMessage(1, "initialize")).response.has_value());

  std::thread sender(
    [client]() -> void
    {
      try
      {
        static_cast<void>(client->send(requestMessage(2, "tools/list")));
      }
      catch (...)  // NOLINT(bugprone-empty-catch) - the case asserts on another call
      {
      }
    });
  const ScopeExit cleanup(
    [&state, &sender]() -> void
    {
      state->releasePost.open();
      sender.join();
    });

  REQUIRE(state->postParked.waitFor(kMustHappen));
  requireReturnsWithin(
    kBound,
    [client]() -> void { static_cast<void>(client->hasActiveListenStream()); },
    [&state]() -> void { state->releasePost.open(); },
    "hasActiveListenStream() did not return while a legacy POST was in the executor");
  CHECK_FALSE(state->releasePost.isOpen());
}

TEST_CASE("HTTP client: a listen open in flight when a POST got 404 installs no listen stream", "[concurrency][gap][cm-prefix][GAP-N-201]")
{
  struct EpochPeerState
  {
    Latch getParked;
    Latch releaseGet;
  };
  const auto state = std::make_shared<EpochPeerState>();

  // The open and the POST overlap only without executor serialization: with it, the POST waits
  // until the open has installed its state, and the 404 then clears that state.
  mcp_http::StreamableHttpClientOptions options = transportOptions();
  options.serializeExecutorCalls = false;
  const auto client = std::make_shared<mcp_http::StreamableHttpClient>(std::move(options),
                                                                       [state](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                                                       {
                                                                         if (request.method != mcp_http::ServerRequestMethod::kGet)
                                                                         {
                                                                           // The session is gone.
                                                                           return statusResponse(404);
                                                                         }
                                                                         state->getParked.open();
                                                                         static_cast<void>(state->releaseGet.waitFor(kPeerSafety));
                                                                         mcp_http::ServerResponse stream;
                                                                         stream.statusCode = 200;
                                                                         mcp_http::setHeader(stream.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                                                         stream.body = "retry: 5000\n\n";
                                                                         return stream;
                                                                       });

  std::thread listener(
    [client]() -> void
    {
      try
      {
        static_cast<void>(client->openListenStream());
      }
      catch (...)  // NOLINT(bugprone-empty-catch) - the case asserts on the installed state
      {
      }
    });
  const ScopeExit cleanup(
    [&state, &listener]() -> void
    {
      state->releaseGet.open();
      if (listener.joinable())
      {
        listener.join();
      }
    });

  REQUIRE(state->getParked.waitFor(kMustHappen));
  CHECK_THROWS(client->send(requestMessage(1, "tools/list")));
  state->releaseGet.open();
  listener.join();

  CHECK_FALSE(client->hasActiveListenStream());
}

// ---------------------------------------------------------------------------
// G-32: SseStreamChannel and RequestCancellation decide re-entrancy by thread id
// ---------------------------------------------------------------------------

TEST_CASE("SseStreamChannel: a callback that waits for another thread replacing the callback sees it finish", "[concurrency][gap][cm-prefix][GAP-P-230]")
{
  mcp_http::SseStreamChannel channel;
  Latch handedOver;
  Latch replaced;
  std::atomic<bool> replacedWhileCallbackWaited {false};
  std::atomic<std::size_t> invocations {0};

  std::thread consumer(
    [&channel, &handedOver, &replaced]() -> void
    {
      if (!handedOver.waitFor(kMustHappen))
      {
        return;
      }
      channel.setAvailabilityCallback({});
      replaced.open();
    });

  channel.setAvailabilityCallback(
    [&handedOver, &replaced, &replacedWhileCallbackWaited, &invocations]() -> void
    {
      if (invocations.fetch_add(1) != 0)
      {
        return;
      }
      handedOver.open();
      replacedWhileCallbackWaited.store(replaced.waitFor(kBound));
    });

  // The producer's write runs the callback on this thread.
  const bool written = channel.write("data: gap\n\n");
  consumer.join();

  CHECK(written);
  CHECK(invocations.load() >= 1);
  CHECK(replacedWhileCallbackWaited.load());
}

TEST_CASE("RequestCancellation: a hook that waits for another thread clearing the hook sees it finish", "[concurrency][gap][cm-prefix][GAP-P-231]")
{
  mcp_http::RequestCancellation cancellation;
  Latch handedOver;
  Latch cleared;
  std::atomic<bool> clearedWhileHookWaited {false};

  std::thread exchange(
    [&cancellation, &handedOver, &cleared]() -> void
    {
      if (!handedOver.waitFor(kMustHappen))
      {
        return;
      }
      cancellation.clearHook();
      cleared.open();
    });

  cancellation.setHook(
    [&handedOver, &cleared, &clearedWhileHookWaited]() -> void
    {
      handedOver.open();
      clearedWhileHookWaited.store(cleared.waitFor(kBound));
    });

  // cancel() runs the hook on this thread.
  cancellation.cancel();
  exchange.join();

  CHECK(cancellation.isCancelled());
  CHECK(clearedWhileHookWaited.load());
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
