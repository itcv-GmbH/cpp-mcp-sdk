#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/transport/http/http_client_runtime.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/connect.hpp>  // NOLINT(misc-include-cleaner)
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core.hpp>  // NOLINT(misc-include-cleaner)
#include <boost/beast/http.hpp>  // NOLINT(misc-include-cleaner)

#include "mcp/detail/async_scope.hpp"
#include "mcp/detail/completion.hpp"
#include "mcp/detail/url.hpp"
#include "mcp/runtime/runtime.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/http_client_address_blocked_error.hpp"
#include "mcp/transport/http/sse_stream_channel.hpp"
#include "mcp/transport/http/sse_stream_source.hpp"
#include "runtime/runtime_io_access.hpp"
#include "transport/http/http_client_runtime_access.hpp"
#include "transport/http/runtime_internal.hpp"
#include "transport/http/waiting_caller.hpp"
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
using ResponseCompletion = ::mcp::detail::Completion<http::ServerResponse>;
using Strand = asio::strand<asio::any_io_executor>;
/// Where the application's resolver and address policy run for one exchange.
using UserCodeRunner = std::function<void(std::function<void()>)>;

/// What the exchanges of one HttpClientRuntime share. Not changed after construction. Holds no
/// runtime (`options.runtime` is unset): an exchange that a shutdown leaves in its runtime's
/// stopped I/O context then ends with that context once the runtime is destroyed, instead of
/// keeping the runtime, and so itself, alive.
struct ClientConfig
{
  HttpClientOptions options;
  ParsedEndpointUrl endpoint;
};

/// The exchanges in flight, for HttpClientRuntime::cancelInFlight().
///
/// An entry is called under the lock of the registry, so once remove() has returned, the
/// entry it removed is not running and will not run: the exchange may end, and the context it
/// ran on with it. An entry therefore does not own its exchange, does not come back to the
/// registry and runs no code of the application.
class ExchangeRegistry
{
public:
  using Cancel = std::function<void()>;

  auto add(Cancel cancel) -> std::uint64_t
  {
    const std::scoped_lock lock(mutex_);
    const std::uint64_t key = ++nextKey_;
    entries_.emplace_back(key, std::move(cancel));
    return key;
  }

  auto remove(std::uint64_t key) noexcept -> void
  {
    Cancel removed;
    try
    {
      const std::scoped_lock lock(mutex_);
      for (auto it = entries_.begin(); it != entries_.end(); ++it)
      {
        if (it->first == key)
        {
          removed = std::move(it->second);
          entries_.erase(it);
          break;
        }
      }
    }
    catch (...)
    {
      // The entry stays; it does not own its exchange.
    }
    // `removed` is destroyed here, outside the lock.
  }

  auto cancelAll() noexcept -> void
  {
    try
    {
      const std::scoped_lock lock(mutex_);
      for (const auto &entry : entries_)
      {
        entry.second();
      }
    }
    catch (...)
    {
      // The lock was not taken; an entry does not throw.
    }
  }

  /// Entered for every call of the application's resolver and address policy that an
  /// exchange makes. The call looks inside it whether its exchange was cancelled, so whoever
  /// has cancelled the exchanges and joined this knows that none of that code runs for them
  /// (HttpClientRuntimeAccess::waitForUserCode()).
  ::mcp::detail::AsyncScope userCode;

private:
  std::mutex mutex_;
  std::uint64_t nextKey_ = 0;
  std::vector<std::pair<std::uint64_t, Cancel>> entries_;
};

/// One client connection: the strand every operation on it runs on, the TLS context (TLS
/// only), the resolver, the stream, the response parser state and the deadline timer.
/// Declaration order destroys the stream before the TLS context it refers to.
template<typename Stream>
struct ClientConnection
{
  explicit ClientConnection(const asio::any_io_executor &ioExecutor)
    : strand(asio::make_strand(ioExecutor))
    , deadlineTimer(strand)
  {
  }

  Strand strand;
#if MCP_SDK_ENABLE_TLS
  std::unique_ptr<ssl::context> tlsContext;
#endif
  std::optional<tcp::resolver> resolver;
  std::optional<Stream> stream;
  beast::flat_buffer buffer;
  beast_http::response_parser<beast_http::string_body> parser;
  asio::steady_timer deadlineTimer;
};

/// On the connection's strand: ends whatever operation is pending on it.
template<typename Stream>
auto abortConnection(ClientConnection<Stream> &connection) noexcept -> void
{
  try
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
  catch (...)
  {
    // Nothing left to abort.
  }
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

/// Live tail of a streamed response (ServerRequest::streamResponse): owns the connection and
/// reads the rest of the body, on the connection's strand, into an SseStreamChannel. The
/// pending read keeps it alive; close() ends that read from any thread.
///
/// Flow control: once the consumer leaves @p maxBufferedBytes unread, no further read is
/// started until it reads again, so a slow consumer makes TCP push back on the server instead
/// of growing this buffer.
template<typename Stream>
class LiveBody final : public std::enable_shared_from_this<LiveBody<Stream>>
{
public:
  LiveBody(std::unique_ptr<ClientConnection<Stream>> connection, std::size_t maxBufferedBytes)
    : connection_(std::move(connection))
    , maxBufferedBytes_(maxBufferedBytes)
  {
  }

  /// On the strand: starts reading, or ends the stream at once when the body already completed.
  auto start() -> void
  {
    if (connection_->parser.is_done())
    {
      channel_.finish();
      return;
    }

    readMore();
  }

  auto read(std::chrono::milliseconds maxWait) -> std::optional<std::string>
  {
    std::optional<std::string> bytes = channel_.read(maxWait);
    if (pauseSignalled_.exchange(false))
    {
      asio::post(connection_->strand, [self = this->shared_from_this()]() -> void { self->resumeOnStrand(); });
    }
    return bytes;
  }

  auto setAvailabilityCallback(std::function<void()> callback) -> void { channel_.setAvailabilityCallback(std::move(callback)); }

  auto close() -> void
  {
    channel_.close();
    asio::post(connection_->strand, [self = this->shared_from_this()]() -> void { self->abortOnStrand(); });
  }

  [[nodiscard]] auto isClosed() const -> bool { return channel_.isClosed(); }

private:
  auto readMore() -> void
  {
    beast_http::async_read_some(*connection_->stream,
                                connection_->buffer,
                                connection_->parser,
                                [self = this->shared_from_this()](const beast::error_code &error, std::size_t) -> void { self->onRead(error); });
  }

  auto onRead(const beast::error_code &error) noexcept -> void
  {
    try
    {
      std::string &body = connection_->parser.get().body();
      const bool accepted = body.empty() || channel_.write(body);
      body.clear();
      if (error || !accepted || aborted_ || connection_->parser.is_done())
      {
        channel_.finish();
        return;
      }

      if (isFull())
      {
        paused_ = true;
        pauseSignalled_.store(true);
        // The consumer may have emptied the buffer between the check and the signal. Then
        // either it took the signal, and its resume is on its way, or nobody will: take it back.
        if (isFull() || !pauseSignalled_.exchange(false))
        {
          return;
        }
        paused_ = false;
      }

      readMore();
    }
    catch (...)
    {
      endAfterFailure();
    }
  }

  [[nodiscard]] auto isFull() const -> bool
  {
    const std::size_t buffered = channel_.bufferedBytes();
    return buffered > 0 && buffered >= maxBufferedBytes_;
  }

  auto resumeOnStrand() noexcept -> void
  {
    if (!paused_ || aborted_)
    {
      return;
    }
    paused_ = false;
    try
    {
      readMore();
    }
    catch (...)
    {
      endAfterFailure();
    }
  }

  auto abortOnStrand() noexcept -> void
  {
    aborted_ = true;
    paused_ = false;
    abortConnection(*connection_);
  }

  auto endAfterFailure() noexcept -> void
  {
    try
    {
      channel_.finish();
    }
    catch (...)
    {
      // Nothing left to notify.
    }
  }

  std::unique_ptr<ClientConnection<Stream>> connection_;
  std::size_t maxBufferedBytes_;
  http::SseStreamChannel channel_;
  /// Strand state: no read is pending because the consumer has to read first.
  bool paused_ = false;
  /// Strand state: close() ran.
  bool aborted_ = false;
  /// Set with paused_, taken by the consumer's next read(), which then resumes the reads.
  std::atomic<bool> pauseSignalled_ {false};
};

/// What the consumer of a live response holds. Letting go of it ends the stream.
template<typename Stream>
class LiveSource final : public http::SseStreamSource
{
public:
  explicit LiveSource(std::shared_ptr<LiveBody<Stream>> body)
    : body_(std::move(body))
  {
  }

  ~LiveSource() override
  {
    try
    {
      body_->close();
    }
    catch (...)
    {
      // Destructors must not throw; the connection closes with the body.
    }
  }

  LiveSource(const LiveSource &) = delete;
  LiveSource(LiveSource &&) = delete;
  auto operator=(const LiveSource &) -> LiveSource & = delete;
  auto operator=(LiveSource &&) -> LiveSource & = delete;

  auto read(std::chrono::milliseconds maxWait) -> std::optional<std::string> override { return body_->read(maxWait); }

  auto setAvailabilityCallback(std::function<void()> callback) -> void override { body_->setAvailabilityCallback(std::move(callback)); }

  auto close() -> void override { body_->close(); }

  [[nodiscard]] auto isClosed() const -> bool override { return body_->isClosed(); }

private:
  std::shared_ptr<LiveBody<Stream>> body_;
};

/// @p started plus @p timeout; no deadline when @p timeout is not positive
/// or the deadline does not fit the clock (a huge timeout must not wrap
/// into one that already passed).
[[nodiscard]] auto deadlineAfter(std::chrono::steady_clock::time_point started, std::chrono::milliseconds timeout) -> ClientDeadline
{
  if (timeout.count() <= 0 || timeout >= std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::time_point::max() - started))
  {
    return std::nullopt;
  }

  return started + timeout;
}

[[nodiscard]] auto buildOutboundRequest(const ClientConfig &config, const http::ServerRequest &request) -> beast_http::request<beast_http::string_body>
{
  std::string target = request.path.empty() ? config.endpoint.path : request.path;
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
    outbound.set(beast_http::field::host, hostHeaderValue(config.endpoint));
  }

  // With an access token provider the transport attaches the provider's token, or none.
  const HttpClientOptions &options = config.options;
  if (!options.accessTokenProvider && options.bearerToken.has_value() && !options.bearerToken->empty() && !outbound.base().count(beast_http::field::authorization))
  {
    outbound.set(beast_http::field::authorization, "Bearer " + *options.bearerToken);
  }

  outbound.prepare_payload();
  return outbound;
}

/// The application's resolver: the addresses of the endpoint's host.
[[nodiscard]] auto resolveWithUserResolver(const ClientConfig &config, std::uint16_t portNumber) -> std::vector<tcp::endpoint>
{
  const std::string &host = config.endpoint.host;
  const std::vector<std::string> resolved = config.options.dnsResolver(host);
  if (resolved.empty())
  {
    throw std::runtime_error("DNS resolution returned no addresses for host '" + host + "'.");
  }

  std::vector<tcp::endpoint> candidates;
  candidates.reserve(resolved.size());
  for (const std::string &addressText : resolved)
  {
    boost::system::error_code parseError;
    const asio::ip::address parsedAddress = asio::ip::make_address(addressText, parseError);
    if (parseError)
    {
      throw std::runtime_error("DNS resolver returned an invalid IP address for host '" + host + "'.");
    }
    candidates.emplace_back(parsedAddress, portNumber);
  }
  return candidates;
}

/// The application's address policy: the candidates it permits. Once @p cancelRequested is
/// set the policy is not asked again; what is returned then is not used.
[[nodiscard]] auto applyAddressFilter(const ClientConfig &config, const std::vector<tcp::endpoint> &candidates, const std::atomic<bool> &cancelRequested)
  -> std::vector<tcp::endpoint>
{
  std::vector<tcp::endpoint> accepted;
  accepted.reserve(candidates.size());
  std::string firstRejected;
  for (const tcp::endpoint &candidate : candidates)
  {
    if (cancelRequested.load())
    {
      return {};
    }

    const std::string addressText = candidate.address().to_string();
    if (config.options.addressFilter(addressText))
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
    throw HttpClientAddressBlockedError(firstRejected, "Connection refused by address policy for host '" + config.endpoint.host + "': resolved address is blocked.");
  }

  return accepted;
}

[[nodiscard]] auto describeFailure(const std::exception_ptr &failure) noexcept -> std::string
{
  try
  {
    std::rethrow_exception(failure);
  }
  catch (const std::exception &error)
  {
    return error.what();
  }
  catch (...)
  {
    return "unknown exception";
  }
}

#if MCP_SDK_ENABLE_TLS
template<typename Stream>
inline constexpr bool kIsTlsStream = std::is_same_v<Stream, ssl::stream<tcp::socket>>;
#else
template<typename Stream>
inline constexpr bool kIsTlsStream = false;
#endif

/// One HTTP exchange: resolve, connect, TLS handshake (https), write the request, read the
/// response. Every step runs on the strand of the exchange's connection; the pending step
/// keeps the exchange alive. The application's resolver and address policy run where
/// `runUserCode_` puts them. Ends by completing `completion_` exactly once.
///
/// With ServerRequest::streamResponse, an open `text/event-stream` response completes after
/// its header and the body bytes already received; the connection then moves into the
/// response's live source (LiveBody), which reads without a deadline. Every other response
/// is read whole. The connect deadline bounds the connection; the request deadline bounds
/// the write, the header and a body read whole.
template<typename Stream>
class Exchange final : public std::enable_shared_from_this<Exchange<Stream>>
{
public:
  /// @p ioExecutor runs the exchange; the strand of its connection is made over it.
  Exchange(std::shared_ptr<const ClientConfig> config,
           std::shared_ptr<ExchangeRegistry> registry,
           http::ServerRequest request,
           ResponseCompletion completion,
           const asio::any_io_executor &ioExecutor,
           UserCodeRunner runUserCode)
    : config_(std::move(config))
    , registry_(std::move(registry))
    , request_(std::move(request))
    , completion_(std::move(completion))
    , runUserCode_(std::move(runUserCode))
    , connection_(std::make_unique<ClientConnection<Stream>>(ioExecutor))
    , strand_(connection_->strand)
  {
  }

  ~Exchange() { releaseRegistration(); }

  Exchange(const Exchange &) = delete;
  Exchange(Exchange &&) = delete;
  auto operator=(const Exchange &) -> Exchange & = delete;
  auto operator=(Exchange &&) -> Exchange & = delete;

  /// Called once, from any thread.
  auto start() -> void
  {
    const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    requestDeadline_ = deadlineAfter(started, config_->options.requestTimeout);
    connectDeadline_ = requestDeadline_;
    if (const ClientDeadline connectBy = deadlineAfter(started, config_->options.connectTimeout); connectBy.has_value())
    {
      connectDeadline_ = connectDeadline_.has_value() ? std::min(*connectDeadline_, *connectBy) : *connectBy;
    }

    // What ends the exchange from another thread owns nothing of it (see ExchangeRegistry).
    // After releaseRegistration() neither the registry nor the request's cancellation calls
    // it any more, so nothing is posted to the strand of an exchange that has ended.
    const auto requestCancel = [requested = cancelRequested_, strand = strand_, weakSelf = this->weak_from_this()]() -> void
    {
      requested->store(true);
      try
      {
        asio::post(strand,
                   [weakSelf]() -> void
                   {
                     if (const std::shared_ptr<Exchange> self = weakSelf.lock())
                     {
                       self->onCancelRequested();
                     }
                   });
      }
      catch (...)
      {
        // The flag is set: the step that completes next ends the exchange.
      }
    };
    registryKey_ = registry_->add(requestCancel);
    registered_ = true;
    if (request_.cancellation)
    {
      // Runs the hook at once when the request was cancelled before: begin() then ends the exchange.
      request_.cancellation->setHook(requestCancel);
    }

    try
    {
      asio::post(strand_, [self = this->shared_from_this()]() -> void { self->guarded([&self]() -> void { self->begin(); }); });
    }
    catch (...)
    {
      // Nothing runs on the strand yet.
      fail(std::current_exception());
    }
  }

private:
  auto onCancelRequested() noexcept -> void
  {
    if (!finished_ && connection_ != nullptr)
    {
      abortConnection(*connection_);
    }
  }

  /// Runs one step; what it throws ends the exchange.
  template<typename Step>
  auto guarded(Step &&step) noexcept -> void
  {
    try
    {
      step();
    }
    catch (...)
    {
      fail(std::current_exception());
    }
  }

  /// Ends the exchange when the step that just completed failed, was cancelled or ran past
  /// the deadline; returns whether it did.
  [[nodiscard]] auto failed(const beast::error_code &error) noexcept -> bool
  {
    beast::error_code outcome = error;
    if (cancelRequested_->load())
    {
      outcome = asio::error::operation_aborted;
    }
    else if (timedOut_)
    {
      outcome = beast::error::timeout;
    }

    if (!outcome)
    {
      return false;
    }
    fail(std::make_exception_ptr(beast::system_error(outcome)));
    return true;
  }

  auto begin() -> void
  {
    if (failed({}))
    {
      return;
    }

    if (config_->options.maxResponseBodyBytes > 0U)
    {
      connection_->parser.body_limit(config_->options.maxResponseBodyBytes);
    }
    armDeadline(connectDeadline_);
    resolve();
  }

  auto resolve() -> void
  {
    const ParsedEndpointUrl &endpoint = config_->endpoint;
    const auto portNumber = static_cast<std::uint16_t>(std::stoul(endpoint.port));

    boost::system::error_code literalError;
    const asio::ip::address literalAddress = asio::ip::make_address(endpoint.host, literalError);
    if (!literalError)
    {
      candidates_.emplace_back(literalAddress, portNumber);
      afterResolved();
      return;
    }

    if (config_->options.dnsResolver)
    {
      runAddressPolicy(AddressSource::kUserResolver, portNumber);
      return;
    }

    tcp::resolver &resolver = connection_->resolver.emplace(strand_);
    resolver.async_resolve(endpoint.host,
                           endpoint.port,
                           [self = this->shared_from_this()](const beast::error_code &error, const tcp::resolver::results_type &results) -> void
                           { self->guarded([&self, &error, &results]() -> void { self->onResolved(error, results); }); });
  }

  auto onResolved(const beast::error_code &error, const tcp::resolver::results_type &results) -> void
  {
    connection_->resolver.reset();
    if (failed(error))
    {
      return;
    }

    for (const auto &entry : results)
    {
      candidates_.push_back(entry.endpoint());
    }
    if (candidates_.empty())
    {
      throw std::runtime_error("DNS resolution returned no addresses for host '" + config_->endpoint.host + "'.");
    }
    afterResolved();
  }

  auto afterResolved() -> void
  {
    if (config_->options.addressFilter)
    {
      runAddressPolicy(AddressSource::kCandidates, 0);
      return;
    }
    connect();
  }

  enum class AddressSource : std::uint8_t
  {
    kCandidates,
    kUserResolver,
  };

  /// The application's resolver and address policy are user code: they run on the blocking
  /// executor, on a copy of the candidates, and hand their result back to the strand. An
  /// exchange that has been cancelled calls neither of them any more.
  auto runAddressPolicy(AddressSource source, std::uint16_t portNumber) -> void
  {
    runUserCode_(
      [self = this->shared_from_this(), source, portNumber, candidates = std::move(candidates_)]() mutable -> void
      {
        std::exception_ptr failure;
        try
        {
          // The cancellation is looked at inside the frame (see ExchangeRegistry::userCode).
          const auto userCode = self->registry_->userCode.tryEnter();
          const std::atomic<bool> &cancelRequested = *self->cancelRequested_;
          if (source == AddressSource::kUserResolver && !cancelRequested.load())
          {
            candidates = resolveWithUserResolver(*self->config_, portNumber);
          }
          if (self->config_->options.addressFilter && !cancelRequested.load())
          {
            candidates = applyAddressFilter(*self->config_, candidates, cancelRequested);
          }
        }
        catch (...)
        {
          failure = std::current_exception();
        }

        try
        {
          asio::post(self->strand_,
                     [self, failure, accepted = std::move(candidates)]() mutable -> void
                     { self->guarded([&self, &failure, &accepted]() -> void { self->onAddressPolicyDone(std::move(accepted), failure); }); });
        }
        catch (...)
        {
          // The exchange ends with its last reference: the completion reports that it was dropped.
        }
      });
    candidates_.clear();
  }

  auto onAddressPolicyDone(std::vector<tcp::endpoint> accepted, const std::exception_ptr &failure) -> void
  {
    if (failed({}))
    {
      return;
    }
    if (failure != nullptr)
    {
      fail(failure);
      return;
    }
    candidates_ = std::move(accepted);
    connect();
  }

  auto connect() -> void
  {
    prepareStream();
    // The pending connect keeps the exchange alive while its condition runs.
    Exchange *const exchange = this;
    asio::async_connect(
      beast::get_lowest_layer(*connection_->stream),
      candidates_,
      [exchange](const boost::system::error_code &, const tcp::endpoint &) -> bool
      {
        const bool timedOut = exchange->connectDeadline_.has_value() && std::chrono::steady_clock::now() >= *exchange->connectDeadline_;
        return !exchange->cancelRequested_->load() && !timedOut;
      },
      [self = this->shared_from_this()](const beast::error_code &error, const tcp::endpoint &) -> void { self->guarded([&self, &error]() -> void { self->onConnected(error); }); });
  }

  auto prepareStream() -> void
  {
#if MCP_SDK_ENABLE_TLS
    if constexpr (kIsTlsStream<Stream>)
    {
      connection_->tlsContext = std::make_unique<ssl::context>(ssl::context::tls_client);
      configureClientTlsContext(*connection_->tlsContext, config_->options.tls);

      Stream &stream = connection_->stream.emplace(strand_, *connection_->tlsContext);
      const http::ClientTlsConfiguration &tls = config_->options.tls;
      const std::string sniHost = tls.serverNameIndication.has_value() && !tls.serverNameIndication->empty() ? *tls.serverNameIndication : config_->endpoint.host;
      if (!sniHost.empty())
      {
        if (!SSL_set_tlsext_host_name(stream.native_handle(), sniHost.c_str()))
        {
          throw std::runtime_error("Failed to configure TLS SNI host: " + sslErrorMessage());
        }

        if (tls.verifyPeer)
        {
          // Use rfc2818_verification for Boost < 1.73, host_name_verification for newer versions
#  if BOOST_VERSION >= 107300
          stream.set_verify_callback(ssl::host_name_verification(sniHost));
#  else
          stream.set_verify_callback(ssl::rfc2818_verification(sniHost));
#  endif
        }
      }
    }
    else
#endif
    {
      connection_->stream.emplace(strand_);
    }
  }

  auto onConnected(const beast::error_code &error) -> void
  {
    if (failed(error))
    {
      return;
    }

#if MCP_SDK_ENABLE_TLS
    if constexpr (kIsTlsStream<Stream>)
    {
      connection_->stream->async_handshake(ssl::stream_base::client,
                                           [self = this->shared_from_this()](const beast::error_code &handshakeError) -> void
                                           { self->guarded([&self, &handshakeError]() -> void { self->onSecured(handshakeError); }); });
      return;
    }
#endif
    onSecured({});
  }

  auto onSecured(const beast::error_code &error) -> void
  {
    if (failed(error))
    {
      return;
    }

    armDeadline(requestDeadline_);
    outbound_ = buildOutboundRequest(*config_, request_);
    beast_http::async_write(*connection_->stream,
                            outbound_,
                            [self = this->shared_from_this()](const beast::error_code &writeError, std::size_t) -> void
                            { self->guarded([&self, &writeError]() -> void { self->onWritten(writeError); }); });
  }

  auto onWritten(const beast::error_code &error) -> void
  {
    if (failed(error))
    {
      return;
    }

    if (!request_.streamResponse)
    {
      readWhole();
      return;
    }

    beast_http::async_read_header(*connection_->stream,
                                  connection_->buffer,
                                  connection_->parser,
                                  [self = this->shared_from_this()](const beast::error_code &readError, std::size_t) -> void
                                  { self->guarded([&self, &readError]() -> void { self->onHeader(readError); }); });
  }

  auto readWhole() -> void
  {
    beast_http::async_read(*connection_->stream,
                           connection_->buffer,
                           connection_->parser,
                           [self = this->shared_from_this()](const beast::error_code &readError, std::size_t) -> void
                           { self->guarded([&self, &readError]() -> void { self->onWholeResponse(readError); }); });
  }

  auto onWholeResponse(const beast::error_code &error) -> void
  {
    if (failed(error))
    {
      return;
    }

    response_ = toServerResponse(connection_->parser.get());
#if MCP_SDK_ENABLE_TLS
    if constexpr (kIsTlsStream<Stream>)
    {
      // The response is complete: a peer that never answers close_notify cannot hold the
      // exchange past its deadline.
      connection_->stream->async_shutdown([self = this->shared_from_this()](const beast::error_code &shutdownError) -> void
                                          { self->guarded([&self, &shutdownError]() -> void { self->onTlsShutdown(shutdownError); }); });
      return;
    }
#endif
    beast::error_code ignored;
    beast::get_lowest_layer(*connection_->stream).shutdown(tcp::socket::shutdown_both, ignored);
    succeed();
  }

#if MCP_SDK_ENABLE_TLS
  auto onTlsShutdown(const beast::error_code &error) -> void
  {
    if (cancelRequested_->load())
    {
      fail(std::make_exception_ptr(beast::system_error(asio::error::operation_aborted)));
      return;
    }
    if (error && !timedOut_ && error != beast::error::timeout && !shouldIgnoreTlsShutdownError(error))
    {
      fail(std::make_exception_ptr(beast::system_error(error)));
      return;
    }
    succeed();
  }
#endif

  auto onHeader(const beast::error_code &error) -> void
  {
    if (failed(error))
    {
      return;
    }

    beast_http::response_parser<beast_http::string_body> &parser = connection_->parser;
    if (!isOpenEventStream(parser))
    {
      readWhole();
      return;
    }

    // The body lasts as long as the stream stays open.
    parser.body_limit(std::numeric_limits<std::uint64_t>::max());
    response_.statusCode = static_cast<std::uint16_t>(parser.get().result_int());
    response_.headers = toHeaderList(parser.get().base());
    response_.body = takeBufferedBody(*connection_);

    // From here on only the response's live source ends the stream. A cancellation that was
    // requested before still ends the exchange.
    releaseRegistration();
    if (failed({}))
    {
      return;
    }

    ++deadlineGeneration_;
    connection_->deadlineTimer.cancel();
    auto body = std::make_shared<LiveBody<Stream>>(std::move(connection_), config_->options.limits.maxSseBufferedBytes);
    http::SseStreamResponse sse;
    sse.live = std::make_shared<LiveSource<Stream>>(body);
    response_.sse = std::move(sse);
    body->start();
    succeed();
  }

  /// (Re)starts the deadline of the steps that follow; unset: they wait as long as the peer takes.
  auto armDeadline(const ClientDeadline &deadline) -> void
  {
    const std::uint64_t generation = ++deadlineGeneration_;
    connection_->deadlineTimer.cancel();
    if (!deadline.has_value())
    {
      return;
    }

    connection_->deadlineTimer.expires_at(*deadline);
    connection_->deadlineTimer.async_wait(
      [self = this->shared_from_this(), generation](const beast::error_code &error) -> void
      {
        // A wait that was replaced or cancelled can still be delivered as expired.
        if (error || self->finished_ || generation != self->deadlineGeneration_ || self->connection_ == nullptr)
        {
          return;
        }
        self->timedOut_ = true;
        abortConnection(*self->connection_);
      });
  }

  auto succeed() noexcept -> void
  {
    if (finished_)
    {
      return;
    }
    finish();
    completion_.complete(std::move(response_));
  }

  auto fail(const std::exception_ptr &failure) noexcept -> void
  {
    if (finished_)
    {
      return;
    }
    finish();
    if (connection_ != nullptr)
    {
      abortConnection(*connection_);
    }
    completion_.fail(ResponseCompletion::Error::failed(describeFailure(failure), failure));
  }

  auto finish() noexcept -> void
  {
    finished_ = true;
    ++deadlineGeneration_;
    try
    {
      if (connection_ != nullptr)
      {
        connection_->deadlineTimer.cancel();
      }
    }
    catch (...)
    {
      // The wait handler checks finished_.
    }
    releaseRegistration();
  }

  auto releaseRegistration() noexcept -> void
  {
    if (!registered_)
    {
      return;
    }
    registered_ = false;

    if (request_.cancellation)
    {
      request_.cancellation->clearHook();
    }
    registry_->remove(registryKey_);
  }

  std::shared_ptr<const ClientConfig> config_;
  std::shared_ptr<ExchangeRegistry> registry_;
  http::ServerRequest request_;
  ResponseCompletion completion_;
  UserCodeRunner runUserCode_;
  /// Null once the connection moved into the response's live source.
  std::unique_ptr<ClientConnection<Stream>> connection_;
  Strand strand_;
  ClientDeadline connectDeadline_;
  ClientDeadline requestDeadline_;
  std::vector<tcp::endpoint> candidates_;
  beast_http::request<beast_http::string_body> outbound_;
  http::ServerResponse response_;
  std::uint64_t registryKey_ = 0;
  bool registered_ = false;
  /// Set from any thread; every step that completes afterwards ends the exchange as aborted.
  /// Shared with what sets it, which does not own the exchange.
  std::shared_ptr<std::atomic<bool>> cancelRequested_ = std::make_shared<std::atomic<bool>>(false);
  // Strand state.
  std::uint64_t deadlineGeneration_ = 0;
  bool timedOut_ = false;
  bool finished_ = false;
};

}  // namespace

struct HttpClientRuntime::Impl
{
  explicit Impl(HttpClientOptions options)
    : runtime_(std::move(options.runtime))
  {
    auto config = std::make_shared<ClientConfig>();
    config->endpoint = parseEndpointUrl(options.endpointUrl);
    config->options = std::move(options);
    if (config->options.endpointUrl.empty())
    {
      throw std::invalid_argument("HttpClientOptions.endpointUrl must not be empty.");
    }

#if !MCP_SDK_ENABLE_TLS
    if (config->endpoint.useTls)
    {
      throw std::invalid_argument("HTTPS endpoints require MCP_SDK_ENABLE_TLS=ON.");
    }
#endif
    config_ = std::move(config);
  }

  /// The runtime of the exchanges that need one: the application's, else the shared one. A
  /// runtime shut down (the shared one too, once the process exits) runs no exchange.
  [[nodiscard]] auto runtimeOfExchanges() const -> std::shared_ptr<runtime::Runtime>
  {
    std::shared_ptr<runtime::Runtime> chosen = runtime_ != nullptr ? runtime_ : runtime::Runtime::shared();
    if (chosen->isShutdown())
    {
      throw std::runtime_error("The runtime of the HTTP exchanges is shut down.");
    }
    return chosen;
  }

  /// @p ioExecutor runs the exchange; @p runUserCode says where the application's resolver and
  /// address policy of this exchange run.
  auto startExchange(http::ServerRequest request, ResponseCompletion completion, const asio::any_io_executor &ioExecutor, UserCodeRunner runUserCode) const -> void
  {
    try
    {
      if (config_->endpoint.useTls)
      {
#if MCP_SDK_ENABLE_TLS
        std::make_shared<Exchange<ssl::stream<tcp::socket>>>(config_, registry_, std::move(request), std::move(completion), ioExecutor, std::move(runUserCode))->start();
        return;
#else
        throw std::runtime_error("TLS support is disabled (MCP_SDK_ENABLE_TLS=OFF).");
#endif
      }

      std::make_shared<Exchange<tcp::socket>>(config_, registry_, std::move(request), std::move(completion), ioExecutor, std::move(runUserCode))->start();
    }
    catch (...)
    {
      // The exchange was not created. One that was reports through its own completion.
      if (completion)  // NOLINT(bugprone-use-after-move): not moved from when the allocation failed
      {
        const std::exception_ptr failure = std::current_exception();
        completion.fail(ResponseCompletion::Error::failed(describeFailure(failure), failure));
      }
    }
  }

  auto asyncExecute(http::ServerRequest request, ResponseCompletion completion) const -> void
  {
    std::shared_ptr<runtime::Runtime> exchangeRuntime;
    try
    {
      exchangeRuntime = runtimeOfExchanges();
    }
    catch (...)
    {
      const std::exception_ptr failure = std::current_exception();
      completion.fail(ResponseCompletion::Error::failed(describeFailure(failure), failure));
      return;
    }

    startExchange(std::move(request),
                  std::move(completion),
                  exchangeRuntime->ioExecutor(),
                  [executor = exchangeRuntime->blockingExecutor()](std::function<void()> work) -> void { asio::post(executor, std::move(work)); });
  }

  [[nodiscard]] auto execute(const http::ServerRequest &request) const -> http::ServerResponse
  {
    ResponseCompletion::Result result = request.streamResponse ? executeOnRuntime(request) : executeOnCallingThread(request);
    if (auto *response = std::get_if<http::ServerResponse>(&result); response != nullptr)
    {
      return std::move(*response);
    }

    const ResponseCompletion::Error &error = std::get<ResponseCompletion::Error>(result);
    if (error.exception != nullptr)
    {
      std::rethrow_exception(error.exception);
    }
    throw std::runtime_error(error.message);
  }

  /// A response that is read whole: the calling thread runs the exchange alone, on a context
  /// of its own, as execute() always did. No thread of a runtime takes part, so the call ends
  /// by itself whatever happens to a runtime meanwhile, and it can be made from a thread of a
  /// runtime, from the thread that drives a manual one, and while the process exits.
  [[nodiscard]] auto executeOnCallingThread(const http::ServerRequest &request) const -> ResponseCompletion::Result
  {
    std::optional<ResponseCompletion::Result> outcome;
    {
      asio::io_context own {1};
      startExchange(request,
                    ResponseCompletion(asio::any_io_executor {}, [&outcome](ResponseCompletion::Result result) -> void { outcome = std::move(result); }),
                    own.get_executor(),
                    [](const std::function<void()> &work) -> void { work(); });
      own.run();
      // The exchange has ended, and with it everything that could post to `own` (see
      // ExchangeRegistry). What it left behind ends with `own`.
    }

    if (!outcome.has_value())
    {
      return ResponseCompletion::Error::failed("The HTTP exchange ended without a result.");
    }
    return std::move(*outcome);
  }

  /// A response that may stay open: its live tail is read after execute() has returned, so
  /// the whole exchange runs on the runtime's I/O executor. The calling thread waits for the
  /// head and runs the application's resolver and address policy itself meanwhile.
  [[nodiscard]] auto executeOnRuntime(const http::ServerRequest &request) const -> ResponseCompletion::Result
  {
    const std::shared_ptr<runtime::Runtime> exchangeRuntime = runtimeOfExchanges();
    const auto caller = std::make_shared<detail::WaitingCaller<ResponseCompletion::Result>>();
    // A shutdown of the runtime leaves the exchange to threads that no longer run it: it ends
    // the wait instead, at once if it came after runtimeOfExchanges() looked.
    const ::mcp::detail::CancelRegistration onShutdown =
      runtime::RuntimeIoAccess::shutdownToken(*exchangeRuntime)
        .subscribeInline([caller]() -> void { caller->finish(ResponseCompletion::Error::stopped("The runtime of the HTTP exchange shut down.")); });
    startExchange(request,
                  ResponseCompletion(asio::any_io_executor {}, [caller](ResponseCompletion::Result result) -> void { caller->finish(std::move(result)); }),
                  exchangeRuntime->ioExecutor(),
                  [caller](std::function<void()> work) -> void { caller->run(std::move(work)); });
    return caller->wait();
  }

  /// `HttpClientOptions::runtime`; null for the shared runtime.
  std::shared_ptr<runtime::Runtime> runtime_;
  std::shared_ptr<const ClientConfig> config_;
  std::shared_ptr<ExchangeRegistry> registry_ = std::make_shared<ExchangeRegistry>();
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

auto HttpClientRuntime::asyncExecute(http::ServerRequest request, ::mcp::detail::Completion<http::ServerResponse> completion) const -> void
{
  impl_->asyncExecute(std::move(request), std::move(completion));
}

auto HttpClientRuntime::cancelInFlight() const noexcept -> void
{
  if (impl_)
  {
    impl_->registry_->cancelAll();
  }
}

auto detail::HttpClientRuntimeAccess::waitForUserCode(const HttpClientRuntime &runtime, const std::optional<std::chrono::steady_clock::time_point> &deadline) noexcept -> bool
{
  return runtime.impl_ == nullptr || runtime.impl_->registry_->userCode.joinUntil(deadline);
}

auto detail::HttpClientRuntimeAccess::isInUserCode(const HttpClientRuntime &runtime) noexcept -> bool
{
  return runtime.impl_ != nullptr && runtime.impl_->registry_->userCode.isCurrentThreadActive();
}
}  // namespace mcp::transport::http

// NOLINTEND(misc-include-cleaner, llvm-prefer-static-over-anonymous-namespace, readability-identifier-naming,
// cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, bugprone-unused-return-value, cert-err33-c, hicpp-signed-bitwise,
// google-runtime-int, modernize-use-trailing-return-type, readability-implicit-bool-conversion, performance-no-automatic-move,
// bugprone-empty-catch, cppcoreguidelines-pro-bounds-array-to-pointer-decay, hicpp-no-array-decay, modernize-return-braced-init-list)
