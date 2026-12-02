#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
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
#include <boost/asio/strand.hpp>
#include <boost/beast/core.hpp>  // NOLINT(misc-include-cleaner)
#include <boost/beast/http.hpp>  // NOLINT(misc-include-cleaner)

#include "mcp/detail/url.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/http_client_runtime.hpp"
#include "mcp/transport/http/http_server_runtime.hpp"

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

auto toBeastResponse(const beast_http::request<beast_http::string_body> &request, const http::ServerResponse &response) -> beast_http::response<beast_http::string_body>
{
  beast_http::response<beast_http::string_body> outbound {static_cast<beast_http::status>(response.statusCode), request.version()};
  outbound.keep_alive(false);

  for (const http::Header &header : response.headers)
  {
    outbound.set(header.name, header.value);
  }

  outbound.body() = response.body;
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

template<typename Stream>
auto writeAndRead(Stream &stream, const beast_http::request<beast_http::string_body> &request) -> beast_http::response<beast_http::string_body>
{
  beast_http::write(stream, request);

  beast::flat_buffer buffer;
  beast_http::response<beast_http::string_body> response;
  beast_http::read(stream, buffer, response);
  return response;
}

#if MCP_SDK_ENABLE_TLS
auto shouldIgnoreTlsShutdownError(const beast::error_code &error) -> bool
{
  return error == asio::error::eof || error == asio::ssl::error::stream_truncated;
}
#endif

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

class PlainSession
  : public Session
  , public std::enable_shared_from_this<PlainSession>
{
public:
  PlainSession(tcp::socket socket, HttpServerOptions options, SessionRegistry &registry, std::function<void()> onDone, HttpRequestHandler requestHandler)
    : stream_(std::move(socket))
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
    applyConnectionTimeout(stream_, options_.connectionIoTimeout);
    beast_http::async_read(stream_, buffer_, request_, asio::bind_executor(strand_, beast::bind_front_handler(&PlainSession::onRead, shared_from_this())));
  }

  auto onRead(beast::error_code ec, std::size_t) -> void
  {
    if (ec)
    {
      finish();
      return;
    }

    const http::ServerResponse serverResponse = dispatchRequest(request_);
    response_ = toBeastResponse(request_, serverResponse);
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
    }
    beast::error_code shutdownEc;
    stream_.socket().shutdown(tcp::socket::shutdown_both, shutdownEc);
    finish();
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
  auto dispatchRequest(const beast_http::request<beast_http::string_body> &request) -> http::ServerResponse
  {
    const std::optional<http::ServerRequestMethod> method = toServerRequestMethod(request.method());
    if (!method.has_value())
    {
      http::ServerResponse methodNotAllowed;
      methodNotAllowed.statusCode = static_cast<std::uint16_t>(beast_http::status::method_not_allowed);
      return methodNotAllowed;
    }

    http::ServerRequest translated;
    translated.method = *method;
    translated.path = std::string(request.target());
    translated.headers = toHeaderList(request.base());
    translated.body = request.body();

    if (!requestHandler_)
    {
      http::ServerResponse unavailable;
      unavailable.statusCode = static_cast<std::uint16_t>(beast_http::status::service_unavailable);
      unavailable.body = "No HTTP request handler configured.";
      http::setHeader(unavailable.headers, http::kHeaderContentType, "text/plain");
      return unavailable;
    }

    try
    {
      return requestHandler_(translated);
    }
    catch (const std::exception &error)
    {
      reportCurrentException(options_.errorReporter, "HttpServerRuntime");
      http::ServerResponse errorResponse;
      errorResponse.statusCode = static_cast<std::uint16_t>(beast_http::status::internal_server_error);
      errorResponse.body = std::string("Internal server error: ") + error.what();
      http::setHeader(errorResponse.headers, http::kHeaderContentType, "text/plain");
      return errorResponse;
    }
    catch (...)
    {
      reportCurrentException(options_.errorReporter, "HttpServerRuntime");
      http::ServerResponse errorResponse;
      errorResponse.statusCode = static_cast<std::uint16_t>(beast_http::status::internal_server_error);
      errorResponse.body = "Internal server error";
      http::setHeader(errorResponse.headers, http::kHeaderContentType, "text/plain");
      return errorResponse;
    }
  }

  beast::tcp_stream stream_;
  asio::strand<asio::any_io_executor> strand_;
  beast::flat_buffer buffer_;
  beast_http::request<beast_http::string_body> request_;
  beast_http::response<beast_http::string_body> response_;
  HttpServerOptions options_;
  SessionRegistry &registry_;
  std::optional<SessionRegistry::Position> position_;
  std::function<void()> onDone_;
  HttpRequestHandler requestHandler_;
};

#if MCP_SDK_ENABLE_TLS
class TlsSession
  : public Session
  , public std::enable_shared_from_this<TlsSession>
{
public:
  TlsSession(tcp::socket socket,
             std::shared_ptr<ssl::context> tlsContext,
             HttpServerOptions options,
             SessionRegistry &registry,
             std::function<void()> onDone,
             HttpRequestHandler requestHandler)
    : stream_(std::move(socket), *tlsContext)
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
    applyConnectionTimeout(stream_, options_.connectionIoTimeout);
    beast_http::async_read(stream_, buffer_, request_, asio::bind_executor(strand_, beast::bind_front_handler(&TlsSession::onRead, shared_from_this())));
  }

  auto onRead(beast::error_code ec, std::size_t) -> void
  {
    if (ec)
    {
      finish();
      return;
    }

    const http::ServerResponse serverResponse = dispatchRequest(request_);
    response_ = toBeastResponse(request_, serverResponse);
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
  auto dispatchRequest(const beast_http::request<beast_http::string_body> &request) -> http::ServerResponse
  {
    const std::optional<http::ServerRequestMethod> method = toServerRequestMethod(request.method());
    if (!method.has_value())
    {
      http::ServerResponse methodNotAllowed;
      methodNotAllowed.statusCode = static_cast<std::uint16_t>(beast_http::status::method_not_allowed);
      return methodNotAllowed;
    }

    http::ServerRequest translated;
    translated.method = *method;
    translated.path = std::string(request.target());
    translated.headers = toHeaderList(request.base());
    translated.body = request.body();

    if (!requestHandler_)
    {
      http::ServerResponse unavailable;
      unavailable.statusCode = static_cast<std::uint16_t>(beast_http::status::service_unavailable);
      unavailable.body = "No HTTP request handler configured.";
      http::setHeader(unavailable.headers, http::kHeaderContentType, "text/plain");
      return unavailable;
    }

    try
    {
      return requestHandler_(translated);
    }
    catch (const std::exception &error)
    {
      reportCurrentException(options_.errorReporter, "HttpServerRuntime");
      http::ServerResponse errorResponse;
      errorResponse.statusCode = static_cast<std::uint16_t>(beast_http::status::internal_server_error);
      errorResponse.body = std::string("Internal server error: ") + error.what();
      http::setHeader(errorResponse.headers, http::kHeaderContentType, "text/plain");
      return errorResponse;
    }
    catch (...)
    {
      reportCurrentException(options_.errorReporter, "HttpServerRuntime");
      http::ServerResponse errorResponse;
      errorResponse.statusCode = static_cast<std::uint16_t>(beast_http::status::internal_server_error);
      errorResponse.body = "Internal server error";
      http::setHeader(errorResponse.headers, http::kHeaderContentType, "text/plain");
      return errorResponse;
    }
  }

  ssl::stream<beast::tcp_stream> stream_;
  asio::strand<asio::any_io_executor> strand_;
  std::shared_ptr<ssl::context> tlsContext_;
  beast::flat_buffer buffer_;
  beast_http::request<beast_http::string_body> request_;
  beast_http::response<beast_http::string_body> response_;
  HttpServerOptions options_;
  SessionRegistry &registry_;
  std::optional<SessionRegistry::Position> position_;
  std::function<void()> onDone_;
  HttpRequestHandler requestHandler_;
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
    const std::scoped_lock lock(mutex_);
    requestHandler_ = std::move(handler);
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
                            HttpRequestHandler handler;
                            {
                              const std::scoped_lock lock(mutex_);
                              handler = requestHandler_;
                            }

                            if (options_.tls.has_value())
                            {
#if MCP_SDK_ENABLE_TLS
                              auto session = std::make_shared<TlsSession>(
                                std::move(socket), tlsContext_, options_, sessions_, [this]() noexcept -> void { activeConnectionCount_.fetch_sub(1); }, handler);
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
                              auto session =
                                std::make_shared<PlainSession>(std::move(socket), options_, sessions_, [this]() noexcept -> void { activeConnectionCount_.fetch_sub(1); }, handler);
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
  HttpRequestHandler requestHandler_;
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

  [[nodiscard]] auto execute(const http::ServerRequest &request) const -> http::ServerResponse
  {
    if (endpoint_.useTls)
    {
#if MCP_SDK_ENABLE_TLS
      return executeTls(request);
#else
      throw std::runtime_error("TLS support is disabled (MCP_SDK_ENABLE_TLS=OFF).");
#endif
    }

    return executePlain(request);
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

    if (options_.bearerToken.has_value() && !options_.bearerToken->empty() && !outbound.base().count(beast_http::field::authorization))
    {
      outbound.set(beast_http::field::authorization, "Bearer " + *options_.bearerToken);
    }

    outbound.prepare_payload();
    return outbound;
  }

  [[nodiscard]] auto executePlain(const http::ServerRequest &request) const -> http::ServerResponse
  {
    asio::io_context ioContext {1};
    tcp::resolver resolver {ioContext};
    const auto endpoints = resolver.resolve(endpoint_.host, endpoint_.port);

    tcp::socket socket {ioContext};
    asio::connect(socket, endpoints);

    const beast_http::response<beast_http::string_body> response = writeAndRead(socket, buildRequest(request));

    beast::error_code error;
    socket.shutdown(tcp::socket::shutdown_both, error);
    return toServerResponse(response);
  }

#if MCP_SDK_ENABLE_TLS
  [[nodiscard]] auto executeTls(const http::ServerRequest &request) const -> http::ServerResponse
  {
    asio::io_context ioContext {1};
    tcp::resolver resolver {ioContext};
    const auto endpoints = resolver.resolve(endpoint_.host, endpoint_.port);

    ssl::context context(ssl::context::tls_client);
    configureClientTlsContext(context, options_.tls);

    ssl::stream<tcp::socket> stream(ioContext, context);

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

    asio::connect(stream.next_layer(), endpoints);
    stream.handshake(ssl::stream_base::client);

    const beast_http::response<beast_http::string_body> response = writeAndRead(stream, buildRequest(request));

    beast::error_code error;
    stream.shutdown(error);
    if (error && !shouldIgnoreTlsShutdownError(error))
    {
      throw beast::system_error(error);
    }

    return toServerResponse(response);
  }
#endif

  HttpClientOptions options_;
  ParsedEndpointUrl endpoint_;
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

}  // namespace mcp::transport::http

// NOLINTEND(misc-include-cleaner, llvm-prefer-static-over-anonymous-namespace, readability-identifier-naming,
// cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, bugprone-unused-return-value, cert-err33-c, hicpp-signed-bitwise,
// google-runtime-int, modernize-use-trailing-return-type, readability-implicit-bool-conversion, performance-no-automatic-move,
// bugprone-empty-catch, cppcoreguidelines-pro-bounds-array-to-pointer-decay, hicpp-no-array-decay, modernize-return-braced-init-list)
