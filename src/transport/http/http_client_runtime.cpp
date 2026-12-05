#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "mcp/transport/http/http_client_runtime.hpp"

#include <boost/asio/connect.hpp>  // NOLINT(misc-include-cleaner)
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>  // NOLINT(misc-include-cleaner)
#include <boost/beast/http.hpp>  // NOLINT(misc-include-cleaner)

#include "mcp/detail/url.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/http_client_address_blocked_error.hpp"
#include "mcp/transport/http/sse_stream_channel.hpp"
#include "mcp/transport/http/sse_stream_source.hpp"
#include "transport/http/runtime_internal.hpp"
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
using detail::toHeaderList;

namespace
{

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace beast_http = boost::beast::http;
#if MCP_SDK_ENABLE_TLS
namespace ssl = asio::ssl;
#endif
using tcp = asio::ip::tcp;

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

}  // namespace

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
