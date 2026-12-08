#pragma once

// A loopback HTTP/1.1 peer whose every answer a case controls, and the helpers that go with it.
// Shared by the HTTP client cases of the concurrency-model tests
// (.mydocs/plans/plan-concurrency-model.md, sections 6.8 and 8.8).

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/buffer.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/version.hpp>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers)

namespace cm_http
{

/// Safety net of every wait inside a script; the cases release them long before.
inline constexpr std::chrono::milliseconds kPeerSafety {30000};
/// Default bound of eventually().
inline constexpr std::chrono::milliseconds kEventually {5000};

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
[[nodiscard]] auto eventually(Predicate predicate, std::chrono::milliseconds limit = kEventually) -> bool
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

// ---------------------------------------------------------------------------
// JSON-RPC helpers
// ---------------------------------------------------------------------------

struct RpcFields
{
  std::string method;
  std::optional<mcp::jsonrpc::JsonValue> id;
};

inline auto rpcFieldsOf(const std::string &body) -> RpcFields
{
  RpcFields fields;
  if (body.empty())
  {
    return fields;
  }

  try
  {
    const mcp::jsonrpc::JsonValue document = mcp::jsonrpc::JsonValue::parse(body);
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

inline auto jsonRpcResultBody(const mcp::jsonrpc::JsonValue &id, mcp::jsonrpc::JsonValue result) -> std::string
{
  mcp::jsonrpc::JsonValue document = mcp::jsonrpc::JsonValue::object();
  document["jsonrpc"] = "2.0";
  document["id"] = id;
  document["result"] = std::move(result);
  return document.to_string();
}

inline auto jsonRpcNotificationBody(std::string_view method, mcp::jsonrpc::JsonValue params) -> std::string
{
  mcp::jsonrpc::JsonValue document = mcp::jsonrpc::JsonValue::object();
  document["jsonrpc"] = "2.0";
  document["method"] = std::string(method);
  document["params"] = std::move(params);
  return document.to_string();
}

inline auto initializeResult() -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
  result["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  result["capabilities"] = mcp::jsonrpc::JsonValue::object();
  result["serverInfo"] = mcp::jsonrpc::JsonValue::object();
  result["serverInfo"]["name"] = "scripted-peer";
  result["serverInfo"]["version"] = "1.0.0";
  return result;
}

/// Result of a non-initialize request: an empty list for the list methods.
inline auto resultFor(std::string_view method) -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
  if (method == "tools/list")
  {
    result["tools"] = mcp::jsonrpc::JsonValue::array();
  }
  else if (method == "prompts/list")
  {
    result["prompts"] = mcp::jsonrpc::JsonValue::array();
  }
  return result;
}

inline auto requestMessage(std::int64_t id, std::string method) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::move(method);
  request.params = mcp::jsonrpc::JsonValue::object();
  return mcp::jsonrpc::Message {std::move(request)};
}

inline auto notificationMessage(std::string method) -> mcp::jsonrpc::Message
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
  /// The request line and the header lines, without the empty line that ends them.
  std::string head;
  std::string body;
  std::string rpcMethod;
  std::optional<mcp::jsonrpc::JsonValue> rpcId;

  [[nodiscard]] auto isPost(std::string_view jsonRpcMethod) const -> bool { return method == "POST" && rpcMethod == jsonRpcMethod; }
};

namespace detail
{

inline auto equalsIgnoreCase(std::string_view left, std::string_view right) -> bool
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

inline auto trimmed(std::string_view text) -> std::string_view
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
inline auto parseRequestHead(std::string_view head, PeerRequest &request) -> std::size_t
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

}  // namespace detail

inline auto rawResponse(unsigned status, std::string_view reason, std::string_view headers = {}, std::string_view body = {}) -> std::string
{
  std::string out = "HTTP/1.1 " + std::to_string(status) + " " + std::string(reason) + "\r\n";
  out += headers;
  out += "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
  out += body;
  return out;
}

inline auto rawJsonRpcResult(const PeerRequest &request, mcp::jsonrpc::JsonValue result, std::string_view extraHeaders = {}) -> std::string
{
  return rawResponse(
    200, "OK", "Content-Type: application/json\r\n" + std::string(extraHeaders), jsonRpcResultBody(request.rpcId.value_or(mcp::jsonrpc::JsonValue::object()), std::move(result)));
}

/// Head of an SSE response that stays open (chunked framing, no Content-Length).
inline constexpr std::string_view kOpenEventStreamHead = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nTransfer-Encoding: chunked\r\n\r\n";
inline constexpr std::string_view kLastChunk = "0\r\n\r\n";

inline auto chunk(std::string_view data) -> std::string
{
  std::array<char, 32> size {};
  const std::to_chars_result written = std::to_chars(size.data(), size.data() + size.size(), data.size(), 16);
  return std::string(size.data(), written.ptr) + "\r\n" + std::string(data) + "\r\n";
}

class ScriptedPeer
{
public:
  /// What a script answers through.
  class Writer
  {
  public:
    explicit Writer(boost::asio::ip::tcp::socket &socket)
      : socket_(&socket)
    {
    }

    /// Writes to the connection; false once the client has gone.
    auto operator()(std::string_view bytes) const -> bool  // NOLINT(modernize-use-nodiscard) - most scripts do not care
    {
      boost::system::error_code error;
      boost::asio::write(*socket_, boost::asio::buffer(bytes.data(), bytes.size()), error);
      return !error;
    }

    /// True when the client has closed its end of the connection within @p limit: it has then
    /// read what was written before, or has given the connection up.
    [[nodiscard]] auto clientClosedWithin(std::chrono::milliseconds limit) const -> bool
    {
      const auto deadline = std::chrono::steady_clock::now() + limit;
      boost::system::error_code error;
      static_cast<void>(socket_->non_blocking(true, error));
      std::array<char, 256> scratch {};
      bool closed = false;
      while (!closed)
      {
        error.clear();
        static_cast<void>(socket_->read_some(boost::asio::buffer(scratch), error));
        const bool nothingToRead = error == boost::asio::error::would_block || error == boost::asio::error::try_again;
        closed = error && !nothingToRead;
        if (closed || std::chrono::steady_clock::now() >= deadline)
        {
          break;
        }
        if (nothingToRead)
        {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      }
      static_cast<void>(socket_->non_blocking(false, error));
      return closed;
    }

  private:
    boost::asio::ip::tcp::socket *socket_;
  };
  /// Answers one request on the connection's own thread; may block on the case's latches. The
  /// connection is closed when it returns.
  using Script = std::function<void(const PeerRequest &, const Writer &)>;

  explicit ScriptedPeer(Script script)
    : script_(std::move(script))
    , acceptor_(io_, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0))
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
      boost::asio::ip::tcp::socket waker(io_);
      static_cast<void>(waker.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), port_), ignored));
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
          static_cast<void>(connection->socket.shutdown(boost::asio::ip::tcp::socket::shutdown_both, ignored));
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
    explicit Connection(boost::asio::io_context &ioContext)
      : socket(ioContext)
    {
    }

    boost::asio::ip::tcp::socket socket;
    std::mutex mutex;
    bool closed = false;
  };

  auto acceptLoop() -> void
  {
    while (true)
    {
      auto connection = std::make_shared<Connection>(io_);
      boost::system::error_code error;
      static_cast<void>(acceptor_.accept(connection->socket, error));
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
        static_cast<void>(connection.socket.shutdown(boost::asio::ip::tcp::socket::shutdown_both, ignored));
        static_cast<void>(connection.socket.close(ignored));
        connection.closed = true;
      });

    std::string received;
    std::array<char, 4096> scratch {};
    const auto readMore = [&connection, &received, &scratch]() -> bool
    {
      boost::system::error_code error;
      const std::size_t bytes = connection.socket.read_some(boost::asio::buffer(scratch), error);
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
    request.head = received.substr(0, headEnd);
    const std::size_t contentLength = detail::parseRequestHead(request.head, request);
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

    const Writer write(connection.socket);
    try
    {
      script_(request, write);
    }
    catch (...)  // NOLINT(bugprone-empty-catch) - a script failure only ends this connection
    {
    }
  }

  Script script_;
  boost::asio::io_context io_;
  boost::asio::ip::tcp::acceptor acceptor_;
  std::uint16_t port_ = 0;
  std::atomic<bool> stopping_ {false};
  std::mutex mutex_;
  std::vector<std::shared_ptr<Connection>> connections_;
  std::vector<std::thread> threads_;
  std::thread acceptThread_;
};

/// Answers what every client case needs: initialize (with a session), notifications (202), other requests (their
/// result), the session DELETE (200) and GET (405).
inline auto answerDefault(const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
{
  if (request.isPost("initialize"))
  {
    static_cast<void>(write(rawJsonRpcResult(request, initializeResult(), "Mcp-Session-Id: scripted-session\r\n")));
    return;
  }
  if (request.method == "POST" && !request.rpcId.has_value())
  {
    static_cast<void>(write(rawResponse(202, "Accepted")));
    return;
  }
  if (request.method == "POST")
  {
    static_cast<void>(write(rawJsonRpcResult(request, resultFor(request.rpcMethod))));
    return;
  }
  if (request.method == "DELETE")
  {
    static_cast<void>(write(rawResponse(200, "OK")));
    return;
  }
  static_cast<void>(write(rawResponse(405, "Method Not Allowed")));
}

}  // namespace cm_http

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers)
