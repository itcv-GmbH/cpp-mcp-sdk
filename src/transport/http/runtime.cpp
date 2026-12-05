#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/connect.hpp>  // NOLINT(misc-include-cleaner)
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core.hpp>  // NOLINT(misc-include-cleaner)
#include <boost/beast/http.hpp>  // NOLINT(misc-include-cleaner)

#include "mcp/detail/url.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/transport/http/deferrable_request_handler.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/http_client_address_blocked_error.hpp"
#include "mcp/transport/http/http_client_runtime.hpp"
#include "mcp/transport/http/http_server_runtime.hpp"
#include "mcp/transport/http/sse_stream_channel.hpp"
#include "mcp/transport/http/sse_stream_source.hpp"

#if MCP_SDK_ENABLE_TLS
#  include <boost/asio/ssl.hpp>  // NOLINT(misc-include-cleaner)
#endif

// NOLINTBEGIN(misc-include-cleaner, llvm-prefer-static-over-anonymous-namespace, readability-identifier-naming,
// cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, bugprone-unused-return-value, cert-err33-c, hicpp-signed-bitwise,
// google-runtime-int, modernize-use-trailing-return-type, readability-implicit-bool-conversion, performance-no-automatic-move,
// bugprone-empty-catch, cppcoreguidelines-pro-bounds-array-to-pointer-decay, hicpp-no-array-decay, modernize-return-braced-init-list)
#if MCP_SDK_ENABLE_TLS
#  include <openssl/err.h>
#  include <openssl/ssl.h>
#endif

namespace mcp::transport::http
{
namespace
{

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace beast_http = boost::beast::http;
#if MCP_SDK_ENABLE_TLS
namespace ssl = asio::ssl;
#endif
using tcp = asio::ip::tcp;

/// Gives stop() a way to terminate in-flight session I/O: every session's
/// operations (and its cancel) run on its own strand, so cancel is fully
/// serialized with the session's read/write handlers.
class Session
{
public:
  virtual ~Session() = default;

  /// Cancels the pending read/write/handshake; the completion handler then
  /// observes operation_aborted and finishes. Runs on the session's strand.
  virtual auto cancel() noexcept -> void = 0;
};

/// Registry of live sessions with O(1) unregister-on-finish and a bounded
/// scan: a session unregisters itself when it ends, so a long-lived server
/// keeps at most one entry per in-flight connection (the accept path holds
/// a shared_ptr for the pushed entry, and finished sessions erase theirs —
/// including the control block, since this registry holds the last
/// weak_ptr). Registration also prunes any expired leftovers, so the entry
/// count stays proportional to live sessions even after pathological
/// teardowns (e.g. a dead event loop that abandoned handlers).
class SessionRegistry
{
public:
  using Position = std::list<std::weak_ptr<Session>>::iterator;

  /// Adds a session and returns a stable position for unregisterSession.
  /// The caller must keep the shared_ptr alive until the session starts.
  auto registerSession(const std::shared_ptr<Session> &session) -> Position
  {
    const std::scoped_lock lock(mutex_);
    sessions_.push_back(session);
    const Position position = std::prev(sessions_.end());
    for (auto it = sessions_.begin(); it != sessions_.end();)
    {
      if (it != position && it->expired())
      {
        it = sessions_.erase(it);
      }
      else
      {
        ++it;
      }
    }
    return position;
  }

  /// Removes a finished session (called from finish(); position is stable
  /// because the registry is a list and entry lifetimes are serialized here).
  auto unregisterSession(Position position) -> void
  {
    const std::scoped_lock lock(mutex_);
    sessions_.erase(position);
  }

  /// Cancels every live session, each on its own strand. No clear() here:
  /// the aborted handlers finish their sessions during the shutdown drain,
  /// and each unregisters itself — clearing first would leave their kept
  /// positions dangling.
  auto cancelAll() -> void
  {
    const std::scoped_lock lock(mutex_);
    for (auto &weakSession : sessions_)
    {
      if (const auto session = weakSession.lock())
      {
        session->cancel();
      }
    }
  }

private:
  std::mutex mutex_;
  std::list<std::weak_ptr<Session>> sessions_;
};

/// Waits (bounded) for a handler posted onto the server's io_context to
/// execute. Returns false when the event loop is not draining — the caller
/// must then fall back to behavior that does not rely on the loop.
auto waitForLoopHandler(std::future<void> &future) -> bool
{
  try
  {
    return future.wait_for(std::chrono::seconds {2}) == std::future_status::ready;
  }
  catch (...)
  {
    return false;
  }
}

struct ParsedEndpointUrl
{
  std::string scheme;
  std::string host;
  std::string port;
  std::string path;
  bool useTls = false;
};

#if MCP_SDK_ENABLE_TLS
auto sslErrorMessage() -> std::string
{
  const unsigned long errorCode = ERR_get_error();
  if (errorCode == 0)
  {
    return "Unknown SSL error.";
  }

  char buffer[256] = {};
  ERR_error_string_n(errorCode, buffer, sizeof(buffer));
  return std::string(buffer);
}
#endif

auto parseEndpointUrl(std::string_view endpointUrl) -> ParsedEndpointUrl
{
  if (endpointUrl.empty())
  {
    throw std::invalid_argument("HTTP endpoint URL must not be empty.");
  }

  const std::optional<mcp::detail::ParsedAbsoluteUrl> parsedAbsolute = mcp::detail::parseAbsoluteUrl(endpointUrl);
  if (!parsedAbsolute.has_value())
  {
    throw std::invalid_argument("HTTP endpoint URL must be a valid absolute URL.");
  }

  ParsedEndpointUrl parsed;
  parsed.scheme = parsedAbsolute->scheme;
  if (parsed.scheme == "http")
  {
    parsed.useTls = false;
  }
  else if (parsed.scheme == "https")
  {
    parsed.useTls = true;
  }
  else
  {
    throw std::invalid_argument("HTTP endpoint URL must use http:// or https://.");
  }

  parsed.host = parsedAbsolute->host;
  parsed.port = std::to_string(parsedAbsolute->port);
  parsed.path = parsedAbsolute->path;
  if (parsedAbsolute->query.has_value())
  {
    parsed.path += "?" + *parsedAbsolute->query;
  }

  if (parsed.host.empty())
  {
    throw std::invalid_argument("HTTP endpoint URL host must not be empty.");
  }

  if (parsed.port.empty())
  {
    throw std::invalid_argument("HTTP endpoint URL port must not be empty when specified.");
  }

  return parsed;
}

auto hostHeaderValue(const ParsedEndpointUrl &endpoint) -> std::string
{
  std::string host = endpoint.host;
  if (host.find(':') != std::string::npos)
  {
    host = "[" + host + "]";
  }

  const bool defaultPort = (!endpoint.useTls && endpoint.port == "80") || (endpoint.useTls && endpoint.port == "443");
  if (defaultPort)
  {
    return host;
  }

  return host + ":" + endpoint.port;
}

#if MCP_SDK_ENABLE_TLS
auto configureServerTlsContext(ssl::context &context, const http::ServerTlsConfiguration &configuration) -> void
{
  if (configuration.certificateChainFile.empty() || configuration.privateKeyFile.empty())
  {
    throw std::invalid_argument("Server TLS configuration requires certificateChainFile and privateKeyFile.");
  }

  context.set_options(ssl::context::default_workarounds | ssl::context::no_sslv2 | ssl::context::no_sslv3 | ssl::context::no_tlsv1 | ssl::context::no_tlsv1_1);

  if (configuration.privateKeyPassphrase.has_value())
  {
    const std::string privateKeyPassphrase = *configuration.privateKeyPassphrase;
    context.set_password_callback([privateKeyPassphrase](std::size_t, ssl::context::password_purpose) -> std::string { return privateKeyPassphrase; });
  }

  context.use_certificate_chain_file(configuration.certificateChainFile);
  context.use_private_key_file(configuration.privateKeyFile, ssl::context::pem);
  context.set_verify_mode(ssl::verify_none);

  if (configuration.clientAuthenticationMode != http::TlsClientAuthenticationMode::kNone)
  {
    bool hasClientTrustRoots = false;
    if (configuration.clientCaCertificateFile.has_value() && !configuration.clientCaCertificateFile->empty())
    {
      context.load_verify_file(*configuration.clientCaCertificateFile);
      hasClientTrustRoots = true;
    }

    if (configuration.clientCaCertificatePath.has_value() && !configuration.clientCaCertificatePath->empty())
    {
      context.add_verify_path(*configuration.clientCaCertificatePath);
      hasClientTrustRoots = true;
    }

    if (!hasClientTrustRoots)
    {
      context.set_default_verify_paths();
    }

    ssl::verify_mode verifyMode = ssl::verify_peer;
    if (configuration.clientAuthenticationMode == http::TlsClientAuthenticationMode::kRequired)
    {
      verifyMode |= ssl::verify_fail_if_no_peer_cert;
    }

    context.set_verify_mode(verifyMode);
  }
}

auto configureClientTlsContext(ssl::context &context, const http::ClientTlsConfiguration &configuration) -> void
{
  context.set_options(ssl::context::default_workarounds | ssl::context::no_sslv2 | ssl::context::no_sslv3 | ssl::context::no_tlsv1 | ssl::context::no_tlsv1_1);

  if (!configuration.verifyPeer)
  {
    context.set_verify_mode(ssl::verify_none);
    return;
  }

  context.set_verify_mode(ssl::verify_peer);

  bool hasTrustRoots = false;
  if (configuration.caCertificateFile.has_value() && !configuration.caCertificateFile->empty())
  {
    context.load_verify_file(*configuration.caCertificateFile);
    hasTrustRoots = true;
  }

  if (configuration.caCertificatePath.has_value() && !configuration.caCertificatePath->empty())
  {
    context.add_verify_path(*configuration.caCertificatePath);
    hasTrustRoots = true;
  }

  if (!hasTrustRoots)
  {
    context.set_default_verify_paths();
  }
}
#endif

auto toBeastMethod(http::ServerRequestMethod method) -> beast_http::verb
{
  switch (method)
  {
    case http::ServerRequestMethod::kGet:
      return beast_http::verb::get;
    case http::ServerRequestMethod::kPost:
      return beast_http::verb::post;
    case http::ServerRequestMethod::kDelete:
      return beast_http::verb::delete_;
    case http::ServerRequestMethod::kOptions:
      return beast_http::verb::options;
  }

  return beast_http::verb::unknown;
}

auto toServerRequestMethod(beast_http::verb method) -> std::optional<http::ServerRequestMethod>
{
  switch (method)
  {
    case beast_http::verb::get:
      return http::ServerRequestMethod::kGet;
    case beast_http::verb::post:
      return http::ServerRequestMethod::kPost;
    case beast_http::verb::delete_:
      return http::ServerRequestMethod::kDelete;
    case beast_http::verb::options:
      return http::ServerRequestMethod::kOptions;
    default:
      return std::nullopt;
  }
}

template<typename HeaderFields>
auto toHeaderList(const HeaderFields &fields) -> http::HeaderList
{
  http::HeaderList headers;
  for (const auto &header : fields)
  {
    headers.push_back(http::Header {std::string(header.name_string()), std::string(header.value())});
  }

  return headers;
}

auto toBeastResponse(unsigned httpVersion, http::ServerResponse response) -> beast_http::response<beast_http::string_body>
{
  beast_http::response<beast_http::string_body> outbound {static_cast<beast_http::status>(response.statusCode), httpVersion != 0U ? httpVersion : 11U};
  outbound.keep_alive(false);

  for (const http::Header &header : response.headers)
  {
    outbound.set(header.name, header.value);
  }

  outbound.body() = std::move(response.body);
  outbound.prepare_payload();
  return outbound;
}

auto toServerResponse(const beast_http::response<beast_http::string_body> &response) -> http::ServerResponse
{
  http::ServerResponse translated;
  translated.statusCode = static_cast<std::uint16_t>(response.result_int());
  translated.headers = toHeaderList(response.base());
  translated.body = response.body();
  return translated;
}

#if MCP_SDK_ENABLE_TLS
auto shouldIgnoreTlsShutdownError(const beast::error_code &error) -> bool
{
  return error == asio::error::eof || error == asio::ssl::error::stream_truncated;
}
#endif

/// Deadline of a client operation; unset waits as long as the peer takes.
using ClientDeadline = std::optional<std::chrono::steady_clock::time_point>;
/// Shared per-exchange cancellation state for the pre-live phase of
/// HttpClientRuntime::execute() (resolve, connect, TLS handshake, write,
/// header read, whole-body read). Safe to cancel from any thread; callbacks
/// are posted to the connection's single-threaded io_context and never
/// destroyed under the mutex.
struct InFlightCancelState
{
  auto attach(asio::io_context *ioContext, std::function<void()> closeOnIoThread) -> void
  {
    std::function<void()> previousClose;
    {
      const std::scoped_lock lock(mutex_);
      ioContext_ = ioContext;
      previousClose = std::exchange(closeOnIoThread_, std::move(closeOnIoThread));
      if (cancelled_.load(std::memory_order_acquire) && ioContext_ != nullptr && closeOnIoThread_)
      {
        asio::post(*ioContext_, closeOnIoThread_);
      }
    }
    previousClose = nullptr;
  }

  auto detach() noexcept -> void
  {
    std::function<void()> previousClose;
    {
      const std::scoped_lock lock(mutex_);
      ioContext_ = nullptr;
      previousClose = std::exchange(closeOnIoThread_, nullptr);
    }
    previousClose = nullptr;
  }

  auto cancel() noexcept -> void
  {
    const std::scoped_lock lock(mutex_);
    cancelled_.store(true, std::memory_order_release);
    if (ioContext_ != nullptr && closeOnIoThread_)
    {
      try
      {
        asio::post(*ioContext_, closeOnIoThread_);
      }
      catch (...)
      {
        // Best-effort abort; cancelled_ is already set.
      }
    }
  }

  [[nodiscard]] auto isCancelled() const noexcept -> bool { return cancelled_.load(std::memory_order_acquire); }

private:
  std::mutex mutex_;
  std::atomic<bool> cancelled_ {false};
  asio::io_context *ioContext_ = nullptr;
  std::function<void()> closeOnIoThread_;
};

/// One client connection: its own event loop, the TLS context (TLS only),
/// the resolver, the stream and the response parser state. Declaration order
/// closes the stream and resolver before the event loop goes away.
template<typename Stream>
struct ClientConnection
{
  asio::io_context ioContext {1};
#if MCP_SDK_ENABLE_TLS
  std::unique_ptr<ssl::context> tlsContext;
#endif
  std::optional<tcp::resolver> resolver;
  std::optional<Stream> stream;
  beast::flat_buffer buffer;
  beast_http::response_parser<beast_http::string_body> parser;
  /// Bounds the operations runClientOperation runs (HttpClientOptions deadlines).
  ClientDeadline deadline;
  /// Shared cancellation state for pre-live phases of this exchange.
  std::shared_ptr<InFlightCancelState> cancelState;
};

template<typename Stream>
auto cancelClientConnectionOnIoThread(ClientConnection<Stream> &connection) noexcept -> void
{
  if (connection.resolver.has_value())
  {
    connection.resolver->cancel();
  }
  if (connection.stream.has_value())
  {
    beast::error_code ignored;
    beast::get_lowest_layer(*connection.stream).cancel(ignored);
    beast::get_lowest_layer(*connection.stream).close(ignored);
  }
}

auto shutdownClientConnection(tcp::socket &socket) -> void
{
  beast::error_code error;
  socket.shutdown(tcp::socket::shutdown_both, error);
}

/// Runs the asynchronous operation `start` begins (it receives the completion handler) on
/// the connection's own event loop until it completes. When cancellation or the
/// connection's deadline fires first, the active resolver/socket is closed, ending the
/// operation with asio::error::operation_aborted or beast::error::timeout. The event
/// loop is left ready for later runs.
template<typename Stream, typename Start>
auto runClientOperation(ClientConnection<Stream> &connection, Start start) -> beast::error_code
{
  if (connection.cancelState && connection.cancelState->isCancelled())
  {
    return asio::error::operation_aborted;
  }

  beast::error_code result;
  bool expired = false;
  asio::steady_timer timer(connection.ioContext);
  start(
    [&result, &timer](const beast::error_code &error, auto &&...) -> void
    {
      result = error;
      timer.cancel();
    });
  if (connection.deadline.has_value())
  {
    timer.expires_at(*connection.deadline);
    timer.async_wait(
      [&expired, &connection](const beast::error_code &error) -> void
      {
        if (error)
        {
          return;  // Cancelled: the operation finished first.
        }

        expired = true;
        cancelClientConnectionOnIoThread(connection);
      });
  }

  connection.ioContext.restart();
  connection.ioContext.run();
  connection.ioContext.restart();
  if (connection.cancelState && connection.cancelState->isCancelled())
  {
    return asio::error::operation_aborted;
  }
  return expired ? beast::error_code(beast::error::timeout) : result;
}
auto throwIfFailed(const beast::error_code &error) -> void
{
  if (error)
  {
    throw beast::system_error(error);
  }
}

auto closeAfterExchange(ClientConnection<tcp::socket> &connection) -> void
{
  shutdownClientConnection(*connection.stream);
}

#if MCP_SDK_ENABLE_TLS
auto closeAfterExchange(ClientConnection<ssl::stream<tcp::socket>> &connection) -> void
{
  // The response is complete: a peer that never answers close_notify cannot hold the
  // exchange past its deadline.
  const beast::error_code error = runClientOperation(connection, [&connection](auto handler) -> void { connection.stream->async_shutdown(std::move(handler)); });
  if (error && error != beast::error::timeout && !shouldIgnoreTlsShutdownError(error))
  {
    throw beast::system_error(error);
  }
}
#endif

/// Sends the request and reads the whole response within the connection's deadline; the
/// parser's body limit applies while the body arrives.
template<typename Stream>
auto exchangeWhole(ClientConnection<Stream> &connection, const beast_http::request<beast_http::string_body> &outbound) -> http::ServerResponse
{
  throwIfFailed(runClientOperation(connection, [&connection, &outbound](auto handler) -> void { beast_http::async_write(*connection.stream, outbound, std::move(handler)); }));
  throwIfFailed(
    runClientOperation(connection, [&connection](auto handler) -> void { beast_http::async_read(*connection.stream, connection.buffer, connection.parser, std::move(handler)); }));
  http::ServerResponse response = toServerResponse(connection.parser.get());
  closeAfterExchange(connection);
  return response;
}

/// True when a response whose header was just read is an open
/// `text/event-stream`: its body is delimited by chunked framing or by the
/// connection closing, not by Content-Length.
auto isOpenEventStream(const beast_http::response_parser<beast_http::string_body> &parser) -> bool
{
  if (parser.is_done() || parser.content_length().has_value())
  {
    return false;
  }

  const auto contentTypeValue = parser.get()[beast_http::field::content_type];
  std::string contentType = http::detail::toLowerAscii(std::string_view(contentTypeValue.data(), contentTypeValue.size()));
  const std::size_t parametersSeparator = contentType.find(';');
  if (parametersSeparator != std::string::npos)
  {
    contentType.erase(parametersSeparator);
  }

  return http::detail::trimAsciiWhitespace(contentType) == "text/event-stream";
}

/// Parses the body bytes already buffered behind the header without waiting
/// for more, and returns them decoded. The parser stays non-eager: each put
/// (and each later read_some) completes per parsed element, so a body chunk
/// is handed over without waiting for the next chunk header.
template<typename Stream>
auto takeBufferedBody(ClientConnection<Stream> &connection) -> std::string
{
  beast_http::response_parser<beast_http::string_body> &parser = connection.parser;
  while (connection.buffer.size() > 0 && !parser.is_done())
  {
    beast::error_code error;
    const std::size_t consumed = parser.put(connection.buffer.data(), error);
    connection.buffer.consume(consumed);
    if (error == beast_http::error::need_more)
    {
      break;
    }

    if (error)
    {
      throw beast::system_error(error);
    }

    if (consumed == 0)
    {
      break;
    }
  }

  return std::exchange(parser.get().body(), std::string());
}

/// Live tail of a streamed response (ServerRequest::streamResponse): owns
/// the connection and reads the rest of the body on its own thread into an
/// SseStreamChannel. close() aborts a blocked read from any thread; the
/// destructor closes and joins.
///
/// Flow control: once the consumer leaves @p maxBufferedBytes unread, no
/// further read is started until it reads again, so a slow consumer makes
/// TCP push back on the server instead of growing this buffer.
template<typename Stream>
class StreamedResponseSource final : public http::SseStreamSource
{
public:
  StreamedResponseSource(std::unique_ptr<ClientConnection<Stream>> connection, std::size_t maxBufferedBytes)
    : connection_(std::move(connection))
    , maxBufferedBytes_(maxBufferedBytes)
  {
  }

  ~StreamedResponseSource() override
  {
    try
    {
      close();
    }
    catch (...)
    {
      // Destructors must not throw; the join below still waits for the reader.
    }

    if (reader_.joinable())
    {
      reader_.join();
    }
  }

  StreamedResponseSource(const StreamedResponseSource &) = delete;
  StreamedResponseSource(StreamedResponseSource &&) = delete;
  auto operator=(const StreamedResponseSource &) -> StreamedResponseSource & = delete;
  auto operator=(StreamedResponseSource &&) -> StreamedResponseSource & = delete;

  /// Starts the reader thread, or ends the stream at once when the body
  /// already completed.
  auto start() -> void
  {
    if (connection_->parser.is_done())
    {
      channel_.finish();
      return;
    }

    // Keeps the reader's event loop alive while reading is paused.
    work_.emplace(connection_->ioContext.get_executor());
    readMore();
    reader_ = std::thread(
      [this]() noexcept -> void
      {
        try
        {
          connection_->ioContext.run();
        }
        catch (...)
        {
          // A failing read ends the stream below.
        }

        try
        {
          channel_.finish();
        }
        catch (...)
        {
          // Nothing left to notify.
        }
      });
  }

  auto read(std::chrono::milliseconds maxWait) -> std::optional<std::string> override
  {
    std::optional<std::string> bytes = channel_.read(maxWait);
    resumeReading();
    return bytes;
  }

  auto setAvailabilityCallback(std::function<void()> callback) -> void override { channel_.setAvailabilityCallback(std::move(callback)); }

  auto close() -> void override
  {
    channel_.close();
    // The socket belongs to the reader thread's event loop: abort its read
    // there. After that loop ended the handler never runs and the socket
    // closes with the connection.
    asio::post(connection_->ioContext,
               [this]() -> void
               {
                 beast::error_code error;
                 beast::get_lowest_layer(*connection_->stream).cancel(error);
                 beast::get_lowest_layer(*connection_->stream).close(error);
                 work_.reset();
               });
  }

  [[nodiscard]] auto isClosed() const -> bool override { return channel_.isClosed(); }

private:
  auto readMore() -> void
  {
    beast_http::async_read_some(*connection_->stream, connection_->buffer, connection_->parser, [this](beast::error_code error, std::size_t) -> void { onRead(error); });
  }

  auto onRead(beast::error_code error) -> void
  {
    std::string &body = connection_->parser.get().body();
    const bool accepted = body.empty() || channel_.write(body);
    body.clear();
    if (error || !accepted || connection_->parser.is_done())
    {
      channel_.finish();
      work_.reset();
      return;
    }

    {
      // Checked under pauseMutex_ so a consumer that drains the buffer
      // concurrently either sees the pause (and resumes) or is seen here.
      const std::scoped_lock lock(pauseMutex_);
      const std::size_t buffered = channel_.bufferedBytes();
      if (buffered > 0 && buffered >= maxBufferedBytes_)
      {
        paused_ = true;
        return;
      }
    }

    readMore();
  }

  /// Consumer side, after a read: restarts a paused reader on its loop.
  auto resumeReading() -> void
  {
    {
      const std::scoped_lock lock(pauseMutex_);
      if (!paused_)
      {
        return;
      }
      paused_ = false;
    }

    asio::post(connection_->ioContext, [this]() -> void { readMore(); });
  }

  std::unique_ptr<ClientConnection<Stream>> connection_;
  std::size_t maxBufferedBytes_;
  http::SseStreamChannel channel_;
  std::optional<asio::executor_work_guard<asio::io_context::executor_type>> work_;
  std::mutex pauseMutex_;
  bool paused_ = false;
  std::thread reader_;
};

/// Sends a request over an established connection and reads the response.
/// With `streamResponse`, an open `text/event-stream` response returns after
/// its header and the body bytes already received; the connection then moves
/// into the response's live source, which holds at most
/// @p maxStreamedBufferBytes unread (see StreamedResponseSource) and reads
/// without a deadline. Every other response is read whole. The write, the
/// header and a body read whole run within the connection's deadline.
template<typename Stream, typename OnBeforeLiveHandoff>
auto exchangeOverConnection(std::unique_ptr<ClientConnection<Stream>> &connection,
                            const beast_http::request<beast_http::string_body> &outbound,
                            bool streamResponse,
                            std::size_t maxStreamedBufferBytes,
                            OnBeforeLiveHandoff onBeforeLiveHandoff) -> http::ServerResponse
{
  if (!streamResponse)
  {
    return exchangeWhole(*connection, outbound);
  }

  ClientConnection<Stream> &exchange = *connection;
  beast_http::response_parser<beast_http::string_body> &parser = exchange.parser;
  throwIfFailed(runClientOperation(exchange, [&exchange, &outbound](auto handler) -> void { beast_http::async_write(*exchange.stream, outbound, std::move(handler)); }));
  throwIfFailed(
    runClientOperation(exchange, [&exchange, &parser](auto handler) -> void { beast_http::async_read_header(*exchange.stream, exchange.buffer, parser, std::move(handler)); }));
  if (!isOpenEventStream(parser))
  {
    throwIfFailed(
      runClientOperation(exchange, [&exchange, &parser](auto handler) -> void { beast_http::async_read(*exchange.stream, exchange.buffer, parser, std::move(handler)); }));
    http::ServerResponse response = toServerResponse(parser.get());
    closeAfterExchange(exchange);
    return response;
  }

  // The body lasts as long as the stream stays open.
  parser.body_limit(std::numeric_limits<std::uint64_t>::max());

  http::ServerResponse response;
  response.statusCode = static_cast<std::uint16_t>(parser.get().result_int());
  response.headers = toHeaderList(parser.get().base());
  response.body = takeBufferedBody(*connection);

  // Detach pre-header cancellation before moving the connection onto
  // StreamedResponseSource's reader thread, drain any posted cancel handler on
  // this thread, and abort cleanly if cancellation raced with the header read.
  onBeforeLiveHandoff();
  connection->ioContext.restart();
  connection->ioContext.poll();
  connection->ioContext.restart();
  if (connection->cancelState && connection->cancelState->isCancelled())
  {
    cancelClientConnectionOnIoThread(*connection);
    throw beast::system_error(asio::error::operation_aborted);
  }
  connection->cancelState.reset();

  auto live = std::make_shared<StreamedResponseSource<Stream>>(std::move(connection), maxStreamedBufferBytes);
  live->start();
  http::SseStreamResponse sse;
  sse.live = std::move(live);
  response.sse = std::move(sse);
  return response;
}
auto applyConnectionTimeout(beast::tcp_stream &stream, std::chrono::milliseconds timeout) -> void
{
  if (timeout.count() > 0)
  {
    stream.expires_after(timeout);
  }
}

#if MCP_SDK_ENABLE_TLS
using TlsServerStream = ssl::stream<beast::tcp_stream>;

auto applyConnectionTimeout(TlsServerStream &stream, std::chrono::milliseconds timeout) -> void
{
  if (timeout.count() > 0)
  {
    beast::get_lowest_layer(stream).expires_after(timeout);
  }
}
#endif

// ---------------------------------------------------------------------------
// Async session classes
// ---------------------------------------------------------------------------

/// Maximum serialized HTTP request header size (start line + header fields).
/// Kept independent of RuntimeLimits::maxMessageSizeBytes so raising the body
/// limit (e.g. 24 MiB for Skills) does not uncap header buffering and lowering
/// the body limit (e.g. 32 bytes) still admits valid HTTP headers.
constexpr std::uint32_t kMaxHttpRequestHeaderBytes = 64U * 1024U;
/// Bounded discard cap when tearing down a rejected oversized request cleanly
/// (RFC 9112 section 9.6) so clients can read the 413/431 response without a
/// TCP reset while preventing unbounded reads from a hostile peer.
constexpr std::size_t kMaxErrorDrainBytes = 2U * 1024U * 1024U;
constexpr std::chrono::milliseconds kMaxErrorDrainTimeout {500};

auto makeLimitErrorResponse(unsigned httpVersion, beast_http::status status, std::string_view message) -> beast_http::response<beast_http::string_body>
{
  beast_http::response<beast_http::string_body> response {status, httpVersion != 0U ? httpVersion : 11U};
  response.keep_alive(false);
  response.set(beast_http::field::content_type, "text/plain");
  response.body() = std::string(message);
  response.prepare_payload();
  return response;
}

auto errorDrainTimeout(std::chrono::milliseconds connectionIoTimeout) -> std::chrono::milliseconds
{
  if (connectionIoTimeout.count() > 0 && connectionIoTimeout < kMaxErrorDrainTimeout)
  {
    return connectionIoTimeout;
  }
  return kMaxErrorDrainTimeout;
}

/// `limit` from now as a timer deadline; time_point::max() without a positive
/// limit or when the limit does not fit the clock.
auto timerDeadlineAfter(std::chrono::milliseconds limit) -> asio::steady_timer::time_point
{
  const asio::steady_timer::time_point now = asio::steady_timer::clock_type::now();
  if (limit.count() <= 0 || limit >= std::chrono::duration_cast<std::chrono::milliseconds>(asio::steady_timer::time_point::max() - now))
  {
    return asio::steady_timer::time_point::max();
  }

  return now + limit;
}

/// Runs a request handler or the continuation of a deferred request. An
/// exception is reported and becomes a 500 response.
template<typename Call>
auto guardedHandlerCall(const HttpServerOptions &options, Call &&call) -> decltype(call())
{
  try
  {
    return call();
  }
  catch (const std::exception &error)
  {
    reportCurrentException(options.errorReporter, "HttpServerRuntime");
    http::ServerResponse errorResponse;
    errorResponse.statusCode = static_cast<std::uint16_t>(beast_http::status::internal_server_error);
    errorResponse.body = std::string("Internal server error: ") + error.what();
    http::setHeader(errorResponse.headers, http::kHeaderContentType, "text/plain");
    return errorResponse;
  }
  catch (...)
  {
    reportCurrentException(options.errorReporter, "HttpServerRuntime");
    http::ServerResponse errorResponse;
    errorResponse.statusCode = static_cast<std::uint16_t>(beast_http::status::internal_server_error);
    errorResponse.body = "Internal server error";
    http::setHeader(errorResponse.headers, http::kHeaderContentType, "text/plain");
    return errorResponse;
  }
}

/// Writes an open SSE response whose later events arrive through
/// SseStreamResponse::live: `Transfer-Encoding: chunked`, status, headers and
/// the initial body at once, then one chunk per batch of bytes the source
/// yields, then the last chunk once the source ends. Mixed into the session
/// classes (CRTP); every member runs on the session strand.
///
/// No thread waits for data: an idle session keeps a timer pending that the
/// source's availability callback cancels through the strand. A read stays
/// pending on the connection throughout, so a client that goes away ends the
/// stream (closing the source) without waiting for the next write, and the
/// session's cancel() (HttpServerRuntime::stop) aborts every pending
/// operation, which ends the stream as well. The per-operation
/// connectionIoTimeout applies to each write, never to the idle wait; the
/// idle timer fires at `limits.maxSseStreamDuration` after the response
/// started, which ends the response (last chunk) and closes the source.
template<typename Derived>
class LiveSseResponseWriter
{
public:
  LiveSseResponseWriter() = default;
  ~LiveSseResponseWriter() = default;
  LiveSseResponseWriter(const LiveSseResponseWriter &) = delete;
  LiveSseResponseWriter(LiveSseResponseWriter &&) = delete;
  auto operator=(const LiveSseResponseWriter &) -> LiveSseResponseWriter & = delete;
  auto operator=(LiveSseResponseWriter &&) -> LiveSseResponseWriter & = delete;

protected:
  [[nodiscard]] static auto isLiveResponse(const http::ServerResponse &response) -> bool
  {
    return response.sse.has_value() && response.sse->live != nullptr && !response.sse->terminateStream;
  }

  auto startLiveResponse(unsigned httpVersion, http::ServerResponse response) -> void
  {
    Derived &session = derived();
    liveSource_ = std::move(response.sse->live);
    livePendingChunk_ = std::move(response.body);
    liveIdleTimer_.emplace(session.strand_);
    liveWriteTimer_.emplace(session.strand_);
    liveDeadline_ = timerDeadlineAfter(session.options_.limits.maxSseStreamDuration);
    if (liveCancelled_)
    {
      endLiveResponse();
      return;
    }

    liveHeader_ = beast_http::response<beast_http::empty_body> {static_cast<beast_http::status>(response.statusCode), httpVersion != 0U ? httpVersion : 11U};
    liveHeader_.keep_alive(false);
    for (const http::Header &header : response.headers)
    {
      liveHeader_.set(header.name, header.value);
    }
    liveHeader_.chunked(true);
    liveHeaderSerializer_.emplace(liveHeader_);

    const std::weak_ptr<Derived> weakSession = session.weak_from_this();
    liveSource_->setAvailabilityCallback(
      [weakSession]() -> void
      {
        // Post onto the strand so live writes stay serialized on the session strand.
        if (const std::shared_ptr<Derived> self = weakSession.lock())
        {
          asio::post(self->strand_, [self]() -> void { self->onLiveDataAvailable(); });
        }
      });

    // Disable tcp_stream's built-in deadlines once before starting live I/O:
    // watchForDisconnect() carries no deadline and live writes are bounded by
    // the dedicated liveWriteTimer_, so peer bytes arriving mid-write can never
    // clear an active write deadline and write timeouts can never leak onto the
    // idle watch read.
    beast::get_lowest_layer(session.stream_).expires_never();
    watchForDisconnect();

    liveWriting_ = true;
    armLiveWriteTimeout();
    beast_http::async_write_header(
      session.stream_,
      *liveHeaderSerializer_,
      asio::bind_executor(session.strand_, [self = session.shared_from_this()](beast::error_code ec, std::size_t) -> void { self->onLiveWritten(ec); }));
  }

  /// Part of the session's cancel(); runs on the strand.
  auto cancelLiveResponse() noexcept -> void
  {
    liveCancelled_ = true;
    cancelLiveWriteTimeout();
    if (liveIdleTimer_.has_value())
    {
      try
      {
        liveIdleTimer_->cancel();
      }
      catch (...)
      {
        // The pending socket operations are cancelled as well and end the stream.
      }
    }
  }

private:
  auto derived() -> Derived & { return static_cast<Derived &>(*this); }

  auto watchForDisconnect() -> void
  {
    Derived &session = derived();
    liveWatching_ = true;
    session.stream_.async_read_some(
      asio::buffer(liveWatchBuffer_),
      asio::bind_executor(session.strand_, [self = session.shared_from_this()](beast::error_code ec, std::size_t) -> void { self->onWatchRead(ec); }));
  }
  auto onWatchRead(beast::error_code ec) -> void
  {
    liveWatching_ = false;
    if (liveEnded_)
    {
      completeLiveResponse();
      return;
    }

    // An error means the client went away (or the session was cancelled);
    // bytes sent after the request are ignored.
    if (ec || liveCancelled_)
    {
      endLiveResponse();
      return;
    }

    watchForDisconnect();
  }

  auto onLiveWritten(beast::error_code ec) -> void
  {
    liveWriting_ = false;
    cancelLiveWriteTimeout();
    if (liveEnded_)
    {
      completeLiveResponse();
      return;
    }
    if (ec || liveLastChunkWritten_)
    {
      endLiveResponse();
      return;
    }

    writeNextLiveChunk();
  }

  auto writeNextLiveChunk() -> void
  {
    if (liveCancelled_)
    {
      endLiveResponse();
      return;
    }

    if (asio::steady_timer::clock_type::now() >= liveDeadline_)
    {
      // maxSseStreamDuration: the response ends here; its producer sees the
      // source closed and stops delivering to it.
      liveSource_->close();
      livePendingChunk_.clear();
      writeLastLiveChunk();
      return;
    }

    if (livePendingChunk_.empty())
    {
      std::optional<std::string> next = liveSource_->read(std::chrono::milliseconds {0});
      if (!next.has_value())
      {
        writeLastLiveChunk();
        return;
      }

      if (next->empty())
      {
        waitForLiveData();
        return;
      }

      livePendingChunk_ = std::move(*next);
    }

    Derived &session = derived();
    liveChunk_ = std::exchange(livePendingChunk_, std::string());
    liveWriting_ = true;
    armLiveWriteTimeout();
    asio::async_write(session.stream_,
                      beast_http::make_chunk(asio::buffer(liveChunk_)),
                      asio::bind_executor(session.strand_, [self = session.shared_from_this()](beast::error_code ec, std::size_t) -> void { self->onLiveWritten(ec); }));
  }

  auto writeLastLiveChunk() -> void
  {
    Derived &session = derived();
    liveLastChunkWritten_ = true;
    liveWriting_ = true;
    armLiveWriteTimeout();
    asio::async_write(session.stream_,
                      beast_http::make_chunk_last(),
                      asio::bind_executor(session.strand_, [self = session.shared_from_this()](beast::error_code ec, std::size_t) -> void { self->onLiveWritten(ec); }));
  }

  auto waitForLiveData() -> void
  {
    Derived &session = derived();
    liveWaiting_ = true;
    liveIdleTimer_->expires_at(liveDeadline_);
    liveIdleTimer_->async_wait(asio::bind_executor(session.strand_, [self = session.shared_from_this()](beast::error_code) -> void { self->onLiveWake(); }));
  }
  auto onLiveWake() -> void
  {
    liveWaiting_ = false;
    if (liveEnded_)
    {
      completeLiveResponse();
      return;
    }

    writeNextLiveChunk();
  }

  auto onLiveDataAvailable() -> void
  {
    if (liveWaiting_ && liveIdleTimer_.has_value())
    {
      liveIdleTimer_->cancel();
    }
  }

  /// Ends the stream once: detaches from and closes the source, then aborts
  /// the operations still pending and closes the connection.
  auto endLiveResponse() -> void
  {
    if (liveEnded_)
    {
      return;
    }

    liveEnded_ = true;
    liveSource_->setAvailabilityCallback({});
    liveSource_->close();
    cancelLiveWriteTimeout();
    if (liveIdleTimer_.has_value())
    {
      liveIdleTimer_->cancel();
    }

    beast::error_code ec;
    auto &socket = beast::get_lowest_layer(derived().stream_).socket();
    socket.cancel(ec);
    socket.shutdown(tcp::socket::shutdown_both, ec);
    completeLiveResponse();
  }

  auto armLiveWriteTimeout() -> void
  {
    Derived &session = derived();
    if (!liveWriteTimer_.has_value())
    {
      return;
    }

    const asio::steady_timer::time_point deadline = timerDeadlineAfter(session.options_.connectionIoTimeout);
    if (deadline == asio::steady_timer::time_point::max())
    {
      return;
    }

    const std::uint64_t generation = ++liveWriteGeneration_;
    ++liveWriteTimersPending_;
    liveWriteTimer_->expires_at(deadline);
    liveWriteTimer_->async_wait(
      asio::bind_executor(session.strand_, [self = session.shared_from_this(), generation](beast::error_code ec) -> void { self->onLiveWriteTimeout(ec, generation); }));
  }

  auto cancelLiveWriteTimeout() noexcept -> void
  {
    ++liveWriteGeneration_;
    if (liveWriteTimer_.has_value())
    {
      try
      {
        liveWriteTimer_->cancel();
      }
      catch (...)
      {
        // Socket cancellation in endLiveResponse/cancel also aborts the write.
      }
    }
  }

  auto onLiveWriteTimeout(beast::error_code ec, std::uint64_t generation) -> void
  {
    if (liveWriteTimersPending_ > 0U)
    {
      --liveWriteTimersPending_;
    }
    if (liveEnded_)
    {
      completeLiveResponse();
      return;
    }
    if (ec || !liveWriting_ || generation != liveWriteGeneration_)
    {
      return;
    }

    endLiveResponse();
  }

  /// Finishes the session after the stream ended and its last pending
  /// operation completed.
  auto completeLiveResponse() -> void
  {
    if (!liveEnded_ || liveCompleted_ || liveWriting_ || liveWatching_ || liveWaiting_ || liveWriteTimersPending_ > 0U)
    {
      return;
    }

    liveCompleted_ = true;
    derived().finish();
  }
  std::shared_ptr<http::SseStreamSource> liveSource_;
  std::optional<asio::steady_timer> liveIdleTimer_;
  std::optional<asio::steady_timer> liveWriteTimer_;
  asio::steady_timer::time_point liveDeadline_ = asio::steady_timer::time_point::max();
  std::uint64_t liveWriteGeneration_ = 0U;
  std::size_t liveWriteTimersPending_ = 0U;
  beast_http::response<beast_http::empty_body> liveHeader_;
  std::optional<beast_http::response_serializer<beast_http::empty_body>> liveHeaderSerializer_;
  std::string livePendingChunk_;
  std::string liveChunk_;
  std::array<char, 256> liveWatchBuffer_ {};
  bool liveCancelled_ = false;
  bool liveWriting_ = false;
  bool liveWatching_ = false;
  bool liveWaiting_ = false;
  bool liveLastChunkWritten_ = false;
  bool liveEnded_ = false;
  bool liveCompleted_ = false;
};

/// The request handler of a session. A handler that answers every request
/// before it returns (HttpServerRuntime::setRequestHandler) is called without
/// a resume function, so no request pays for one it cannot use.
struct SessionRequestHandler
{
  http::HttpDeferrableRequestHandler call;
  bool defers = false;
};

/// Lets a session wait, without a thread, for a response its handler produces
/// later (HttpDeferrableRequestHandler). Mixed into the session classes
/// (CRTP); everything except calling the resume function runs on the session
/// strand.
///
/// While the session waits, a timer wait stays pending on its strand. That
/// wait keeps the session alive and the event loop busy, bounds the wait
/// (HttpServerOptions::deferredRequestTimeout, answered with 503) and gives
/// the session's cancel() (HttpServerRuntime::stop) something to abort. The
/// first of resume, deadline and cancel settles the request; the others then
/// do nothing.
template<typename Derived>
class DeferredResponseWaiter
{
public:
  DeferredResponseWaiter() = default;
  ~DeferredResponseWaiter() = default;
  DeferredResponseWaiter(const DeferredResponseWaiter &) = delete;
  DeferredResponseWaiter(DeferredResponseWaiter &&) = delete;
  auto operator=(const DeferredResponseWaiter &) -> DeferredResponseWaiter & = delete;
  auto operator=(DeferredResponseWaiter &&) -> DeferredResponseWaiter & = delete;

protected:
  /// The resume function of this session's request. It holds the session
  /// weakly, so a handler that keeps it does not keep the connection, and the
  /// io_context strongly: the session it locks for a moment on a foreign
  /// thread, and a continuation it queues after the event loop ended, are
  /// then destroyed no later than the context their socket belongs to.
  auto makeResumeFunction(unsigned httpVersion) -> http::HttpResumeFunction
  {
    Derived &session = derived();
    return [weakSession = session.weak_from_this(), ioContext = session.ioContext_.lock(), httpVersion](http::HttpResponseContinuation continuation) -> void
    {
      if (const std::shared_ptr<Derived> self = weakSession.lock())
      {
        asio::post(self->strand_, [self, httpVersion, continuation = std::move(continuation)]() mutable -> void { self->onDeferredResume(httpVersion, std::move(continuation)); });
      }
    };
  }

  /// Called once the handler returned no response.
  auto awaitDeferredResponse(unsigned httpVersion) -> void
  {
    Derived &session = derived();
    if (session.cancelled_)
    {
      session.finish();
      return;
    }

    deferredPhase_ = DeferredPhase::kWaiting;
    deferredHttpVersion_ = httpVersion;
    deferredTimer_.emplace(session.strand_);
    deferredTimer_->expires_at(timerDeadlineAfter(session.options_.deferredRequestTimeout));
    deferredTimer_->async_wait(asio::bind_executor(session.strand_, [self = session.shared_from_this()](beast::error_code ec) -> void { self->onDeferredTimer(ec); }));
  }

  /// Part of the session's cancel(); runs on the strand.
  auto cancelDeferredResponse() noexcept -> void
  {
    if (deferredPhase_ != DeferredPhase::kWaiting)
    {
      return;
    }

    deferredPhase_ = DeferredPhase::kSettled;
    deferredCancelled_ = true;
    deferredTimer_->cancel();
  }

private:
  enum class DeferredPhase : std::uint8_t
  {
    kIdle,
    kWaiting,
    kSettled,
  };

  auto derived() noexcept -> Derived & { return static_cast<Derived &>(*this); }

  auto onDeferredResume(unsigned httpVersion, http::HttpResponseContinuation continuation) -> void
  {
    if (deferredPhase_ != DeferredPhase::kWaiting)
    {
      return;
    }

    Derived &session = derived();
    deferredPhase_ = DeferredPhase::kSettled;
    deferredTimer_->cancel();
    if (!continuation)
    {
      session.sendResponse(httpVersion, deferredFailureResponse(beast_http::status::internal_server_error, "Internal server error"));
      return;
    }

    session.sendResponse(httpVersion, guardedHandlerCall(session.options_, continuation));
  }

  auto onDeferredTimer(beast::error_code ec) -> void
  {
    Derived &session = derived();
    if (deferredCancelled_)
    {
      session.finish();
      return;
    }

    if (ec || deferredPhase_ != DeferredPhase::kWaiting)
    {
      // Aborted by a resume, which sends the response.
      return;
    }

    deferredPhase_ = DeferredPhase::kSettled;
    reportError(session.options_.errorReporter, "HttpServerRuntime", "Deferred request was not resumed before deferredRequestTimeout");
    session.sendResponse(deferredHttpVersion_, deferredFailureResponse(beast_http::status::service_unavailable, "Request processing timed out."));
  }

  static auto deferredFailureResponse(beast_http::status status, std::string_view message) -> http::ServerResponse
  {
    http::ServerResponse response;
    response.statusCode = static_cast<std::uint16_t>(status);
    response.body = std::string(message);
    http::setHeader(response.headers, http::kHeaderContentType, "text/plain");
    return response;
  }

  std::optional<asio::steady_timer> deferredTimer_;
  DeferredPhase deferredPhase_ = DeferredPhase::kIdle;
  bool deferredCancelled_ = false;
  unsigned deferredHttpVersion_ = 11U;
};

class PlainSession
  : public Session
  , public LiveSseResponseWriter<PlainSession>
  , public DeferredResponseWaiter<PlainSession>
  , public std::enable_shared_from_this<PlainSession>
{
  friend class LiveSseResponseWriter<PlainSession>;
  friend class DeferredResponseWaiter<PlainSession>;

public:
  PlainSession(std::weak_ptr<asio::io_context> ioContext,
               tcp::socket socket,
               HttpServerOptions options,
               SessionRegistry &registry,
               std::function<void()> onDone,
               SessionRequestHandler requestHandler)
    : ioContext_(std::move(ioContext))
    , stream_(std::move(socket))
    , strand_(asio::make_strand(stream_.socket().get_executor()))
    , options_(std::move(options))
    , registry_(registry)
    , onDone_(std::move(onDone))
    , requestHandler_(std::move(requestHandler))
  {
  }

  /// Registers this session's position before start(): finish() unregisters
  /// itself so the registry stays proportional to live sessions.
  auto setRegistryPosition(SessionRegistry::Position position) noexcept -> void { position_ = position; }

  auto cancel() noexcept -> void override
  {
    // Runs on the session strand, serialized with this session's handlers:
    // the socket cancel cannot race an in-flight read/write.
    try
    {
      asio::dispatch(strand_,
                     [self = shared_from_this()]() noexcept -> void
                     {
                       self->cancelled_ = true;
                       self->cancelLiveResponse();
                       self->cancelDeferredResponse();
                       beast::error_code ec;
                       self->stream_.socket().cancel(ec);
                     });
    }
    catch (...)
    {
      // Dispatch failure (should not happen on a live loop): fall back to a
      // direct cancellation.
      beast::error_code ec;
      stream_.socket().cancel(ec);
    }
  }

  auto start() -> void
  {
    // Initiate the first operation on the strand: every subsequent op is
    // initiated from a strand-dispatched handler, so the whole session is
    // serialized on strand_.
    asio::dispatch(strand_, beast::bind_front_handler(&PlainSession::doRead, shared_from_this()));
  }

  auto doRead() -> void
  {
    parser_.emplace();
    parser_->header_limit(kMaxHttpRequestHeaderBytes);
    parser_->body_limit(static_cast<std::uint64_t>(options_.limits.maxMessageSizeBytes));
    applyConnectionTimeout(stream_, options_.connectionIoTimeout);
    beast_http::async_read(stream_, buffer_, *parser_, asio::bind_executor(strand_, beast::bind_front_handler(&PlainSession::onRead, shared_from_this())));
  }

  auto onRead(beast::error_code ec, std::size_t) -> void
  {
    if (ec == beast_http::error::body_limit)
    {
      const unsigned httpVersion = parser_.has_value() ? parser_->get().version() : 11U;
      buffer_.clear();
      drainBeforeClose_ = true;
      response_ = makeLimitErrorResponse(httpVersion, beast_http::status::payload_too_large, "Request body exceeds configured max message size.");
      doWrite();
      return;
    }

    if (ec == beast_http::error::header_limit)
    {
      const unsigned httpVersion = parser_.has_value() ? parser_->get().version() : 11U;
      buffer_.clear();
      drainBeforeClose_ = true;
      response_ = makeLimitErrorResponse(httpVersion, beast_http::status::request_header_fields_too_large, "Request headers exceed maximum allowed size.");
      doWrite();
      return;
    }

    if (ec)
    {
      finish();
      return;
    }

    beast_http::request<beast_http::string_body> request = parser_->release();
    const unsigned httpVersion = request.version();
    std::optional<http::ServerResponse> serverResponse = dispatchRequest(std::move(request), httpVersion);
    if (!serverResponse.has_value())
    {
      awaitDeferredResponse(httpVersion);
      return;
    }

    sendResponse(httpVersion, std::move(*serverResponse));
  }

  auto sendResponse(unsigned httpVersion, http::ServerResponse serverResponse) -> void
  {
    if (isLiveResponse(serverResponse))
    {
      startLiveResponse(httpVersion, std::move(serverResponse));
      return;
    }

    response_ = toBeastResponse(httpVersion, std::move(serverResponse));
    doWrite();
  }

  auto doWrite() -> void
  {
    applyConnectionTimeout(stream_, options_.connectionIoTimeout);
    beast_http::async_write(stream_, response_, asio::bind_executor(strand_, beast::bind_front_handler(&PlainSession::onWrite, shared_from_this())));
  }

  auto onWrite(beast::error_code ec, std::size_t) -> void
  {
    if (ec)
    {
      reportError(options_.errorReporter, "HttpServerRuntime", std::string("PlainSession write error: ") + ec.message());
      beast::error_code shutdownEc;
      stream_.socket().shutdown(tcp::socket::shutdown_both, shutdownEc);
      finish();
      return;
    }

    if (drainBeforeClose_ && !cancelled_)
    {
      beast::error_code shutdownEc;
      stream_.socket().shutdown(tcp::socket::shutdown_send, shutdownEc);
      stream_.expires_after(errorDrainTimeout(options_.connectionIoTimeout));
      doDrainRead();
      return;
    }

    beast::error_code shutdownEc;
    stream_.socket().shutdown(tcp::socket::shutdown_both, shutdownEc);
    finish();
  }

  auto doDrainRead() -> void
  {
    stream_.async_read_some(asio::buffer(drainBuffer_), asio::bind_executor(strand_, beast::bind_front_handler(&PlainSession::onDrainRead, shared_from_this())));
  }

  auto onDrainRead(beast::error_code ec, std::size_t bytesTransferred) -> void
  {
    drainedBytes_ += bytesTransferred;
    if (ec || bytesTransferred == 0U || drainedBytes_ >= kMaxErrorDrainBytes)
    {
      beast::error_code shutdownEc;
      stream_.socket().shutdown(tcp::socket::shutdown_receive, shutdownEc);
      finish();
      return;
    }

    doDrainRead();
  }
  auto finish() noexcept -> void
  {
    // Unregister first: the registry keeps this control block alive until
    // here (it holds the last weak_ptr), so completing the lifecycle now
    // keeps a long-lived server's registry at ~live-session size.
    if (position_.has_value())
    {
      registry_.unregisterSession(*position_);
      position_.reset();
    }
    if (onDone_)
      onDone_();
  }

private:
  auto dispatchRequest(beast_http::request<beast_http::string_body> request, unsigned httpVersion) -> std::optional<http::ServerResponse>
  {
    const std::optional<http::ServerRequestMethod> method = toServerRequestMethod(request.method());
    if (!method.has_value())
    {
      http::ServerResponse methodNotAllowed;
      methodNotAllowed.statusCode = static_cast<std::uint16_t>(beast_http::status::method_not_allowed);
      return methodNotAllowed;
    }

    if (!requestHandler_.call)
    {
      http::ServerResponse unavailable;
      unavailable.statusCode = static_cast<std::uint16_t>(beast_http::status::service_unavailable);
      unavailable.body = "No HTTP request handler configured.";
      http::setHeader(unavailable.headers, http::kHeaderContentType, "text/plain");
      return unavailable;
    }

    const auto translated = std::make_shared<http::ServerRequest>();
    translated->method = *method;
    translated->path = std::string(request.target());
    translated->headers = toHeaderList(request.base());
    translated->body = std::move(request.body());
    return guardedHandlerCall(options_,
                              [this, &translated, httpVersion]() -> std::optional<http::ServerResponse>
                              { return requestHandler_.call(translated, requestHandler_.defers ? makeResumeFunction(httpVersion) : http::HttpResumeFunction {}); });
  }

  /// Weak: a handler queued in the context owns its session, so a session owning the context
  /// would be a cycle. See DeferredResponseWaiter::makeResumeFunction.
  std::weak_ptr<asio::io_context> ioContext_;
  beast::tcp_stream stream_;
  asio::strand<asio::any_io_executor> strand_;
  beast::flat_buffer buffer_;
  std::optional<beast_http::request_parser<beast_http::string_body>> parser_;
  beast_http::response<beast_http::string_body> response_;
  bool drainBeforeClose_ = false;
  bool cancelled_ = false;
  std::size_t drainedBytes_ = 0U;
  std::array<char, 4096> drainBuffer_ {};
  HttpServerOptions options_;
  SessionRegistry &registry_;
  std::optional<SessionRegistry::Position> position_;
  std::function<void()> onDone_;
  SessionRequestHandler requestHandler_;
};

#if MCP_SDK_ENABLE_TLS
class TlsSession
  : public Session
  , public LiveSseResponseWriter<TlsSession>
  , public DeferredResponseWaiter<TlsSession>
  , public std::enable_shared_from_this<TlsSession>
{
  friend class LiveSseResponseWriter<TlsSession>;
  friend class DeferredResponseWaiter<TlsSession>;

public:
  TlsSession(std::weak_ptr<asio::io_context> ioContext,
             tcp::socket socket,
             std::shared_ptr<ssl::context> tlsContext,
             HttpServerOptions options,
             SessionRegistry &registry,
             std::function<void()> onDone,
             SessionRequestHandler requestHandler)
    : ioContext_(std::move(ioContext))
    , stream_(std::move(socket), *tlsContext)
    , strand_(asio::make_strand(beast::get_lowest_layer(stream_).socket().get_executor()))
    , tlsContext_(std::move(tlsContext))
    , options_(std::move(options))
    , registry_(registry)
    , onDone_(std::move(onDone))
    , requestHandler_(std::move(requestHandler))
  {
  }

  /// Registers this session's position before start(): finish() unregisters
  /// itself so the registry stays proportional to live sessions.
  auto setRegistryPosition(SessionRegistry::Position position) noexcept -> void { position_ = position; }

  auto cancel() noexcept -> void override
  {
    // Runs on the session strand, serialized with this session's handlers:
    // the socket cancel cannot race an in-flight handshake/read/write.
    try
    {
      asio::dispatch(strand_,
                     [self = shared_from_this()]() noexcept -> void
                     {
                       self->cancelled_ = true;
                       self->cancelLiveResponse();
                       self->cancelDeferredResponse();
                       // Cancel on the underlying TCP stream: aborts a pending
                       // handshake, read, or write; the corresponding handler
                       // observes operation_aborted.
                       beast::error_code ec;
                       beast::get_lowest_layer(self->stream_).socket().cancel(ec);
                     });
    }
    catch (...)
    {
      // Dispatch failure (should not happen on a live loop): fall back to a
      // direct cancellation.
      beast::error_code ec;
      beast::get_lowest_layer(stream_).socket().cancel(ec);
    }
  }

  auto start() -> void
  {
    // Initiate the first operation on the strand: every subsequent op is
    // initiated from a strand-dispatched handler, so the whole session is
    // serialized on strand_.
    asio::dispatch(strand_, beast::bind_front_handler(&TlsSession::doHandshake, shared_from_this()));
  }

  auto doHandshake() -> void
  {
    applyConnectionTimeout(stream_, options_.connectionIoTimeout);
    stream_.async_handshake(ssl::stream_base::server, asio::bind_executor(strand_, beast::bind_front_handler(&TlsSession::onHandshake, shared_from_this())));
  }

  auto onHandshake(beast::error_code ec) -> void
  {
    if (ec)
    {
      finish();
      return;
    }
    doRead();
  }

  auto doRead() -> void
  {
    parser_.emplace();
    parser_->header_limit(kMaxHttpRequestHeaderBytes);
    parser_->body_limit(static_cast<std::uint64_t>(options_.limits.maxMessageSizeBytes));
    applyConnectionTimeout(stream_, options_.connectionIoTimeout);
    beast_http::async_read(stream_, buffer_, *parser_, asio::bind_executor(strand_, beast::bind_front_handler(&TlsSession::onRead, shared_from_this())));
  }

  auto onRead(beast::error_code ec, std::size_t) -> void
  {
    if (ec == beast_http::error::body_limit)
    {
      const unsigned httpVersion = parser_.has_value() ? parser_->get().version() : 11U;
      buffer_.clear();
      drainBeforeClose_ = true;
      response_ = makeLimitErrorResponse(httpVersion, beast_http::status::payload_too_large, "Request body exceeds configured max message size.");
      doWrite();
      return;
    }

    if (ec == beast_http::error::header_limit)
    {
      const unsigned httpVersion = parser_.has_value() ? parser_->get().version() : 11U;
      buffer_.clear();
      drainBeforeClose_ = true;
      response_ = makeLimitErrorResponse(httpVersion, beast_http::status::request_header_fields_too_large, "Request headers exceed maximum allowed size.");
      doWrite();
      return;
    }

    if (ec)
    {
      finish();
      return;
    }

    beast_http::request<beast_http::string_body> request = parser_->release();
    const unsigned httpVersion = request.version();
    std::optional<http::ServerResponse> serverResponse = dispatchRequest(std::move(request), httpVersion);
    if (!serverResponse.has_value())
    {
      awaitDeferredResponse(httpVersion);
      return;
    }

    sendResponse(httpVersion, std::move(*serverResponse));
  }

  auto sendResponse(unsigned httpVersion, http::ServerResponse serverResponse) -> void
  {
    if (isLiveResponse(serverResponse))
    {
      startLiveResponse(httpVersion, std::move(serverResponse));
      return;
    }

    response_ = toBeastResponse(httpVersion, std::move(serverResponse));
    doWrite();
  }

  auto doWrite() -> void
  {
    applyConnectionTimeout(stream_, options_.connectionIoTimeout);
    beast_http::async_write(stream_, response_, asio::bind_executor(strand_, beast::bind_front_handler(&TlsSession::onWrite, shared_from_this())));
  }

  auto onWrite(beast::error_code ec, std::size_t) -> void
  {
    if (ec)
    {
      reportError(options_.errorReporter, "HttpServerRuntime", std::string("TlsSession write error: ") + ec.message());
    }
    else if (drainBeforeClose_)
    {
      if (cancelled_)
      {
        beast::error_code shutdownEc;
        beast::get_lowest_layer(stream_).socket().shutdown(tcp::socket::shutdown_both, shutdownEc);
        finish();
        return;
      }
      beast::get_lowest_layer(stream_).expires_after(errorDrainTimeout(options_.connectionIoTimeout));
      stream_.async_shutdown(asio::bind_executor(strand_, beast::bind_front_handler(&TlsSession::onDrainTlsShutdown, shared_from_this())));
      return;
    }

    {
      beast::error_code shutdownEc;
      stream_.shutdown(shutdownEc);
      if (shutdownEc && shutdownEc != asio::error::eof && shutdownEc != asio::ssl::error::stream_truncated)
      {
        // Close-notify failed with an unexpected error — report it.
        reportError(options_.errorReporter, "HttpServerRuntime", std::string("TlsSession shutdown error: ") + shutdownEc.message());
      }
    }
    finish();
  }

  auto onDrainTlsShutdown(beast::error_code ec) -> void
  {
    if (cancelled_ || ec == asio::error::operation_aborted || ec == beast::error::timeout)
    {
      beast::error_code shutdownEc;
      beast::get_lowest_layer(stream_).socket().shutdown(tcp::socket::shutdown_both, shutdownEc);
      finish();
      return;
    }

    beast::error_code shutdownEc;
    beast::get_lowest_layer(stream_).socket().shutdown(tcp::socket::shutdown_send, shutdownEc);
    beast::get_lowest_layer(stream_).expires_after(errorDrainTimeout(options_.connectionIoTimeout));
    doDrainRead();
  }

  auto doDrainRead() -> void
  {
    beast::get_lowest_layer(stream_).async_read_some(asio::buffer(drainBuffer_),
                                                     asio::bind_executor(strand_, beast::bind_front_handler(&TlsSession::onDrainRead, shared_from_this())));
  }

  auto onDrainRead(beast::error_code ec, std::size_t bytesTransferred) -> void
  {
    drainedBytes_ += bytesTransferred;
    if (ec || bytesTransferred == 0U || drainedBytes_ >= kMaxErrorDrainBytes)
    {
      beast::error_code shutdownEc;
      beast::get_lowest_layer(stream_).socket().shutdown(tcp::socket::shutdown_receive, shutdownEc);
      finish();
      return;
    }

    doDrainRead();
  }
  auto finish() noexcept -> void
  {
    // Unregister first: the registry keeps this control block alive until
    // here (it holds the last weak_ptr), so completing the lifecycle now
    // keeps a long-lived server's registry at ~live-session size.
    if (position_.has_value())
    {
      registry_.unregisterSession(*position_);
      position_.reset();
    }
    if (onDone_)
      onDone_();
  }

private:
  auto dispatchRequest(beast_http::request<beast_http::string_body> request, unsigned httpVersion) -> std::optional<http::ServerResponse>
  {
    const std::optional<http::ServerRequestMethod> method = toServerRequestMethod(request.method());
    if (!method.has_value())
    {
      http::ServerResponse methodNotAllowed;
      methodNotAllowed.statusCode = static_cast<std::uint16_t>(beast_http::status::method_not_allowed);
      return methodNotAllowed;
    }

    if (!requestHandler_.call)
    {
      http::ServerResponse unavailable;
      unavailable.statusCode = static_cast<std::uint16_t>(beast_http::status::service_unavailable);
      unavailable.body = "No HTTP request handler configured.";
      http::setHeader(unavailable.headers, http::kHeaderContentType, "text/plain");
      return unavailable;
    }

    const auto translated = std::make_shared<http::ServerRequest>();
    translated->method = *method;
    translated->path = std::string(request.target());
    translated->headers = toHeaderList(request.base());
    translated->body = std::move(request.body());
    return guardedHandlerCall(options_,
                              [this, &translated, httpVersion]() -> std::optional<http::ServerResponse>
                              { return requestHandler_.call(translated, requestHandler_.defers ? makeResumeFunction(httpVersion) : http::HttpResumeFunction {}); });
  }

  /// Weak: a handler queued in the context owns its session, so a session owning the context
  /// would be a cycle. See DeferredResponseWaiter::makeResumeFunction.
  std::weak_ptr<asio::io_context> ioContext_;
  ssl::stream<beast::tcp_stream> stream_;
  asio::strand<asio::any_io_executor> strand_;
  std::shared_ptr<ssl::context> tlsContext_;
  beast::flat_buffer buffer_;
  std::optional<beast_http::request_parser<beast_http::string_body>> parser_;
  beast_http::response<beast_http::string_body> response_;
  bool drainBeforeClose_ = false;
  bool cancelled_ = false;
  std::size_t drainedBytes_ = 0U;
  std::array<char, 4096> drainBuffer_ {};
  HttpServerOptions options_;
  SessionRegistry &registry_;
  std::optional<SessionRegistry::Position> position_;
  std::function<void()> onDone_;
  SessionRequestHandler requestHandler_;
};
#endif

}  // namespace

struct HttpServerRuntime::Impl
{
  explicit Impl(HttpServerOptions options)
    : options_(std::move(options))
  {
  }

  auto setRequestHandler(HttpRequestHandler handler) -> void
  {
    SessionRequestHandler adapted;
    if (handler)
    {
      adapted.call = [handler = std::move(handler)](const std::shared_ptr<const http::ServerRequest> &request,
                                                    const http::HttpResumeFunction &) -> std::optional<http::ServerResponse> { return handler(*request); };
    }

    const std::scoped_lock lock(mutex_);
    requestHandler_ = std::move(adapted);
  }

  auto setDeferrableRequestHandler(http::HttpDeferrableRequestHandler handler) -> void
  {
    const std::scoped_lock lock(mutex_);
    requestHandler_.defers = static_cast<bool>(handler);
    requestHandler_.call = std::move(handler);
  }

  auto start() -> void
  {
    const std::scoped_lock lifecycleLock(lifecycleMutex_);
    if (running_.load())
    {
      return;
    }

    if (serverThread_.joinable())
    {
      serverThread_.join();
    }

    running_.store(true);
    stopRequested_.store(false);

    std::promise<std::uint16_t> startupPromise;
    auto startupFuture = startupPromise.get_future();
    // Wrap the thread entrypoint in a noexcept boundary with exception reporting
    serverThread_ = std::thread(
      [this, startupPromise = std::move(startupPromise)]() mutable noexcept -> void
      {
        try
        {
          run(std::move(startupPromise));
        }
        catch (...)
        {
          reportCurrentException(options_.errorReporter, "HttpServerRuntime");
        }
      });

    try
    {
      localPort_.store(startupFuture.get());
    }
    catch (...)
    {
      running_.store(false);
      stopRequested_.store(true);
      if (serverThread_.joinable())
      {
        serverThread_.join();
      }

      throw;
    }
  }

  auto stop() noexcept -> void
  {
    const std::scoped_lock lock(lifecycleMutex_);
    if (!running_.load() && !serverThread_.joinable())
    {
      return;
    }

    stopRequested_.store(true);

    // Step 1: Close the acceptor from inside the io_context. The loop is
    // then *drained* rather than stopped: abandoning queued handlers with
    // io_context::stop() would leave the acceptor's cancelled accept
    // completion and any in-flight session I/O unprocessed, destroying those
    // Asio objects (and the sessions' sockets) only later when the
    // io_context is gone — a use-after-free of the context's service. The
    // joins below wait for every run() to return, which happens only after
    // the queue drained (operation_aborted accept completion, in-flight
    // session reads/writes bounded by each session's connectionIoTimeout).
    if (ioContext_)
    {
      std::promise<void> acceptorClosedPromise;
      auto acceptorClosedFuture = acceptorClosedPromise.get_future();
      try
      {
        // Close on the accept control strand so it is serialized with the
        // accept completion handler (and its doAccept() re-arm): a close
        // racing the accept chain from another thread is undefined behavior
        // in Asio. The handler observes operation_aborted and terminates
        // the chain by returning without re-accepting.
        if (acceptStrand_)
        {
          asio::dispatch(*acceptStrand_,
                         [this, closedPromise = std::move(acceptorClosedPromise)]() mutable -> void
                         {
                           beast::error_code ec;
                           if (acceptor_)
                           {
                             acceptor_->close(ec);
                           }
                           closedPromise.set_value();
                         });
        }
      }
      catch (...)
      {
        // Strand unusable (e.g. the server never completed startup): the
        // fallback below (after the bounded wait times out) closes directly.
      }
      if (!waitForLoopHandler(acceptorClosedFuture))
      {
        // Event loop not draining (e.g. it exited after a prior failure):
        // fall back to a direct close, exactly like the pre-drain behavior.
        beast::error_code ec;
        if (acceptor_)
        {
          acceptor_->close(ec);
        }
      }

      // Cancel every live session from inside the loop. Each session's
      // cancel() is dispatched onto that session's strand, so it is
      // serialized with the session's handlers (no concurrent socket
      // access); the aborted handlers then finish and unregister their
      // sessions during the drain below, so the registry empties itself.
      // This is what terminates sessions whose reads would otherwise stay
      // pending until connectionIoTimeout — including connectionIoTimeout
      // <= 0, which disables the deadline entirely.
      std::promise<void> sessionsCancelledPromise;
      auto sessionsCancelledFuture = sessionsCancelledPromise.get_future();
      asio::post(*ioContext_,
                 [this, cancelledPromise = std::move(sessionsCancelledPromise)]() mutable -> void
                 {
                   sessions_.cancelAll();
                   cancelledPromise.set_value();
                 });
      // No fallback needed: a dead loop makes the joins below return
      // immediately, and a live loop executes this post before them.
      static_cast<void>(waitForLoopHandler(sessionsCancelledFuture));
    }

    // Step 2: Join the server thread first. With the accept chain closed and
    // all sessions cancelled, its run() drains the remaining handlers
    // (operation_aborted accept completion and aborted session ops) and
    // returns — promptly even with idle connections and no deadlines.
    if (serverThread_.joinable())
    {
      serverThread_.join();
    }

    // Step 3: Join worker threads
    for (auto &w : workers_)
    {
      if (w.joinable())
      {
        w.join();
      }
    }

    running_.store(false);
  }

  [[nodiscard]] auto isRunning() const noexcept -> bool { return running_.load(); }

  [[nodiscard]] auto localPort() const noexcept -> std::uint16_t { return localPort_.load(); }

  auto run(std::promise<std::uint16_t> startupPromise) -> void
  {
    bool startupSignaled = false;

    try
    {
      // Determine concurrency: worker thread count
      std::size_t concurrencyHint = options_.workerThreadCount;
      if (concurrencyHint == 0U)
      {
        concurrencyHint = std::thread::hardware_concurrency();
      }
      if (concurrencyHint < 1U)
      {
        concurrencyHint = 1U;
      }
      if (concurrencyHint > 256U)
      {
        concurrencyHint = 256U;
      }

      // Destroy the previous acceptor AND the previous accept strand before
      // releasing the previous io_context: Asio io objects must not outlive
      // their io_context (their destructors touch the context's service —
      // an acceptor's socket service, a strand's strand_impl). stop()
      // closed the old acceptor from inside the loop and drained the loop,
      // so nothing is pending here and destruction is safe.
      acceptor_.reset();
      acceptStrand_.reset();

      ioContext_ = std::make_shared<asio::io_context>(static_cast<int>(concurrencyHint));
      acceptor_.emplace(*ioContext_);
      acceptStrand_.emplace(asio::make_strand(ioContext_->get_executor()));

      beast::error_code error;
      acceptor_->open(tcp::v4(), error);
      if (error)
      {
        throw std::runtime_error("HTTP server failed to open listen socket.");
      }

      // Enable SO_REUSEADDR to allow rebinding to the same port after server stops
      acceptor_->set_option(asio::socket_base::reuse_address(true), error);
      if (error)
      {
        // Proceed — some platforms (e.g. Windows with certain socket types)
        // may not support this option, but the server still functions.
      }

      const auto bindAddress = options_.endpoint.bindLocalhostOnly ? asio::ip::address_v4::loopback() : asio::ip::make_address_v4(options_.endpoint.bindAddress);
      acceptor_->bind(tcp::endpoint {bindAddress, options_.endpoint.port}, error);
      if (error)
      {
        throw std::runtime_error("HTTP server failed to bind listen socket.");
      }

      acceptor_->listen(asio::socket_base::max_listen_connections, error);
      if (error)
      {
        throw std::runtime_error("HTTP server failed to enter listen state.");
      }

      localPort_.store(acceptor_->local_endpoint(error).port());
      if (error || localPort_.load() == 0)
      {
        throw std::runtime_error("HTTP server failed to resolve bound local port.");
      }

#if MCP_SDK_ENABLE_TLS
      std::shared_ptr<ssl::context> tlsContext;
#endif

      if (options_.tls.has_value())
      {
#if MCP_SDK_ENABLE_TLS
        tlsContext = std::make_shared<ssl::context>(ssl::context::tls_server);
        configureServerTlsContext(*tlsContext, *options_.tls);
#else
        throw std::invalid_argument("Server TLS configuration requires MCP_SDK_ENABLE_TLS=ON.");
#endif
      }

      tlsContext_ = tlsContext;

      // Start the async accept chain
      doAccept();

      // Launch worker threads
      std::vector<std::thread> workers;
      workers.reserve(concurrencyHint);
      for (std::size_t i = 0; i < concurrencyHint; ++i)
      {
        workers.emplace_back(
          [this]() noexcept -> void
          {
            try
            {
              ioContext_->run();
            }
            catch (...)
            {
              reportCurrentException(options_.errorReporter, "HttpServerRuntime");
            }
          });
      }
      workers_ = std::move(workers);

      // The startup barrier is released LAST: start() returns (and releases
      // lifecycleMutex_) the instant this fires, so a stop() on the caller
      // thread must find every Impl mutation already done — the armed accept
      // chain's strand copies and the workers_ move would otherwise
      // race stop()'s unlocked reads of those members. The accept chain
      // stays pending until an io thread runs the loop, and the worker
      // threads above are already spinning, so arming before the barrier is
      // race-free and services backlog connections immediately.
      startupPromise.set_value(localPort_.load());
      startupSignaled = true;

      // The server thread runs the io_context event loop as well
      ioContext_->run();
    }
    catch (...)
    {
      if (!startupSignaled)
      {
        startupPromise.set_exception(std::current_exception());
      }
      reportCurrentException(options_.errorReporter, "HttpServerRuntime");
    }

    running_.store(false);
  }

  auto doAccept() -> void
  {
    // The accept chain is serialized through the persistent control strand:
    // in Asio the executor argument selects the peer socket's executor (the
    // plain io_context, so sessions stay concurrent), while the completion
    // handler is explicitly bound to the strand — that is what makes the
    // close() dispatched by stop() on the same strand race-free with the
    // handler's doAccept() re-arm.
    acceptor_->async_accept(
      ioContext_->get_executor(),
      asio::bind_executor(*acceptStrand_,
                          [this](beast::error_code ec, tcp::socket socket)
                          {
                            if (ec == asio::error::operation_aborted)
                            {
                              // acceptor.close() was called during stop — stop accepting
                              return;
                            }
                            if (ec)
                            {
                              // Transient error — retry the accept chain
                              doAccept();
                              return;
                            }

                            // Connection admission check — use single atomic increment to avoid
                            // the load-then-add gap (counter decremented by session finish on
                            // arbitrary worker threads outside the accept strand).
                            const std::size_t currentCount = activeConnectionCount_.fetch_add(1);
                            if (currentCount >= options_.limits.maxConnections)
                            {
                              activeConnectionCount_.fetch_sub(1);
                              beast::error_code closeEc;
                              socket.cancel(closeEc);
                              socket.shutdown(tcp::socket::shutdown_both, closeEc);
                              socket.close(closeEc);
                              doAccept();
                              return;
                            }

                            // Snapshot the handler under mutex for thread safety
                            SessionRequestHandler handler;
                            {
                              const std::scoped_lock lock(mutex_);
                              handler = requestHandler_;
                            }

                            if (options_.tls.has_value())
                            {
#if MCP_SDK_ENABLE_TLS
                              auto session = std::make_shared<TlsSession>(
                                ioContext_, std::move(socket), tlsContext_, options_, sessions_, [this]() noexcept -> void { activeConnectionCount_.fetch_sub(1); }, handler);
                              session->setRegistryPosition(sessions_.registerSession(session));
                              session->start();
#else
                              // TLS configured but SDK built without TLS — reject and release the admission slot.
                              activeConnectionCount_.fetch_sub(1);
                              beast::error_code closeEc;
                              socket.cancel(closeEc);
                              socket.shutdown(tcp::socket::shutdown_both, closeEc);
                              socket.close(closeEc);
#endif
                            }
                            else
                            {
                              auto session = std::make_shared<PlainSession>(
                                ioContext_, std::move(socket), options_, sessions_, [this]() noexcept -> void { activeConnectionCount_.fetch_sub(1); }, handler);
                              session->setRegistryPosition(sessions_.registerSession(session));
                              session->start();
                            }

                            doAccept();  // Accept the next connection
                          }));
  }

  auto wakeAcceptLoop() noexcept -> void
  {
    if (acceptor_)
    {
      beast::error_code ec;
      acceptor_->cancel(ec);
    }
  }

  HttpServerOptions options_;
  SessionRequestHandler requestHandler_;
  SessionRegistry sessions_;
  std::thread serverThread_;
  std::atomic<bool> stopRequested_ {false};
  std::atomic<bool> running_ {false};
  mutable std::mutex lifecycleMutex_;
  mutable std::mutex mutex_;
  std::shared_ptr<asio::io_context> ioContext_;
  // Control strand for the accept chain, engaged in run() once ioContext_
  // exists. A default-constructed strand<any_io_executor> holds an empty
  // executor (throws asio::bad_executor), and the strand object must not
  // outlive the io_context (its strand_impl dereferences the context's
  // service in the destructor) — hence optional + explicit reset ordering
  // in run().
  std::optional<asio::strand<asio::any_io_executor>> acceptStrand_;
  std::vector<std::thread> workers_;
  std::optional<tcp::acceptor> acceptor_;
  std::atomic<std::size_t> activeConnectionCount_ {0};
#if MCP_SDK_ENABLE_TLS
  std::shared_ptr<ssl::context> tlsContext_;
#endif
  std::atomic<std::uint16_t> localPort_ {0};
};

struct HttpClientRuntime::Impl
{
  explicit Impl(HttpClientOptions options)
    : options_(std::move(options))
    , endpoint_(parseEndpointUrl(options_.endpointUrl))
  {
    if (options_.endpointUrl.empty())
    {
      throw std::invalid_argument("HttpClientOptions.endpointUrl must not be empty.");
    }

#if !MCP_SDK_ENABLE_TLS
    if (endpoint_.useTls)
    {
      throw std::invalid_argument("HTTPS endpoints require MCP_SDK_ENABLE_TLS=ON.");
    }
#endif
  }

  /// Deadlines of one exchange, measured from its start.
  struct Deadlines
  {
    ClientDeadline connect;
    ClientDeadline request;
  };

  /// @p started plus @p timeout; no deadline when @p timeout is not positive
  /// or the deadline does not fit the clock (a huge timeout must not wrap
  /// into one that already passed).
  [[nodiscard]] static auto deadlineAfter(std::chrono::steady_clock::time_point started, std::chrono::milliseconds timeout) -> ClientDeadline
  {
    if (timeout.count() <= 0 || timeout >= std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::time_point::max() - started))
    {
      return std::nullopt;
    }

    return started + timeout;
  }

  [[nodiscard]] auto execute(const http::ServerRequest &request) const -> http::ServerResponse
  {
    const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    Deadlines deadlines;
    deadlines.request = deadlineAfter(started, options_.requestTimeout);
    deadlines.connect = deadlines.request;
    if (const ClientDeadline connectBy = deadlineAfter(started, options_.connectTimeout); connectBy.has_value())
    {
      deadlines.connect = deadlines.connect.has_value() ? std::min(*deadlines.connect, *connectBy) : *connectBy;
    }

    if (endpoint_.useTls)
    {
#if MCP_SDK_ENABLE_TLS
      return executeTls(request, deadlines);
#else
      throw std::runtime_error("TLS support is disabled (MCP_SDK_ENABLE_TLS=OFF).");
#endif
    }

    return executePlain(request, deadlines);
  }

  [[nodiscard]] auto buildRequest(const http::ServerRequest &request) const -> beast_http::request<beast_http::string_body>
  {
    std::string target = request.path.empty() ? endpoint_.path : request.path;
    if (target.empty())
    {
      target = "/";
    }

    if (!target.empty() && target.front() != '/')
    {
      target.insert(target.begin(), '/');
    }

    beast_http::request<beast_http::string_body> outbound {toBeastMethod(request.method), target, 11};
    outbound.body() = request.body;

    for (const http::Header &header : request.headers)
    {
      outbound.set(header.name, header.value);
    }

    if (!outbound.base().count(beast_http::field::host))
    {
      outbound.set(beast_http::field::host, hostHeaderValue(endpoint_));
    }

    // With an access token provider the transport attaches the provider's token, or none.
    if (!options_.accessTokenProvider && options_.bearerToken.has_value() && !options_.bearerToken->empty() && !outbound.base().count(beast_http::field::authorization))
    {
      outbound.set(beast_http::field::authorization, "Bearer " + *options_.bearerToken);
    }

    outbound.prepare_payload();
    return outbound;
  }

  template<typename Stream>
  auto limitResponseBody(ClientConnection<Stream> &connection) const -> void
  {
    if (options_.maxResponseBodyBytes > 0U)
    {
      connection.parser.body_limit(options_.maxResponseBodyBytes);
    }
  }

  class ExchangeCancelGuard
  {
  public:
    template<typename Stream>
    ExchangeCancelGuard(const Impl &impl, ClientConnection<Stream> &connection, std::shared_ptr<http::RequestCancellation> requestCancellation)
      : impl_(&impl)
      , state_(std::make_shared<InFlightCancelState>())
      , requestCancellation_(std::move(requestCancellation))
    {
      connection.cancelState = state_;
      state_->attach(&connection.ioContext, [&connection]() -> void { cancelClientConnectionOnIoThread(connection); });
      std::function<void()> cancelHook;
      if (requestCancellation_)
      {
        std::shared_ptr<InFlightCancelState> cancelTarget = state_;
        cancelHook = [cancelTarget = std::move(cancelTarget)]() -> void { cancelTarget->cancel(); };
      }
      {
        const std::scoped_lock lock(impl_->activeExchangesMutex_);
        impl_->activeExchanges_.push_back(state_);
      }
      if (requestCancellation_)
      {
        requestCancellation_->setHook(std::move(cancelHook));
      }
    }

    ~ExchangeCancelGuard() { release(); }

    ExchangeCancelGuard(const ExchangeCancelGuard &) = delete;
    ExchangeCancelGuard(ExchangeCancelGuard &&) = delete;
    auto operator=(const ExchangeCancelGuard &) -> ExchangeCancelGuard & = delete;
    auto operator=(ExchangeCancelGuard &&) -> ExchangeCancelGuard & = delete;

    auto release() noexcept -> void
    {
      if (released_)
      {
        return;
      }
      released_ = true;

      if (requestCancellation_)
      {
        requestCancellation_->clearHook();
      }

      std::vector<std::shared_ptr<InFlightCancelState>> dropped;
      {
        const std::scoped_lock lock(impl_->activeExchangesMutex_);
        std::vector<std::shared_ptr<InFlightCancelState>> &active = impl_->activeExchanges_;
        for (auto it = active.begin(); it != active.end();)
        {
          if (*it == state_)
          {
            dropped.push_back(std::move(*it));
            it = active.erase(it);
          }
          else
          {
            ++it;
          }
        }
      }
      dropped.clear();

      if (state_)
      {
        state_->detach();
      }
    }

  private:
    const Impl *impl_;
    std::shared_ptr<InFlightCancelState> state_;
    std::shared_ptr<http::RequestCancellation> requestCancellation_;
    bool released_ = false;
  };

  auto cancelInFlight() const noexcept -> void
  {
    std::vector<std::shared_ptr<InFlightCancelState>> snapshot;
    try
    {
      const std::scoped_lock lock(activeExchangesMutex_);
      snapshot = activeExchanges_;
    }
    catch (...)
    {
      // Out of memory: cancel any exchanges already collected.
    }

    for (const std::shared_ptr<InFlightCancelState> &state : snapshot)
    {
      if (state)
      {
        state->cancel();
      }
    }
  }

  template<typename Stream>
  [[nodiscard]] auto resolveEndpoints(ClientConnection<Stream> &connection) const -> std::vector<tcp::endpoint>
  {
    if (connection.cancelState && connection.cancelState->isCancelled())
    {
      throw beast::system_error(asio::error::operation_aborted);
    }

    const auto parsedPort = std::stoul(endpoint_.port);
    const auto portNumber = static_cast<std::uint16_t>(parsedPort);

    std::vector<tcp::endpoint> candidates;
    boost::system::error_code literalError;
    const asio::ip::address literalAddress = asio::ip::make_address(endpoint_.host, literalError);
    if (!literalError)
    {
      candidates.emplace_back(literalAddress, portNumber);
    }
    else if (options_.dnsResolver)
    {
      const std::vector<std::string> resolved = options_.dnsResolver(endpoint_.host);
      if (connection.cancelState && connection.cancelState->isCancelled())
      {
        throw beast::system_error(asio::error::operation_aborted);
      }
      if (resolved.empty())
      {
        throw std::runtime_error("DNS resolution returned no addresses for host '" + endpoint_.host + "'.");
      }

      candidates.reserve(resolved.size());
      for (const std::string &addressText : resolved)
      {
        boost::system::error_code parseError;
        const asio::ip::address parsedAddress = asio::ip::make_address(addressText, parseError);
        if (parseError)
        {
          throw std::runtime_error("DNS resolver returned an invalid IP address for host '" + endpoint_.host + "'.");
        }
        candidates.emplace_back(parsedAddress, portNumber);
      }
    }
    else
    {
      tcp::resolver &resolver = connection.resolver.emplace(connection.ioContext);
      tcp::resolver::results_type results;
      const beast::error_code resolveError =
        runClientOperation(connection,
                           [this, &resolver, &results](auto handler) -> void
                           {
                             resolver.async_resolve(endpoint_.host,
                                                    endpoint_.port,
                                                    [&results, handler = std::move(handler)](const beast::error_code &error, tcp::resolver::results_type resolved) mutable -> void
                                                    {
                                                      if (!error)
                                                      {
                                                        results = std::move(resolved);
                                                      }
                                                      handler(error);
                                                    });
                           });
      connection.resolver.reset();
      throwIfFailed(resolveError);

      for (const auto &entry : results)
      {
        candidates.push_back(entry.endpoint());
      }
      if (candidates.empty())
      {
        throw std::runtime_error("DNS resolution returned no addresses for host '" + endpoint_.host + "'.");
      }
    }

    if (!options_.addressFilter)
    {
      return candidates;
    }

    std::vector<tcp::endpoint> accepted;
    accepted.reserve(candidates.size());
    std::string firstRejected;
    for (const tcp::endpoint &candidate : candidates)
    {
      const std::string addressText = candidate.address().to_string();
      if (options_.addressFilter(addressText))
      {
        accepted.push_back(candidate);
      }
      else if (firstRejected.empty())
      {
        firstRejected = addressText;
      }
    }

    if (accepted.empty())
    {
      throw HttpClientAddressBlockedError(firstRejected, "Connection refused by address policy for host '" + endpoint_.host + "': resolved address is blocked.");
    }

    return accepted;
  }

  template<typename Stream>
  [[nodiscard]] static auto makeConnectCondition(const ClientConnection<Stream> &connection)
  {
    return [&connection](const boost::system::error_code &, const tcp::endpoint &) -> bool
    {
      const bool cancelled = connection.cancelState && connection.cancelState->isCancelled();
      const bool timedOut = connection.deadline.has_value() && std::chrono::steady_clock::now() >= *connection.deadline;
      return !cancelled && !timedOut;
    };
  }

  [[nodiscard]] auto executePlain(const http::ServerRequest &request, const Deadlines &deadlines) const -> http::ServerResponse
  {
    auto connection = std::make_unique<ClientConnection<tcp::socket>>();
    ExchangeCancelGuard cancelGuard(*this, *connection, request.cancellation);
    limitResponseBody(*connection);
    connection->deadline = deadlines.connect;
    const std::vector<tcp::endpoint> endpoints = resolveEndpoints(*connection);

    tcp::socket &socket = connection->stream.emplace(connection->ioContext);
    throwIfFailed(runClientOperation(
      *connection, [&socket, &endpoints, &connection](auto handler) -> void { asio::async_connect(socket, endpoints, makeConnectCondition(*connection), std::move(handler)); }));

    connection->deadline = deadlines.request;
    const beast_http::request<beast_http::string_body> outbound = buildRequest(request);
    return exchangeOverConnection(connection, outbound, request.streamResponse, options_.limits.maxSseBufferedBytes, [&cancelGuard]() -> void { cancelGuard.release(); });
  }

#if MCP_SDK_ENABLE_TLS
  [[nodiscard]] auto executeTls(const http::ServerRequest &request, const Deadlines &deadlines) const -> http::ServerResponse
  {
    auto connection = std::make_unique<ClientConnection<ssl::stream<tcp::socket>>>();
    ExchangeCancelGuard cancelGuard(*this, *connection, request.cancellation);
    limitResponseBody(*connection);
    connection->deadline = deadlines.connect;
    const std::vector<tcp::endpoint> endpoints = resolveEndpoints(*connection);

    connection->tlsContext = std::make_unique<ssl::context>(ssl::context::tls_client);
    configureClientTlsContext(*connection->tlsContext, options_.tls);

    ssl::stream<tcp::socket> &stream = connection->stream.emplace(connection->ioContext, *connection->tlsContext);

    const std::string sniHost = options_.tls.serverNameIndication.has_value() && !options_.tls.serverNameIndication->empty() ? *options_.tls.serverNameIndication : endpoint_.host;
    if (!sniHost.empty())
    {
      if (!SSL_set_tlsext_host_name(stream.native_handle(), sniHost.c_str()))
      {
        throw std::runtime_error("Failed to configure TLS SNI host: " + sslErrorMessage());
      }

      if (options_.tls.verifyPeer)
      {
        // Use rfc2818_verification for Boost < 1.73, host_name_verification for newer versions
#  if BOOST_VERSION >= 107300
        stream.set_verify_callback(ssl::host_name_verification(sniHost));
#  else
        stream.set_verify_callback(ssl::rfc2818_verification(sniHost));
#  endif
      }
    }

    throwIfFailed(runClientOperation(*connection,
                                     [&stream, &endpoints, &connection](auto handler) -> void
                                     { asio::async_connect(stream.next_layer(), endpoints, makeConnectCondition(*connection), std::move(handler)); }));
    throwIfFailed(runClientOperation(*connection, [&stream](auto handler) -> void { stream.async_handshake(ssl::stream_base::client, std::move(handler)); }));

    connection->deadline = deadlines.request;
    const beast_http::request<beast_http::string_body> outbound = buildRequest(request);
    return exchangeOverConnection(connection, outbound, request.streamResponse, options_.limits.maxSseBufferedBytes, [&cancelGuard]() -> void { cancelGuard.release(); });
  }
#endif

  HttpClientOptions options_;
  ParsedEndpointUrl endpoint_;
  mutable std::mutex activeExchangesMutex_;
  mutable std::vector<std::shared_ptr<InFlightCancelState>> activeExchanges_;
};
HttpServerRuntime::HttpServerRuntime(HttpServerOptions options)
  : impl_(std::make_unique<Impl>(std::move(options)))
{
}

HttpServerRuntime::~HttpServerRuntime()
{
  impl_->stop();
}

HttpServerRuntime::HttpServerRuntime(HttpServerRuntime &&other) noexcept = default;

auto HttpServerRuntime::operator=(HttpServerRuntime &&other) noexcept -> HttpServerRuntime & = default;

auto HttpServerRuntime::setRequestHandler(HttpRequestHandler handler) -> void
{
  impl_->setRequestHandler(std::move(handler));
}

auto HttpServerRuntime::setDeferrableRequestHandler(HttpDeferrableRequestHandler handler) -> void
{
  impl_->setDeferrableRequestHandler(std::move(handler));
}

auto HttpServerRuntime::start() -> void
{
  impl_->start();
}

auto HttpServerRuntime::stop() noexcept -> void
{
  impl_->stop();
}

auto HttpServerRuntime::isRunning() const noexcept -> bool
{
  return impl_->isRunning();
}

auto HttpServerRuntime::localPort() const noexcept -> std::uint16_t
{
  return impl_->localPort();
}

HttpClientRuntime::HttpClientRuntime(HttpClientOptions options)
  : impl_(std::make_unique<Impl>(std::move(options)))
{
}

HttpClientRuntime::~HttpClientRuntime() = default;

HttpClientRuntime::HttpClientRuntime(HttpClientRuntime &&other) noexcept = default;

auto HttpClientRuntime::operator=(HttpClientRuntime &&other) noexcept -> HttpClientRuntime & = default;

auto HttpClientRuntime::execute(const http::ServerRequest &request) const -> http::ServerResponse
{
  return impl_->execute(request);
}

auto HttpClientRuntime::cancelInFlight() const noexcept -> void
{
  if (impl_)
  {
    impl_->cancelInFlight();
  }
}
}  // namespace mcp::transport::http

// NOLINTEND(misc-include-cleaner, llvm-prefer-static-over-anonymous-namespace, readability-identifier-naming,
// cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, bugprone-unused-return-value, cert-err33-c, hicpp-signed-bitwise,
// google-runtime-int, modernize-use-trailing-return-type, readability-implicit-bool-conversion, performance-no-automatic-move,
// bugprone-empty-catch, cppcoreguidelines-pro-bounds-array-to-pointer-decay, hicpp-no-array-decay, modernize-return-braced-init-list)
