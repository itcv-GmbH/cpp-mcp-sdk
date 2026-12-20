#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/transport/http/http_server_runtime.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core.hpp>  // NOLINT(misc-include-cleaner)
#include <boost/beast/http.hpp>  // NOLINT(misc-include-cleaner)

#include "mcp/detail/async_scope.hpp"
#include "mcp/detail/cancel_source.hpp"
#include "mcp/runtime/runtime.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/transport/http/deferrable_request_handler.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/sse_stream_source.hpp"
#include "runtime/runtime_io_access.hpp"
#include "transport/http/deferred_settle_record.hpp"
#include "transport/http/http_server_runtime_access.hpp"
#include "transport/http/runtime_internal.hpp"
#if MCP_SDK_ENABLE_TLS
#  include <boost/asio/ssl.hpp>  // NOLINT(misc-include-cleaner)
#endif

// NOLINTBEGIN(misc-include-cleaner, llvm-prefer-static-over-anonymous-namespace, readability-identifier-naming,
// cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, bugprone-unused-return-value, cert-err33-c, hicpp-signed-bitwise,
// google-runtime-int, modernize-use-trailing-return-type, readability-implicit-bool-conversion, performance-no-automatic-move,
// bugprone-empty-catch, cppcoreguidelines-pro-bounds-array-to-pointer-decay, hicpp-no-array-decay, modernize-return-braced-init-list)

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

  /// Shuts the connection down in both directions, so its peer sees it end,
  /// without touching anything else of the session. For a runtime that is shut
  /// down, whose strands run nothing any more: the session's own handlers would
  /// never end the connection. It runs outside the session's strand, so only
  /// where no other thread can be inside one of the session's handlers, which
  /// may close the same socket (HttpServerRuntime::Impl::connectionsEndHere()).
  virtual auto abandon() noexcept -> void = 0;
};

/// Work handed to the strand of a session from outside it - a deferred request's continuation,
/// a request handler's answer, the result of a second pass - together with the session it runs
/// on (SessionHandoff). The strand's queue holds it only weakly; from the hand-over until the
/// strand takes it, its owner is the session registry of the run (SessionRegistry::park()).
/// Nothing runs the strands of a runtime that is shut down and runs its own contexts: work queued
/// there would stay, with everything it holds, for as long as the runtime's context - for ever
/// when it holds the runtime itself, as a continuation of the runner does (it holds the runner's
/// servers, which hold their runtime). The shutdown of such a runtime takes the work the registry
/// still holds and destroys it (ServerSharedState::releaseAtShutdown), as the runtime's drain
/// destroys the work queued on its executors. The strands of an adopted runtime run on the
/// application's context, which its shutdown does not stop: that context still runs the work
/// handed over before the shutdown, and the shutdown leaves it parked for it - except what waits
/// behind other work of the same strand, which the strand goes on to through the runtime's
/// executor, which runs nothing once the runtime is shut down: that goes with the context. A
/// context destroyed first - the application's, under an adopted runtime - destroys the strand's
/// weak reference unrun, and that takes the work out of the registry and destroys it
/// (DeferredResponseWaiter::handOff()).
class StrandHandoff
{
public:
  StrandHandoff() = default;
  virtual ~StrandHandoff() = default;
  StrandHandoff(const StrandHandoff &) = delete;
  StrandHandoff(StrandHandoff &&) = delete;
  auto operator=(const StrandHandoff &) -> StrandHandoff & = delete;
  auto operator=(StrandHandoff &&) -> StrandHandoff & = delete;

  /// Runs the work, once, on the session's strand.
  virtual auto run() -> void = 0;

private:
  friend class SessionRegistry;

  /// Its place among the registry's parked handoffs; guarded by the registry's mutex.
  std::list<std::shared_ptr<StrandHandoff>>::iterator position_;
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
  /// positions dangling. Outside the lock: a cancel that runs at once, on a
  /// thread that is on the session's strand already, may hand work to that
  /// strand (park()).
  auto cancelAll() -> void
  {
    for (const std::shared_ptr<Session> &session : liveSessions())
    {
      session->cancel();
    }
  }

  /// Calls abandon() of every live session.
  auto abandonAll() -> void
  {
    for (const std::shared_ptr<Session> &session : liveSessions())
    {
      session->abandon();
    }
  }

  /// Holds @p handoff from its hand-over until take() or releaseParked(). False once the shutdown
  /// of the run's runtime closed the registry (refuseParking(), releaseParked()): @p handoff
  /// stays the caller's.
  [[nodiscard]] auto park(const std::shared_ptr<StrandHandoff> &handoff) -> bool
  {
    const std::scoped_lock lock(mutex_);
    if (parking_ != Parking::kOpen)
    {
      return false;
    }
    parked_.push_front(handoff);
    handoff->position_ = parked_.begin();
    return true;
  }

  /// Lets go of @p handoff, which its strand is about to run; the caller holds it, so it is not
  /// destroyed here. Nothing once releaseParked() took it.
  auto take(StrandHandoff &handoff) -> void
  {
    const std::scoped_lock lock(mutex_);
    if (parking_ != Parking::kReleased)
    {
      parked_.erase(handoff.position_);
    }
  }

  /// park() refuses from now on; what is parked stays for the strand closures that hold it.
  /// Called by the shutdown of an adopted run's runtime, whose strands the application's context
  /// runs: that context still runs those closures, or destroys them with itself.
  auto refuseParking() -> void
  {
    const std::scoped_lock lock(mutex_);
    parking_ = Parking::kRefused;
  }

  /// Takes every handoff still parked, for the caller to destroy outside the lock; park()
  /// refuses from now on. Called by the shutdown of the run's runtime when it runs its own
  /// contexts, whose strands run nothing any more.
  [[nodiscard]] auto releaseParked() -> std::list<std::shared_ptr<StrandHandoff>>
  {
    std::list<std::shared_ptr<StrandHandoff>> released;
    const std::scoped_lock lock(mutex_);
    parking_ = Parking::kReleased;
    released.swap(parked_);
    return released;
  }

private:
  auto liveSessions() -> std::vector<std::shared_ptr<Session>>
  {
    std::vector<std::shared_ptr<Session>> live;
    const std::scoped_lock lock(mutex_);
    for (auto &weakSession : sessions_)
    {
      if (auto session = weakSession.lock())
      {
        live.push_back(std::move(session));
      }
    }
    return live;
  }

  /// Whether park() still holds handoffs, and who has the ones parked once it does not.
  enum class Parking : std::uint8_t
  {
    kOpen,
    /// refuseParking(): the parked handoffs stay until their strand closures take them.
    kRefused,
    /// releaseParked(): the caller took the parked handoffs.
    kReleased,
  };

  std::mutex mutex_;
  std::list<std::weak_ptr<Session>> sessions_;
  std::list<std::shared_ptr<StrandHandoff>> parked_;
  Parking parking_ = Parking::kOpen;
};

/// The runtime of a run, held for the run's sessions until the runtime is shut down. While the
/// runtime runs, a session finishes on it even once every other owner let it go. A runtime that
/// is shut down runs its context no more, and a session waiting there would keep that context,
/// and with it itself, alive if it held the runtime: the runtime's shutdown() releases this hold
/// on the thread that calls it, which holds the runtime, so this is never its last reference.
/// release() is called once, by the shutdown's callback, which owns the hold while it runs;
/// nothing else touches it before it is destroyed.
class RuntimeUntilShutdown
{
public:
  explicit RuntimeUntilShutdown(std::shared_ptr<runtime::Runtime> runtime) noexcept
    : runtime_(std::move(runtime))
  {
  }

  auto release() noexcept -> void { runtime_.reset(); }

private:
  std::shared_ptr<runtime::Runtime> runtime_;
};

/// The state of one run - from a start() to the stop() that ends it - that the accept chain
/// and the sessions the run accepted share. Each start() creates a new one, and a session holds
/// the state of the run that accepted it: a session of an earlier run that still ends after the
/// server was started again finds its own run stopped. The state outlives stop(): a session
/// completing after stop() returned touches only this state, never the server object itself.
struct ServerSharedState
{
  ServerSharedState(const std::shared_ptr<runtime::Runtime> &runtimeOfRun, HttpServerOptions optionsOfSessions, std::function<void(std::function<void()>)> secondPassHop)
    : runtime(runtimeOfRun)
    , sessionOptions(std::move(optionsOfSessions))
    , guardedSecondPassHop(std::move(secondPassHop))
    , runtimeUntilShutdown(std::make_shared<RuntimeUntilShutdown>(runtimeOfRun))
    , releaseAtShutdown(
        runtime::RuntimeIoAccess::shutdownToken(*runtimeOfRun)
          .subscribeInline(
            [held = runtimeUntilShutdown, weakRegistry = std::weak_ptr<SessionRegistry>(registry), adopted = runtime::RuntimeIoAccess::isAdopted(*runtimeOfRun)]() -> void
            {
              // The work no strand runs any more goes first, destroyed here
              // outside the registry's lock, while the hold still keeps the
              // runtime. A parked handoff holds its session and with it this
              // state: a registry that is gone holds none. An adopted runtime's
              // strands run on the application's context, which still runs the
              // work parked for them, or destroys it with itself: it stays.
              if (const std::shared_ptr<SessionRegistry> parkedIn = weakRegistry.lock())
              {
                if (adopted)
                {
                  parkedIn->refuseParking();
                }
                else
                {
                  static_cast<void>(parkedIn->releaseParked());
                }
              }
              held->release();
            }))
  {
  }

  /// The live sessions of the run and the work handed to their strands (StrandHandoff). The
  /// release at the runtime's shutdown (releaseAtShutdown) holds it weakly.
  const std::shared_ptr<SessionRegistry> registry = std::make_shared<SessionRegistry>();
  std::atomic<std::size_t> activeConnections {0};
  /// Whether the run's connections run on the runtime's own threads - the worker threads of a
  /// runtime with threads, the thread that drives a manual one - rather than on threads of the
  /// application, which run an adopted runtime. Set by the accept chain, which runs on the
  /// threads the connections run on, before it registers a connection.
  std::atomic<bool> connectionsOnOwnThreads {false};
  /// Tracks the running request-handler frames so stop() can wait for them without
  /// self-joining. Closed by the stop() that ends the run.
  ::mcp::detail::AsyncScope handlerScope;
  /// Counts the stop() calls whose handler-scope join returned; only the stop()
  /// that ends a run joins. While a handler call holds its frame only a join
  /// that excludes that frame - one on the call's own thread, a stop() called
  /// from inside the handler - can return, so a call that sees the count change
  /// stopped the runtime itself.
  std::atomic<std::uint64_t> stopJoinsDone {0U};
  /// Tracks the calls of application code the runtime makes from a handler: a request
  /// handler, a deferred request's continuation, and the report of what one of them threw
  /// (guardedHandlerCall()). Never closed. Once the runtime the server runs on is shut down, no
  /// deferred answer is delivered any more, and stop() waits for these calls instead of the
  /// handler scope.
  ::mcp::detail::AsyncScope applicationCalls;
  /// The runtime every Asio operation of the run hangs off. Held weakly, and strongly only
  /// until the runtime is shut down (runtimeUntilShutdown): the server holds it for the run, and
  /// an owner of a session outside the runtime's contexts holds it with the session
  /// (HeldSession).
  const std::weak_ptr<runtime::Runtime> runtime;
  /// The options a session of the run runs with: the server's, without the runtime (see runtime).
  const HttpServerOptions sessionOptions;
  /// Runner-injected guarded hop for the deferred second pass (HSV notification ruling):
  /// runs @p body on the handler executor under the runner's transport guard, the guard
  /// frame acquired INSIDE the posted task (AsyncScope frames are thread-bound). Empty
  /// for a runtime no runner installed one on (standalone): the delivery path then runs
  /// the continuation inline, exactly as before. The one installed when the run started.
  const std::function<void(std::function<void()>)> guardedSecondPassHop;
  const std::shared_ptr<RuntimeUntilShutdown> runtimeUntilShutdown;
  const ::mcp::detail::CancelRegistration releaseAtShutdown;
};

/// A session held by an owner outside the contexts of its runtime - a hop that keeps the
/// continuation it was handed, a thread of the application - together with that runtime, which
/// the session holds only until the runtime is shut down (ServerSharedState::runtime). The
/// session goes first: its Asio objects are destroyed while the runtime, and with it their
/// context, is still there.
template<typename Derived>
struct HeldSession
{
  /// The runtime, then the session; the session is empty when either is gone.
  static auto lock(const std::weak_ptr<runtime::Runtime> &weakRuntime, const std::weak_ptr<Derived> &weakSession) -> HeldSession
  {
    HeldSession held {weakRuntime.lock(), nullptr};
    if (held.runtime != nullptr)
    {
      held.session = weakSession.lock();
    }
    return held;
  }

  std::shared_ptr<runtime::Runtime> runtime;
  std::shared_ptr<Derived> session;
};

/// The StrandHandoff of a session of type Derived: @p Work is called with the session, on its
/// strand.
template<typename Derived, typename Work>
class SessionHandoff final : public StrandHandoff
{
public:
  SessionHandoff(std::shared_ptr<Derived> session, Work work)
    : session_(std::move(session))
    , work_(std::move(work))
  {
  }

  [[nodiscard]] auto session() const noexcept -> const std::shared_ptr<Derived> & { return session_; }

  auto run() -> void override { work_(*session_); }

private:
  std::shared_ptr<Derived> session_;
  Work work_;
};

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
#endif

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

/// Runs a request handler or the continuation of a deferred request as a frame of
/// @p shared's applicationCalls. An exception is reported and becomes a 500 response.
template<typename Call>
auto guardedHandlerCall(ServerSharedState &shared, const HttpServerOptions &options, Call &&call) -> decltype(call())
{
  const std::optional<::mcp::detail::AsyncScope::Invocation> running = shared.applicationCalls.tryEnter();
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

    const std::weak_ptr<runtime::Runtime> weakRuntime = session.shared_->runtime;
    const std::weak_ptr<Derived> weakSession = session.weak_from_this();
    liveSource_->setAvailabilityCallback(
      [weakRuntime, weakSession]() -> void
      {
        // Post onto the strand so live writes stay serialized on the session strand.
        if (const HeldSession<Derived> held = HeldSession<Derived>::lock(weakRuntime, weakSession); held.session != nullptr)
        {
          asio::post(held.session->strand_, [self = held.session]() -> void { self->onLiveDataAvailable(); });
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

/// The request handler of a session. It is always called with a resume
/// function, whether the handler answers before it returns or defers: the
/// invocation is posted to the handler executor and the response goes back
/// through that resume.
struct SessionRequestHandler
{
  http::HttpDeferrableRequestHandler call;
  /// True for the frame-holding deferral form (setFrameHoldingDeferrableRequestHandler):
  /// a deferred request holds a handler-scope lease across the deferral, so
  /// cancel() skips while the answer of the request's in-flight handler has
  /// not been delivered yet and stop() waits for that delivery (ruling D of
  /// the request-path reshape: cancel never settles a deferred wait out from
  /// under a running handler).
  bool holdsFrameAcrossDeferral = false;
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
/// do nothing. The wait delivers the first call of the request's resume; a
/// later call is delivered only when the settle record announced it (the
/// request was deferred again), and any other is ignored unrun.
///
/// A frame-holding deferral (SessionRequestHandler::holdsFrameAcrossDeferral)
/// additionally holds a handler-scope lease across the deferral: handlerActive_
/// stays set until the answer is delivered, so cancel() skips while the
/// request's handler is still running and stop() waits for the delivery
/// instead of settling the wait out from under it. The stop path settles a
/// server-settleable wait itself only while the request still waits for its
/// verification: once a pass went on to the request's handler, stop() waits
/// for the handler's answer like for any other.
///
/// Every continuation the wait delivers (a second pass, the answer the resume
/// chain brings, the stop path's settle) is in flight from deliverSecondPass()
/// until its result is back in finishHoppedDelivery(). While one is, the stop
/// path does not settle the wait: the continuation may start the request's
/// handler, so stop() waits for it as for any running handler. On a
/// frame-holding deferral each one carries a handler-scope hold and runs as a
/// frame of that scope, so a stop() called from inside it does not wait for
/// itself. One handed over after stop() closed that scope carries none, and
/// stop() may return before it runs (the deadline, or another continuation's
/// answer, ends the wait): it is handed over with the settle record's gate
/// set, so a pass over the request answers that the server is shutting down
/// instead of starting a handler.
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
  using HoldLease = ::mcp::detail::AsyncScope::Lease;

  /// The resume function of this session's request. It holds the session
  /// weakly, so a handler that keeps it does not keep the connection, and it
  /// holds no execution context: while it hands the continuation over it holds
  /// the runtime (and with it the executor the strand runs on) and then the
  /// session (HeldSession), and a resume that finds either gone does nothing.
  /// Its last reference is therefore droppable on a foreign thread after
  /// stop() (row G-34). The continuation goes to the strand as a StrandHandoff:
  /// one handed over after the runtime's shutdown is destroyed on the calling
  /// thread, and one still queued when the runtime shuts down on the thread that
  /// shuts it down - except on an adopted runtime, whose context still runs it.
  auto makeResumeFunction(unsigned httpVersion) -> http::HttpResumeFunction
  {
    Derived &session = derived();
    return [weakRuntime = session.shared_->runtime, weakSession = session.weak_from_this(), httpVersion](http::HttpResponseContinuation continuation) -> void
    {
      if (const HeldSession<Derived> held = HeldSession<Derived>::lock(weakRuntime, weakSession); held.session != nullptr)
      {
        handOff(held.session,
                [httpVersion, continuation = std::move(continuation)](Derived &self) mutable -> void { self.onDeferredResume(httpVersion, std::move(continuation)); });
      }
    };
  }

  /// Hands @p work to the strand of @p session from outside it (StrandHandoff); the strand calls
  /// it with the session. Once the run's runtime is shut down the work is destroyed instead: on
  /// this thread when the shutdown came first, else on the thread that shut the runtime down -
  /// unless the runtime is adopted: the application's context then still runs the closure.
  /// Work whose strand closure is destroyed unrun - its context is destroyed, or was shut down
  /// before the post - is destroyed with that closure (Ticket), which holds it only weakly, so
  /// the queue never keeps the session, and with it the runtime, alive.
  template<typename Work>
  static auto handOff(const std::shared_ptr<Derived> &session, Work work) -> void
  {
    /// The strand closure's reference to the parked handoff: the closure takes the handoff out
    /// of the registry and runs it; a ticket destroyed with the handoff still parked takes it out
    /// and destroys it unrun.
    struct Ticket
    {
      Ticket() = default;
      ~Ticket()
      {
        try
        {
          static_cast<void>(take());
        }
        catch (...)
        {
          // Only the registry's lock throws: the work stays parked, until the runtime's shutdown
          // unless the runtime is adopted.
        }
      }
      Ticket(const Ticket &) = delete;
      Ticket(Ticket &&) = delete;
      auto operator=(const Ticket &) -> Ticket & = delete;
      auto operator=(Ticket &&) -> Ticket & = delete;

      /// The parked handoff, taken out of the registry; null once taken, or released by the
      /// runtime's shutdown.
      auto take() -> std::shared_ptr<SessionHandoff<Derived, Work>>
      {
        std::shared_ptr<SessionHandoff<Derived, Work>> taken = std::exchange(handoff, {}).lock();
        if (taken != nullptr)
        {
          taken->session()->shared_->registry->take(*taken);
        }
        return taken;
      }

      std::weak_ptr<SessionHandoff<Derived, Work>> handoff;
    };

    const auto handoff = std::make_shared<SessionHandoff<Derived, Work>>(session, std::move(work));
    if (!session->shared_->registry->park(handoff))
    {
      return;
    }
    const auto ticket = std::make_shared<Ticket>();
    ticket->handoff = handoff;
    asio::post(session->strand_,
               [ticket]() -> void
               {
                 if (const std::shared_ptr<SessionHandoff<Derived, Work>> taken = ticket->take())
                 {
                   taken->run();
                 }
               });
  }

  /// Called once the handler returned no response. @p holdLease is the
  /// handler-scope lease of a frame-holding deferral (empty otherwise): it is
  /// kept by the session while the wait stands and released with the delivery.
  /// @p settleRecord is the request's settle record (frame-holding form only,
  /// null otherwise): when the authorization step marked it server-settleable,
  /// the request's wait may be settled by the stop path with a stop-error
  /// answer instead of waiting for the kept verification task (row G-79).
  /// On a cancelled session a plain deferral ends here without an answer; a
  /// frame-holding one stands with its lease all the same - cancel() skipped
  /// while its handler call ran - so stop() waits for the answer the call
  /// deferred, or for the deadline.
  auto awaitDeferredResponse(unsigned httpVersion, std::optional<HoldLease> holdLease, std::shared_ptr<detail::DeferredSettleRecord> settleRecord) -> void
  {
    Derived &session = derived();
    settleRecord_ = std::move(settleRecord);
    const bool serverSettleable = settleRecord_ != nullptr && settleRecord_->serverSettleable && static_cast<bool>(settleRecord_->settleResume);
    if (serverSettleable)
    {
      serverSettleable_ = true;
    }

    if (session.cancelled_ && !holdLease.has_value())
    {
      session.finish();
      return;
    }

    // The wait stands (kWaiting) before any continuation is delivered: a continuation's result
    // lands in finishHoppedDelivery, which settles the standing wait or drops into a wait
    // settled meanwhile (cancel at stop, deadline) first-wins.
    frameHolding_ = holdLease.has_value();
    deferredHoldLease_ = std::move(holdLease);
    deferredPhase_ = DeferredPhase::kWaiting;
    deferredHttpVersion_ = httpVersion;
    deferredTimer_.emplace(session.strand_);
    deferredTimer_->expires_at(timerDeadlineAfter(session.options_.deferredRequestTimeout));
    deferredTimer_->async_wait(asio::bind_executor(session.strand_, [self = session.shared_from_this()](beast::error_code ec) -> void { self->onDeferredTimer(ec); }));

    if (pendingResume_)
    {
      // A resume that arrived before the wait stood. On a cancelled session the stop path's
      // settle waits for its pass: a pass that defers the request again settles it then.
      http::HttpResponseContinuation continuation = std::move(*pendingResume_);
      pendingResume_.reset();
      deliverSecondPass(std::move(continuation), httpVersion);
      return;
    }

    if (session.cancelled_ && serverSettleable_)
    {
      settleServerSettleableWait();
    }
  }

  /// Delivers a continuation of the deferred request while its wait stands. With the
  /// runner-injected guarded hop installed, the continuation runs on the handler executor under
  /// the runner's transport guard (acquired inside the posted task) and its result is posted
  /// back to this strand; without a hop (standalone runtime) it runs inline on the strand. It is
  /// in flight until its result reaches finishHoppedDelivery. On a frame-holding deferral it
  /// carries a handler-scope hold (takePassHold) and runs as a frame of that scope: stop() waits
  /// for it, and a stop() called from inside it excludes it. Handed over after stop() closed that
  /// scope it carries none; it then sets the settle record's gate before it is handed over, so
  /// it starts no handler however late it runs. The body handed to the hop holds the session
  /// from outside the runtime's contexts, and with it the runtime (HeldSession); once the
  /// runtime object is gone its threads run nothing any more, and the continuation is destroyed
  /// unrun.
  auto deliverSecondPass(http::HttpResponseContinuation continuation, unsigned httpVersion) -> void
  {
    Derived &session = derived();
    std::shared_ptr<runtime::Runtime> runtimeOfHop;
    if (session.shared_->guardedSecondPassHop)
    {
      runtimeOfHop = session.shared_->runtime.lock();
      if (runtimeOfHop == nullptr)
      {
        return;
      }
    }
    HoldLease hold = takePassHold();
    ++passesInFlight_;
    if (frameHolding_ && !hold)
    {
      ++holdlessPassesInFlight_;
      settleRecord_->verifierGate.store(true);
    }

    if (runtimeOfHop != nullptr)
    {
      const asio::any_io_executor handlerExecutor = runtimeOfHop->handlerExecutor();
      // The hop takes a copyable body: the hold travels in a shared slot, released with it
      // should the hop drop the body unrun.
      auto body = [owner = HeldSession<Derived> {std::move(runtimeOfHop), session.shared_from_this()},
                   httpVersion,
                   continuation = std::move(continuation),
                   carried = std::make_shared<HoldLease>(std::move(hold))]() -> void
      {
        const std::shared_ptr<Derived> &self = owner.session;
        HoldLease held = std::move(*carried);
        http::ServerResponse result = self->runUnderHold(continuation, held);
        handOff(self,
                [httpVersion, result = std::move(result), held = std::move(held)](Derived &delivered) mutable -> void
                { delivered.finishHoppedDelivery(httpVersion, std::move(result), std::move(held)); });
      };
      const auto hook = session.shared_->guardedSecondPassHop;
      asio::post(handlerExecutor, [hook, body]() { hook(body); });
    }
    else
    {
      http::ServerResponse result = runUnderHold(continuation, hold);
      finishHoppedDelivery(httpVersion, std::move(result), std::move(hold));
    }
  }

  /// Strand-side completion of a delivered continuation; @p hold is the hold it carried.
  /// Finalizes the standing wait: on a wait the authorization step made server-settleable, a
  /// pass that deferred the request again returns the re-deferred result
  /// (detail::isReDeferredResult), which leaves the wait standing for the answer the resume chain
  /// delivers later, the cancel-settle at stop, or the deadline - and once no other continuation
  /// is in flight on a cancelled session, the stop path settles it then, unless a pass went on to
  /// the request's handler, whose answer stop() waits for. Any other result is the answer and is
  /// delivered. Only such a wait carries passes, so on any other wait a status 0 is an
  /// application's result, which sendResponse() answers with 500. Each result carries its own
  /// meaning, so the order in which the results of chained passes reach the strand does not
  /// matter. A result arriving after the wait was settled is dropped (first-wins, no throw).
  auto finishHoppedDelivery(unsigned httpVersion, http::ServerResponse result, HoldLease hold) -> void
  {
    --passesInFlight_;
    if (frameHolding_ && !hold)
    {
      --holdlessPassesInFlight_;
    }
    if (deferredPhase_ != DeferredPhase::kWaiting)
    {
      return;
    }
    if (serverSettleable_ && detail::isReDeferredResult(result))
    {
      keepPassHold(std::move(hold));
      if (passesInFlight_ == 0U && derived().cancelled_ && stopMaySettle())
      {
        settleServerSettleableWait();
      }
      return;
    }
    deferredPhase_ = DeferredPhase::kSettled;
    deferredTimer_->cancel();
    hold.release();
    endDeferredHold();
    derived().sendResponse(httpVersion, std::move(result));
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

  /// True when this session's deferred wait is a server-settleable
  /// verification wait (row G-79) that cancel() settles with a stop-error
  /// answer instead of skipping under the held frame. Not while a
  /// continuation is in flight: it may start the request's handler, so
  /// cancel() skips under the held frame and stop() waits for it; a pass
  /// that defers the request again for a repeated verification settles it
  /// (finishHoppedDelivery). Never once a pass went on to the request's
  /// handler: stop() then waits for the handler's answer.
  auto settleServerSettleableWaitOnCancel() -> bool
  {
    if (deferredPhase_ != DeferredPhase::kWaiting || passesInFlight_ > 0U || !stopMaySettle())
    {
      return false;
    }

    settleServerSettleableWait();
    return true;
  }

  /// Settles a server-settleable wait with a stop-error answer (row G-79),
  /// once. Flips the record's gate first, so a verification task the
  /// executor kept never calls the user's verifier and a pass delivered
  /// after this starts no handler, then settles through the held
  /// (runner-wrapped) resume chain: the resume queues its continuation on the
  /// session strand, which settles the wait (first-wins), runs afterResponse,
  /// delivers the stop-error answer and releases the frame-holding lease, so
  /// stop()'s join returns without the parked task ever running. Runs on the
  /// strand.
  auto settleServerSettleableWait() -> void
  {
    if (settleRecord_ == nullptr || stopSettleIssued_)
    {
      return;
    }

    stopSettleIssued_ = true;
    settleRecord_->verifierGate.store(true);
    if (settleRecord_->settleResume)
    {
      settleRecord_->announcedResumes.fetch_add(1U);
      settleRecord_->settleResume([]() -> http::ServerResponse { return detail::shuttingDownResponse(); });
    }
  }

  /// True while a handler invocation for this request is in flight (its
  /// handlerScope frame is held), and - for a frame-holding deferral - while
  /// the deferred answer has not been delivered yet. Set on the session strand
  /// when the request is dispatched, cleared by the invocation's completion
  /// (a plain deferral) or by the delivery (a frame-holding deferral), and
  /// checked by cancel() on the strand: cancel() must not close the connection
  /// or settle a deferred wait under a held frame, so it skips while set.
  bool handlerActive_ = false;

private:
  enum class DeferredPhase : std::uint8_t
  {
    kIdle,
    kWaiting,
    kSettled,
  };

  auto derived() noexcept -> Derived & { return static_cast<Derived &>(*this); }

  /// The handler-scope hold a continuation of a frame-holding deferral
  /// carries: the wait's own while the wait has it, else a new one - none
  /// once stop() closed the scope. Nothing for any other deferral.
  auto takePassHold() -> HoldLease
  {
    if (!frameHolding_)
    {
      return {};
    }
    if (deferredHoldLease_.has_value())
    {
      HoldLease hold = std::move(*deferredHoldLease_);
      deferredHoldLease_.reset();
      return hold;
    }
    std::optional<HoldLease> acquired = derived().shared_->handlerScope.tryAcquire();
    return acquired.has_value() ? std::move(*acquired) : HoldLease {};
  }

  /// Takes back the hold of a continuation that deferred the request again.
  /// The wait keeps it when it has none and either no other continuation is
  /// in flight or one is in flight without a hold, which it then covers.
  /// Otherwise it is released: every continuation still in flight holds its
  /// own, and a stop() called from inside one of them must not wait for a
  /// hold only that continuation's return would release.
  auto keepPassHold(HoldLease hold) -> void
  {
    if (hold && !deferredHoldLease_.has_value() && (passesInFlight_ == 0U || holdlessPassesInFlight_ > 0U))
    {
      deferredHoldLease_ = std::move(hold);
    }
  }

  /// Runs @p continuation on the calling thread, as a frame of the handler
  /// scope while @p hold holds one, and puts the hold back into @p hold
  /// afterwards. A continuation that throws is answered 500.
  auto runUnderHold(const http::HttpResponseContinuation &continuation, HoldLease &hold) -> http::ServerResponse
  {
    Derived &session = derived();
    std::optional<::mcp::detail::AsyncScope::Invocation> frame = ::mcp::detail::AsyncScope::adopt(std::move(hold));
    http::ServerResponse result = guardedHandlerCall(*session.shared_, session.options_, continuation);
    if (frame.has_value())
    {
      hold = session.shared_->handlerScope.transferToLease(*frame);
    }
    return result;
  }

  /// Ends a frame-holding deferral: the delivery (or the timeout) clears the
  /// in-flight mark and releases the lease stop() waits for. A plain deferral
  /// holds nothing, so this is a no-op for it.
  auto endDeferredHold() noexcept -> void
  {
    handlerActive_ = false;
    deferredHoldLease_.reset();
  }

  /// The stop path may settle this wait with a stop-error answer: the
  /// authorization step made it server-settleable, and no pass over the
  /// request has gone on to its handler (DeferredSettleRecord::handlerEntered).
  [[nodiscard]] auto stopMaySettle() const -> bool { return serverSettleable_ && !settleRecord_->handlerEntered.load(); }

  /// Admits one call of the request's resume: its first, and one more for each
  /// call the settle record announced (DeferredSettleRecord::announcedResumes).
  /// Any other call is the resume called again, which is ignored.
  auto admitResume() -> bool
  {
    const std::uint32_t announced = settleRecord_ != nullptr ? settleRecord_->announcedResumes.load() : 0U;
    if (resumesAdmitted_ > announced)
    {
      return false;
    }

    ++resumesAdmitted_;
    return true;
  }

  auto onDeferredResume(unsigned httpVersion, http::HttpResponseContinuation continuation) -> void
  {
    if (deferredPhase_ == DeferredPhase::kSettled || !admitResume())
    {
      // The request is resolved, or its resume was called again: the call is
      // ignored and its continuation destroyed unrun.
      return;
    }

    if (deferredPhase_ == DeferredPhase::kWaiting)
    {
      Derived &session = derived();
      if (!continuation)
      {
        deferredPhase_ = DeferredPhase::kSettled;
        deferredTimer_->cancel();
        endDeferredHold();
        session.sendResponse(httpVersion, deferredFailureResponse(beast_http::status::internal_server_error, "Internal server error"));
        return;
      }

      // Shape (b): the wait already stands (kWaiting). Deliver the continuation through
      // the guarded hop; its result lands in finishHoppedDelivery, which keeps the wait
      // standing on a re-deferral or delivers the answer (dropping into an
      // already-settled wait first-wins).
      deliverSecondPass(std::move(continuation), httpVersion);
      return;
    }

    // kIdle: the handler has not answered yet, so whether this request defers
    // is undecided. Keep the resume; the invocation's completion
    // (awaitDeferredResponse) delivers it when the request turns out deferred.
    // If the handler answered at once the kept continuation is destroyed unrun.
    pendingResume_ = std::move(continuation);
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
    http::ServerResponse response = deferredFailureResponse(beast_http::status::service_unavailable, "Request processing timed out.");
    endDeferredHold();
    session.sendResponse(deferredHttpVersion_, std::move(response));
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
  /// A resume that arrived while the handler had not answered yet. The
  /// invocation's completion delivers it when the request turns out deferred;
  /// if the handler answered at once it is destroyed unrun. Strand-confined;
  /// only the first resume is kept (admitResume).
  std::optional<http::HttpResponseContinuation> pendingResume_;
  /// Calls of the request's resume admitted so far (admitResume).
  /// Strand-confined.
  std::uint32_t resumesAdmitted_ = 0U;
  /// The handler-scope lease of a frame-holding deferral, kept while its wait
  /// stands and no continuation carries it, so cancel() skips and stop() waits
  /// for the delivery. Strand-confined.
  std::optional<HoldLease> deferredHoldLease_;
  /// Continuations delivered whose results have not reached
  /// finishHoppedDelivery yet. Strand-confined.
  std::size_t passesInFlight_ = 0U;
  /// Of those, the ones of a frame-holding deferral that carry no hold: handed
  /// over after stop() closed the handler scope while another one carried the
  /// wait's, with the settle record's gate set. Strand-confined.
  std::size_t holdlessPassesInFlight_ = 0U;
  /// The wait is a frame-holding deferral's: its continuations carry holds,
  /// and it has a settle record. Strand-confined.
  bool frameHolding_ = false;
  /// The stop path's settle was issued; it is issued once. Strand-confined.
  bool stopSettleIssued_ = false;
  /// Row G-79: this request's deferred wait is server-settleable - the
  /// authorization step deferred it for token verification and handed over the
  /// resume to settle it through. Strand-confined; set when the wait is
  /// established from the request's settle record.
  bool serverSettleable_ = false;
  /// Row G-79: the request's settle record. The stop path flips its verifier
  /// gate and settles the wait through its held resume; a continuation handed
  /// over without a hold sets the gate too. It counts the resume calls the
  /// request was deferred again for. Strand-confined.
  std::shared_ptr<detail::DeferredSettleRecord> settleRecord_;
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
  PlainSession(std::shared_ptr<ServerSharedState> shared, tcp::socket socket, SessionRequestHandler requestHandler)
    : shared_(std::move(shared))
    , stream_(std::move(socket))
    , strand_(asio::make_strand(stream_.socket().get_executor()))
    , options_(shared_->sessionOptions)
    , requestHandler_(std::move(requestHandler))
  {
  }

  /// Registers this session's position before start(): finish() unregisters
  /// itself so the registry stays proportional to live sessions.
  auto setRegistryPosition(SessionRegistry::Position position) noexcept -> void { position_ = position; }

  auto abandon() noexcept -> void override
  {
    beast::error_code ec;
    stream_.socket().shutdown(tcp::socket::shutdown_both, ec);
  }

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
                       if (self->settleServerSettleableWaitOnCancel())
                       {
                         return;
                       }
                       if (self->handlerActive_)
                       {
                         return;
                       }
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
      // The posted invocation delivers the answer on the session strand: it sends
      // a returned response at once or establishes the deferred wait for a nullopt
      // answer. No wait is established here; this I/O thread does not wait.
      return;
    }

    sendResponse(httpVersion, std::move(*serverResponse));
  }

  auto sendResponse(unsigned httpVersion, http::ServerResponse serverResponse) -> void
  {
    serverResponse = detail::applicationAnswer(std::move(serverResponse));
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
    // keeps a long-lived server's registry at ~live-session size. The state of
    // the run outlives stop(), so this is safe even when the session ends after
    // stop() returned.
    if (position_.has_value())
    {
      shared_->registry->unregisterSession(*position_);
      position_.reset();
      shared_->activeConnections.fetch_sub(1);
    }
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

    // Once the runtime object is gone, its threads run nothing any more.
    const std::shared_ptr<runtime::Runtime> runtimeOfRun = shared_->runtime.lock();
    if (runtimeOfRun == nullptr)
    {
      return detail::shuttingDownResponse();
    }

    const auto translated = std::make_shared<http::ServerRequest>();
    translated->method = *method;
    translated->path = std::string(request.target());
    translated->headers = toHeaderList(request.base());
    translated->body = std::move(request.body());
    // The handler runs on the handler executor, never on this I/O thread: the
    // invocation is posted and this returns nullopt (defer). The invocation
    // delivers the answer on the session strand: a returned response is sent at
    // once without establishing a deferred wait - so a resume the handler called
    // while it ran finds no wait and is dropped - and a nullopt answer
    // establishes the wait there, so resumes from any thread count (first
    // wins). The handlerScope token is acquired inside the posted invocation, so
    // a request whose invocation has not run when stop() closed the scope is
    // refused there (503 delivered on the strand) and no user code runs after
    // stop() returned. handlerActive_ marks the in-flight invocation on the
    // strand so cancel() never closes the connection or settles a wait under a
    // held frame.
    //
    // The frame-holding deferral form (holdsFrameAcrossDeferral) covers the
    // handler invocation with a stack frame - so a stop() called from inside
    // the handler excludes the caller's own frame instead of self-joining on
    // the request's hold (the G-13 self-join family) - and transfers the
    // frame's hold into a movable lease when the invocation ends: the lease
    // outlives the invocation and is kept by the wait across the deferral, so
    // cancel() skips (handlerActive_ stays set) and stop() waits for the
    // answer's delivery instead of settling the wait under the request's
    // running handler (ruling D).
    handlerActive_ = true;
    const auto resume = makeResumeFunction(httpVersion);
    const bool holdFrame = requestHandler_.holdsFrameAcrossDeferral;
    if (holdFrame)
    {
      // Row G-79: the frame-holding request path carries a settle record from
      // the authorization step to this request's deferred wait: the stop path
      // settles a verification-pending wait through it (a stop-error answer)
      // instead of waiting for the kept verification task.
      translated->deferredSettle = std::make_shared<detail::DeferredSettleRecord>();
    }
    const auto self = shared_from_this();
    asio::post(
      runtimeOfRun->handlerExecutor(),
      [self, translated, resume, httpVersion, holdFrame]() mutable -> void
      {
        std::optional<http::ServerResponse> response;
        std::optional<::mcp::detail::AsyncScope::Lease> holdLease;
        bool stoppedFromInside = false;
        if (holdFrame)
        {
          // Frame-holding form: the stack frame covers the handler
          // invocation (a stop() from inside the handler excludes it),
          // and the frame's hold is transferred into the lease the
          // deferral keeps: it outlives the invocation, so cancel()
          // skips and stop() waits for the delivery (ruling D).
          std::optional<::mcp::detail::AsyncScope::Invocation> frame = self->shared_->handlerScope.tryEnter();
          if (frame.has_value())
          {
            const std::uint64_t stopJoinsBefore = self->shared_->stopJoinsDone.load();
            response = guardedHandlerCall(
              *self->shared_, self->options_, [self, translated, resume]() -> std::optional<http::ServerResponse> { return self->requestHandler_.call(translated, resume); });
            stoppedFromInside = self->shared_->stopJoinsDone.load() != stopJoinsBefore;
            holdLease = self->shared_->handlerScope.transferToLease(*frame);
          }
          else
          {
            response = detail::shuttingDownResponse();
          }
        }
        else
        {
          // Plain form: the stack-pinned Invocation frame covers the
          // handler call (it lives for the scope of this branch).
          const std::optional<::mcp::detail::AsyncScope::Invocation> frame = self->shared_->handlerScope.tryEnter();
          if (frame.has_value())
          {
            response = guardedHandlerCall(
              *self->shared_, self->options_, [self, translated, resume]() -> std::optional<http::ServerResponse> { return self->requestHandler_.call(translated, resume); });
          }
          else
          {
            response = detail::shuttingDownResponse();
          }
        }
        // Row G-79: pick up the settle record the authorization step
        // may have filled (frame-holding form only). Read here, on the
        // handler-executor thread right after the handler returned; the
        // hand-over to the strand below orders the read against the session
        // strand.
        std::shared_ptr<detail::DeferredSettleRecord> settleRecord;
        if (holdFrame && translated->deferredSettle != nullptr)
        {
          settleRecord = translated->deferredSettle;
        }
        handOff(self,
                [response = std::move(response), httpVersion, holdLease = std::move(holdLease), stoppedFromInside, settleRecord](PlainSession &session) mutable -> void
                {
                  if (response.has_value())
                  {
                    session.handlerActive_ = false;
                    session.sendResponse(httpVersion, std::move(*response));
                    return;
                  }
                  const bool serverSettleable = settleRecord != nullptr && settleRecord->serverSettleable && static_cast<bool>(settleRecord->settleResume);
                  if (session.cancelled_ && !serverSettleable && (!holdLease.has_value() || stoppedFromInside))
                  {
                    // Shutting down, and a plain deferral or one whose handler
                    // call stopped the runtime itself (that stop() returned
                    // without waiting for it): the wait was never established.
                    // Fail the request by closing it.
                    session.handlerActive_ = false;
                    beast::error_code ec;
                    session.stream_.socket().cancel(ec);
                    session.finish();
                    return;
                  }
                  // Deferred: a plain deferral ends the in-flight mark here;
                  // a frame-holding deferral keeps it (the delivery clears
                  // it) and moves the lease into the wait, on a cancelled
                  // session too: cancel() skipped under the handler call,
                  // and stop() waits for the answer it deferred. A cancelled
                  // server-settleable wait is settled by awaitDeferredResponse.
                  if (!holdLease.has_value())
                  {
                    session.handlerActive_ = false;
                  }
                  session.awaitDeferredResponse(httpVersion, std::move(holdLease), std::move(settleRecord));
                });
      });
    return std::nullopt;
  }

  /// The state of the run that accepted this session (ServerSharedState).
  std::shared_ptr<ServerSharedState> shared_;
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
  std::optional<SessionRegistry::Position> position_;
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
  TlsSession(std::shared_ptr<ServerSharedState> shared, tcp::socket socket, std::shared_ptr<ssl::context> tlsContext, SessionRequestHandler requestHandler)
    : shared_(std::move(shared))
    , stream_(std::move(socket), *tlsContext)
    , strand_(asio::make_strand(beast::get_lowest_layer(stream_).socket().get_executor()))
    , tlsContext_(std::move(tlsContext))
    , options_(shared_->sessionOptions)
    , requestHandler_(std::move(requestHandler))
  {
  }

  /// Registers this session's position before start(): finish() unregisters
  /// itself so the registry stays proportional to live sessions.
  auto setRegistryPosition(SessionRegistry::Position position) noexcept -> void { position_ = position; }

  auto abandon() noexcept -> void override
  {
    beast::error_code ec;
    beast::get_lowest_layer(stream_).socket().shutdown(tcp::socket::shutdown_both, ec);
  }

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
                       if (self->settleServerSettleableWaitOnCancel())
                       {
                         // Row G-79: this request's wait is server-settleable
                         // (token verification pending). Settle it with a
                         // stop-error answer instead of skipping under the held
                         // frame: the settle queues its resume on the strand,
                         // which delivers the answer and releases the
                         // frame-holding lease so stop()'s join returns.
                         return;
                       }
                       if (self->handlerActive_)
                       {
                         // A handler invocation is in flight (its frame is held):
                         // do not close the connection or settle a wait under it.
                         // The invocation delivers its answer on the strand and
                         // the connection closes with the delivery.
                         return;
                       }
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
      // The posted invocation delivers the answer on the session strand: it sends
      // a returned response at once or establishes the deferred wait for a nullopt
      // answer. No wait is established here; this I/O thread does not wait.
      return;
    }

    sendResponse(httpVersion, std::move(*serverResponse));
  }

  auto sendResponse(unsigned httpVersion, http::ServerResponse serverResponse) -> void
  {
    serverResponse = detail::applicationAnswer(std::move(serverResponse));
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
    // keeps a long-lived server's registry at ~live-session size. The state of
    // the run outlives stop(), so this is safe even when the session ends after
    // stop() returned.
    if (position_.has_value())
    {
      shared_->registry->unregisterSession(*position_);
      position_.reset();
      shared_->activeConnections.fetch_sub(1);
    }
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

    // Once the runtime object is gone, its threads run nothing any more.
    const std::shared_ptr<runtime::Runtime> runtimeOfRun = shared_->runtime.lock();
    if (runtimeOfRun == nullptr)
    {
      return detail::shuttingDownResponse();
    }

    const auto translated = std::make_shared<http::ServerRequest>();
    translated->method = *method;
    translated->path = std::string(request.target());
    translated->headers = toHeaderList(request.base());
    translated->body = std::move(request.body());
    // The handler runs on the handler executor, never on this I/O thread: the
    // invocation is posted and this returns nullopt (defer). The invocation
    // delivers the answer on the session strand: a returned response is sent at
    // once without establishing a deferred wait - so a resume the handler called
    // while it ran finds no wait and is dropped - and a nullopt answer
    // establishes the wait there, so resumes from any thread count (first
    // wins). The handlerScope token is acquired inside the posted invocation, so
    // a request whose invocation has not run when stop() closed the scope is
    // refused there (503 delivered on the strand) and no user code runs after
    // stop() returned. handlerActive_ marks the in-flight invocation on the
    // strand so cancel() never closes the connection or settles a wait under a
    // held frame.
    //
    // The frame-holding deferral form (holdsFrameAcrossDeferral) covers the
    // handler invocation with a stack frame - so a stop() called from inside
    // the handler excludes the caller's own frame instead of self-joining on
    // the request's hold (the G-13 self-join family) - and transfers the
    // frame's hold into a movable lease when the invocation ends: the lease
    // outlives the invocation and is kept by the wait across the deferral, so
    // cancel() skips (handlerActive_ stays set) and stop() waits for the
    // answer's delivery instead of settling the wait under the request's
    // running handler (ruling D).
    handlerActive_ = true;
    const auto resume = makeResumeFunction(httpVersion);
    const bool holdFrame = requestHandler_.holdsFrameAcrossDeferral;
    if (holdFrame)
    {
      // Row G-79: the frame-holding request path carries a settle record from
      // the authorization step to this request's deferred wait: the stop path
      // settles a verification-pending wait through it (a stop-error answer)
      // instead of waiting for the kept verification task.
      translated->deferredSettle = std::make_shared<detail::DeferredSettleRecord>();
    }
    const auto self = shared_from_this();
    asio::post(
      runtimeOfRun->handlerExecutor(),
      [self, translated, resume, httpVersion, holdFrame]() mutable -> void
      {
        std::optional<http::ServerResponse> response;
        std::optional<::mcp::detail::AsyncScope::Lease> holdLease;
        bool stoppedFromInside = false;
        if (holdFrame)
        {
          // Frame-holding form: the stack frame covers the handler
          // invocation (a stop() from inside the handler excludes it),
          // and the frame's hold is transferred into the lease the
          // deferral keeps: it outlives the invocation, so cancel()
          // skips and stop() waits for the delivery (ruling D).
          std::optional<::mcp::detail::AsyncScope::Invocation> frame = self->shared_->handlerScope.tryEnter();
          if (frame.has_value())
          {
            const std::uint64_t stopJoinsBefore = self->shared_->stopJoinsDone.load();
            response = guardedHandlerCall(
              *self->shared_, self->options_, [self, translated, resume]() -> std::optional<http::ServerResponse> { return self->requestHandler_.call(translated, resume); });
            stoppedFromInside = self->shared_->stopJoinsDone.load() != stopJoinsBefore;
            holdLease = self->shared_->handlerScope.transferToLease(*frame);
          }
          else
          {
            response = detail::shuttingDownResponse();
          }
        }
        else
        {
          // Plain form: the stack-pinned Invocation frame covers the
          // handler call (it lives for the scope of this branch).
          const std::optional<::mcp::detail::AsyncScope::Invocation> frame = self->shared_->handlerScope.tryEnter();
          if (frame.has_value())
          {
            response = guardedHandlerCall(
              *self->shared_, self->options_, [self, translated, resume]() -> std::optional<http::ServerResponse> { return self->requestHandler_.call(translated, resume); });
          }
          else
          {
            response = detail::shuttingDownResponse();
          }
        }
        // Row G-79: pick up the settle record the authorization step
        // may have filled (frame-holding form only). Read here, on the
        // handler-executor thread right after the handler returned; the
        // hand-over to the strand below orders the read against the session
        // strand.
        std::shared_ptr<detail::DeferredSettleRecord> settleRecord;
        if (holdFrame && translated->deferredSettle != nullptr)
        {
          settleRecord = translated->deferredSettle;
        }
        handOff(self,
                [response = std::move(response), httpVersion, holdLease = std::move(holdLease), stoppedFromInside, settleRecord](TlsSession &session) mutable -> void
                {
                  if (response.has_value())
                  {
                    session.handlerActive_ = false;
                    session.sendResponse(httpVersion, std::move(*response));
                    return;
                  }
                  const bool serverSettleable = settleRecord != nullptr && settleRecord->serverSettleable && static_cast<bool>(settleRecord->settleResume);
                  if (session.cancelled_ && !serverSettleable && (!holdLease.has_value() || stoppedFromInside))
                  {
                    // Shutting down, and a plain deferral or one whose handler
                    // call stopped the runtime itself (that stop() returned
                    // without waiting for it): the wait was never established.
                    // Fail the request by closing it.
                    session.handlerActive_ = false;
                    beast::error_code ec;
                    beast::get_lowest_layer(session.stream_).socket().cancel(ec);
                    session.finish();
                    return;
                  }
                  // Deferred: a plain deferral ends the in-flight mark here;
                  // a frame-holding deferral keeps it (the delivery clears
                  // it) and moves the lease into the wait, on a cancelled
                  // session too: cancel() skipped under the handler call,
                  // and stop() waits for the answer it deferred. A cancelled
                  // server-settleable wait is settled by awaitDeferredResponse.
                  if (!holdLease.has_value())
                  {
                    session.handlerActive_ = false;
                  }
                  session.awaitDeferredResponse(httpVersion, std::move(holdLease), std::move(settleRecord));
                });
      });
    return std::nullopt;
  }

  /// The state of the run that accepted this session (ServerSharedState).
  std::shared_ptr<ServerSharedState> shared_;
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
  std::optional<SessionRegistry::Position> position_;
  SessionRequestHandler requestHandler_;
};
#endif

/// True when @p runtime is shut down and the calling thread is one of its own threads: a stop()
/// under way on that runtime waits until those threads are joined, so a call made on one of them
/// must not wait for that stop().
auto isThreadOfShutDownRuntime(const runtime::Runtime &runtime) noexcept -> bool
{
  return runtime.isShutdown() && runtime::RuntimeIoAccess::runningInOwnThread(runtime);
}

}  // namespace

struct HttpServerRuntime::Impl : public std::enable_shared_from_this<HttpServerRuntime::Impl>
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
    requestHandler_.call = std::move(handler);
    requestHandler_.holdsFrameAcrossDeferral = false;
  }

  auto setFrameHoldingDeferrableRequestHandler(http::HttpDeferrableRequestHandler handler) -> void
  {
    const std::scoped_lock lock(mutex_);
    requestHandler_.call = std::move(handler);
    requestHandler_.holdsFrameAcrossDeferral = true;
  }

  /// Installs (or clears) the runner-injected guarded hop for the deferred second pass.
  /// Setup-time injection: the runner owns the hook (it captures the transport guard),
  /// the transport only invokes it. An empty hook makes the delivery path run the
  /// continuation inline as before. A run uses the hop installed when it started.
  auto setGuardedSecondPassHop(std::function<void(std::function<void()>)> hop) -> void
  {
    const std::scoped_lock lock(mutex_);
    secondPassHop_ = std::move(hop);
  }

  /// The effective runtime the running server's Asio operations hang off
  /// (resolved at start): empty before start(). The runner reads it to post
  /// notification handler execution to the handlerExecutor() its sessions use.
  auto effectiveRuntime() const -> std::shared_ptr<runtime::Runtime>
  {
    const std::scoped_lock lock(lifecycleMutex_);
    return runtime_;
  }

  /// Starts a run. A stop() in progress still uses the state a run replaces: start() waits
  /// until that stop() has returned, and throws std::logic_error instead when it is called from
  /// inside the work that stop() waits for (calledFromWorkLocked()) or by that stop() itself,
  /// and std::runtime_error once the runtime is shut down when it is called on one of the
  /// runtime's own threads or inside its shutdown() (awaitStopInProgress()).
  auto start() -> void
  {
    for (;;)
    {
      std::shared_ptr<runtime::Runtime> runtimeOfStop;
      {
        const std::scoped_lock lifecycleLock(lifecycleMutex_);
        if (running_.load())
        {
          return;
        }
        if (stopWork_.isCurrentThreadActive())
        {
          throw std::logic_error("HttpServerRuntime::start() called by a stop() in progress");
        }
        // A frame of stopWork_ is only taken under lifecycleMutex_: none is added meanwhile.
        const bool stopInProgress = !stopWork_.join(std::chrono::milliseconds {0});
        if (stopInProgress && calledFromWorkLocked())
        {
          throw std::logic_error("HttpServerRuntime::start() called from inside the work of a stop() in progress");
        }
        if (!stopInProgress)
        {
          startLocked();
          return;
        }
        runtimeOfStop = runtime_;
      }
      if (!awaitStopInProgress(runtimeOfStop.get()))
      {
        throw std::runtime_error("The runtime of the HTTP server is shut down.");
      }
    }
  }

  /// How often a wait for the handler scope or for a stop() in progress checks whether the
  /// runtime was shut down.
  static constexpr std::chrono::milliseconds kShutdownCheckInterval {50};

  /// Waits until the stop() in progress has returned. Once @p runtimeOfStop, the runtime of the
  /// run that stop() ends, is shut down, that stop() waits until the runtime's threads are joined
  /// and until the delivery of the runtime's shutdown has ended (endOnShutDownRuntime()): a call
  /// on one of those threads, or on a thread inside that runtime's shutdown() - a server whose
  /// last reference the shutdown lets go of is destroyed there - stops waiting and returns false.
  [[nodiscard]] auto awaitStopInProgress(const runtime::Runtime *runtimeOfStop) noexcept -> bool
  {
    for (bool returned = stopWork_.join(std::chrono::milliseconds {0}); !returned; returned = stopWork_.join(kShutdownCheckInterval))
    {
      if (runtimeOfStop != nullptr && (isThreadOfShutDownRuntime(*runtimeOfStop) || runtime::RuntimeIoAccess::runningInShutdown(*runtimeOfStop)))
      {
        return false;
      }
    }
    return true;
  }

  /// Under lifecycleMutex_, with no run and no stop() in progress: binds the listening socket
  /// and arms the accept chain.
  auto startLocked() -> void
  {
    // Destroy the previous acceptor and accept strand before creating the new
    // ones: an Asio object must not outlive the executor it runs on.
    acceptor_.reset();
    acceptStrand_.reset();

    try
    {
      // The runtime every Asio operation hangs off: the application's, else
      // the process default. Resolving it here, not in the constructor, keeps
      // a failed start from leaving a half-built server behind.
      std::shared_ptr<runtime::Runtime> chosen = options_.runtime ? options_.runtime : runtime::Runtime::shared();
      if (chosen->isShutdown())
      {
        throw std::runtime_error("The runtime of the HTTP server is shut down.");
      }

      const asio::any_io_executor ioExecutor = chosen->ioExecutor();
      acceptStrand_.emplace(asio::make_strand(ioExecutor));
      acceptor_.emplace(ioExecutor);

      beast::error_code error;
      acceptor_->open(tcp::v4(), error);
      if (error)
      {
        throw std::runtime_error("HTTP server failed to open listen socket.");
      }

      // Allow rebinding to the same port after the server stops. Windows' SO_REUSEADDR
      // would additionally let a second listener bind a port that is already in use, which
      // this runtime must not allow; SO_EXCLUSIVEADDRUSE is the platform equivalent of
      // POSIX SO_REUSEADDR (rebind across TIME_WAIT, exclusive while bound). Asio has no
      // option for it, so it goes through the native handle. A failure is not fatal, as
      // on POSIX the option is best-effort.
#if defined(_WIN32)
      {
        int const exclusiveAddressUse = 1;
        static_cast<void>(::setsockopt(static_cast<SOCKET>(acceptor_->native_handle()),
                                       SOL_SOCKET,
                                       SO_EXCLUSIVEADDRUSE,
                                       reinterpret_cast<const char *>(&exclusiveAddressUse),
                                       static_cast<int>(sizeof(exclusiveAddressUse))));
      }
#else
      acceptor_->set_option(asio::socket_base::reuse_address(true), error);
      if (error)
      {
        // Proceed — some platforms may not support this option, but the server still functions.
      }
#endif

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
      tlsContext_ = std::move(tlsContext);

      // The state of this run: a session holds the one of the run that accepted it, so one of
      // an earlier run never enters this run's handler scope. A session runs with the server's
      // options without the runtime, which the state holds for it (ServerSharedState::runtime).
      HttpServerOptions sessionOptions = options_;
      sessionOptions.runtime.reset();
      std::function<void(std::function<void()>)> secondPassHop;
      {
        const std::scoped_lock lock(mutex_);
        secondPassHop = secondPassHop_;
      }
      shared_ = std::make_shared<ServerSharedState>(chosen, std::move(sessionOptions), std::move(secondPassHop));
      runtime_ = std::move(chosen);

      closing_.store(false);
      running_.store(true);

      // Arm the accept chain. Its completions run on the accept strand over
      // the runtime's executor; no thread of this runtime is created. A
      // completion of an earlier run that comes later finds another generation.
      ++acceptGeneration_;
      doAccept();
    }
    catch (...)
    {
      running_.store(false);
      localPort_.store(0);
      if (acceptor_)
      {
        beast::error_code closeError;
        acceptor_->close(closeError);
      }
      tlsContext_.reset();
      acceptor_.reset();
      acceptStrand_.reset();
      throw;
    }
  }

  /// Ends the run, or waits until the stop() that ends it has finished. A stop() that finds
  /// another one under way waits until that one has returned, so it returns with the same
  /// guarantees - unless it is called from inside the work that stop() waits for
  /// (calledFromWorkLocked()), or on one of the runtime's own threads or inside its shutdown()
  /// once the runtime is shut down (awaitStopInProgress()): such a call returns without waiting
  /// for it.
  auto stop() noexcept -> void
  {
    bool calledFromWork = false;
    std::shared_ptr<runtime::Runtime> runtimeOfStop;
    {
      const std::optional<::mcp::detail::AsyncScope::Invocation> stopping = beginStop(calledFromWork, runtimeOfStop);
      if (stopping.has_value())
      {
        endRun();
        return;
      }
    }
    if (!calledFromWork)
    {
      static_cast<void>(awaitStopInProgress(runtimeOfStop.get()));
    }
  }

  /// Under lifecycleMutex_: whether the calling thread runs work a stop() in progress waits for,
  /// or that it may need. That is a request handler or deferred continuation of this runtime
  /// (a frame of the handler scope, also while the report of what it threw runs), whose
  /// answer the stop() waits for, or an I/O thread of its runtime, which delivers the answers
  /// the stop() waits for.
  [[nodiscard]] auto calledFromWorkLocked() const noexcept -> bool { return holdsHandlerFrameLocked() || runsOnIoThreadLocked(); }

  [[nodiscard]] auto holdsHandlerFrameLocked() const noexcept -> bool { return shared_ != nullptr && shared_->handlerScope.isCurrentThreadActive(); }

  [[nodiscard]] auto runsOnIoThreadLocked() const noexcept -> bool { return runtime_ != nullptr && runtime::RuntimeIoAccess::runningInIoThread(*runtime_); }

  [[nodiscard]] auto runsOnThreadOfShutDownRuntime() const noexcept -> bool
  {
    const std::scoped_lock lock(lifecycleMutex_);
    return runtime_ != nullptr && isThreadOfShutDownRuntime(*runtime_);
  }

  [[nodiscard]] auto holdsHandlerFrame() const noexcept -> bool
  {
    const std::scoped_lock lock(lifecycleMutex_);
    return holdsHandlerFrameLocked();
  }

  [[nodiscard]] auto runsOnIoThread() const noexcept -> bool
  {
    const std::scoped_lock lock(lifecycleMutex_);
    return runsOnIoThreadLocked();
  }

  /// Under lifecycleMutex_: the first stop() after start() ends the run; it gets a frame of
  /// stopWork_ and holds it until it returns. Any other call gets none and learns whether it is
  /// made from inside the work a stop() in progress waits for, and the runtime of the run a stop()
  /// in progress ends (@p runtimeOfStop).
  auto beginStop(bool &calledFromWork, std::shared_ptr<runtime::Runtime> &runtimeOfStop) -> std::optional<::mcp::detail::AsyncScope::Invocation>
  {
    const std::scoped_lock lock(lifecycleMutex_);
    if (!running_.load())
    {
      calledFromWork = calledFromWorkLocked();
      runtimeOfStop = runtime_;
      return std::nullopt;
    }
    running_.store(false);

    // No new session is accepted: the acceptor is closed here, on the calling thread, which
    // releases the port at once and needs no thread of the runtime - also when the runtime is
    // shut down and runs nothing any more. lifecycleMutex_ serializes the close with the accept
    // chain; a pending accept observes operation_aborted, and a connection accepted before
    // finds the run closing and is dropped.
    closing_.store(true);
    if (acceptor_)
    {
      beast::error_code ec;
      acceptor_->close(ec);
    }

    // Cancel every live session. Each cancel() is dispatched onto that
    // session's strand, serialized with the session's handlers; the aborted
    // operations finish the sessions, which unregister themselves from the
    // run's registry. Sessions that end after this returns touch only the
    // state of their run, which outlives them.
    shared_->registry->cancelAll();
    return stopWork_.tryEnter();
  }

  /// The waits of the stop() that ended the run. lifecycleMutex_ is not held: a leaf mutex for
  /// the start/stop transition, never held across these waits. shared_ and runtime_ stay the
  /// run's meanwhile: a start() waits until this stop() has returned.
  auto endRun() noexcept -> void
  {
    // Wait for the running request-handler frames and deferrals (ruling D):
    // join() excludes stack frames on the calling thread, so stop() called
    // from within a handler does not self-join - and a frame-holding
    // invocation covers its handler with a frame too, so a stop() called from
    // inside it returns as well (the hold it transferred to a lease is waited
    // for like any other). SDK operations are cancellable, so the wait is
    // bounded. No thread is joined and no fixed duration is waited. Once the
    // runtime is shut down, before or during this wait, the run ends as
    // endOnShutDownRuntime() describes.
    shared_->handlerScope.close();
    bool joined = shared_->handlerScope.join(std::chrono::milliseconds {0});
    while (!joined && !runtime_->isShutdown())
    {
      joined = shared_->handlerScope.join(kShutdownCheckInterval);
    }
    if (runtime_->isShutdown())
    {
      endOnShutDownRuntime(joined);
    }
    shared_->stopJoinsDone.fetch_add(1U);
  }

  /// The end of a run whose runtime is shut down: nothing runs on its strands any more, so no
  /// deferred answer is delivered, the hold its wait keeps is never released, and no connection
  /// ends by itself. Waits until the shutdown has joined the runtime's threads -
  /// Runtime::shutdown() is idempotent and, called from a thread that is not one of the
  /// runtime's, returns once they are joined - so none of them still runs a session's handler or
  /// is on its way to one; called on one of those threads it joins none. A stop() that waits for
  /// this one on one of those threads therefore returns without waiting (awaitStopInProgress()).
  /// Then shuts every live connection down, so each peer sees its request end without an
  /// answer - where no other thread can still run one of them (connectionsEndHere()) - and waits
  /// only for the calls of application code that still run (ServerSharedState::applicationCalls)
  /// instead of the holds, unless @p handlerScopeJoined. The connections stay in the context
  /// they run on, and go with it - with the runtime once it goes: the shutdown ended their hold
  /// on it (ServerSharedState::runtime).
  auto endOnShutDownRuntime(bool handlerScopeJoined) noexcept -> void
  {
    runtime_->shutdown();
    if (connectionsEndHere())
    {
      try
      {
        shared_->registry->abandonAll();
      }
      catch (...)
      {
        // An allocation failed: the connections stay open until their peers give up.
        reportCurrentException(options_.errorReporter, "HttpServerRuntime");
      }
    }
    if (!handlerScopeJoined)
    {
      shared_->applicationCalls.join();
    }
  }

  /// Whether the stop() that ends a run on a shut-down runtime may shut the run's connections
  /// down on its own thread (Session::abandon()): only where no other thread can be inside a
  /// handler of one of them, which may close the same socket - beast's timeout closes it on the
  /// connection's strand - or reuse its descriptor. Once the runtime is shut down no strand is
  /// started any more, but one that ran at that moment runs the handlers it took on to their
  /// end. No other thread runs the connections
  /// - of a runtime with threads, when the stop() is not made on one of them: the shutdown has
  ///   joined every one of them;
  /// - of a manual runtime, when the stop() is made from inside its poll(): only the thread that
  ///   drives it runs them.
  /// Any other connection is left to the context it runs on: an adopted runtime's to the
  /// application's threads, which its shutdown does not join; the others to their runtime, whose
  /// other threads end their handlers on their own or which another thread may drive. They go
  /// with that context.
  [[nodiscard]] auto connectionsEndHere() const noexcept -> bool
  {
    if (!shared_->connectionsOnOwnThreads.load())
    {
      return false;
    }
    const bool onOwnThread = runtime::RuntimeIoAccess::runningInOwnThread(*runtime_);
    return runtime_->isManual() ? onOwnThread : !onOwnThread;
  }

  [[nodiscard]] auto isRunning() const noexcept -> bool { return running_.load(); }

  [[nodiscard]] auto localPort() const noexcept -> std::uint16_t { return localPort_.load(); }

  /// Under lifecycleMutex_: arms the next accept of the current run.
  auto doAccept() -> void
  {
    // The accept chain runs on the persistent control strand: in Asio the
    // executor argument selects the peer socket's executor (the runtime's I/O
    // executor, so sessions stay concurrent), while the completion handler is
    // bound to the strand, which serializes the completions of the chain. The
    // completion holds this state weakly: the one a stop() leaves queued (the
    // aborted accept) keeps neither the state nor its runtime alive.
    acceptor_->async_accept(runtime_->ioExecutor(),
                            asio::bind_executor(*acceptStrand_,
                                                [weakSelf = weak_from_this(), generation = acceptGeneration_](beast::error_code ec, tcp::socket socket)
                                                {
                                                  if (const std::shared_ptr<Impl> self = weakSelf.lock())
                                                  {
                                                    self->onAccepted(generation, ec, std::move(socket));
                                                  }
                                                }));
  }

  /// Completion of an accept of the run @p generation; runs on the accept strand.
  auto onAccepted(std::uint64_t generation, beast::error_code ec, tcp::socket socket) -> void
  {
    if (ec == asio::error::operation_aborted)
    {
      // acceptor.close() was called during stop — stop accepting
      return;
    }

    const std::scoped_lock lock(lifecycleMutex_);
    if (generation != acceptGeneration_ || closing_.load())
    {
      // stop() is in progress or the run ended: drop the connection and do not re-arm.
      dropConnection(socket);
      return;
    }
    if (ec)
    {
      // Transient error — retry the accept chain.
      doAccept();
      return;
    }

    // Connection admission check — use single atomic increment to avoid
    // the load-then-add gap (counter decremented by session finish on
    // arbitrary threads outside the accept strand).
    const std::size_t currentCount = shared_->activeConnections.fetch_add(1);
    if (currentCount >= options_.limits.maxConnections)
    {
      shared_->activeConnections.fetch_sub(1);
      dropConnection(socket);
      doAccept();
      return;
    }

    // Snapshot the handler under mutex for thread safety
    SessionRequestHandler handler;
    {
      const std::scoped_lock lock(mutex_);
      handler = requestHandler_;
    }

    // The connections of a run run where its accept chain runs.
    shared_->connectionsOnOwnThreads.store(runtime::RuntimeIoAccess::runningInOwnThread(*runtime_));
    if (options_.tls.has_value())
    {
#if MCP_SDK_ENABLE_TLS
      auto session = std::make_shared<TlsSession>(shared_, std::move(socket), tlsContext_, handler);
      session->setRegistryPosition(shared_->registry->registerSession(session));
      session->start();
#else
      // TLS configured but SDK built without TLS — reject and release the admission slot.
      shared_->activeConnections.fetch_sub(1);
      dropConnection(socket);
#endif
    }
    else
    {
      auto session = std::make_shared<PlainSession>(shared_, std::move(socket), handler);
      session->setRegistryPosition(shared_->registry->registerSession(session));
      session->start();
    }

    doAccept();  // Accept the next connection
  }

  static auto dropConnection(tcp::socket &socket) noexcept -> void
  {
    beast::error_code closeEc;
    socket.cancel(closeEc);
    socket.shutdown(tcp::socket::shutdown_both, closeEc);
    socket.close(closeEc);
  }

  HttpServerOptions options_;
  SessionRequestHandler requestHandler_;
  /// The state of the current or last run (ServerSharedState); null before the first start().
  /// Replaced by each start(). Guarded by lifecycleMutex_; a stop() that ends the run reads it
  /// without, as no start() replaces it before that stop() returned.
  std::shared_ptr<ServerSharedState> shared_;
  /// The runtime of the current or last run, which every Asio operation of it hangs off. The
  /// server holds it until it is destroyed or started again (ServerSharedState::runtime).
  /// Guarded like shared_.
  std::shared_ptr<runtime::Runtime> runtime_;
  std::atomic<bool> running_ {false};
  std::atomic<bool> closing_ {false};
  /// Guards the start/stop transition and, with it, the acceptor, the accept strand and the
  /// accept chain (onAccepted(), doAccept()). A leaf lock taken before the session registry's
  /// mutex: no user code runs under it and nothing waits under it.
  mutable std::mutex lifecycleMutex_;
  /// The stop() that ends a run holds a frame of it until it returns; a stop() that finds the
  /// run ended waits for that frame.
  ::mcp::detail::AsyncScope stopWork_;
  /// Guards the request handler and the second-pass hop the next run takes.
  mutable std::mutex mutex_;
  std::function<void(std::function<void()>)> secondPassHop_;
  /// The run the accept chain serves: a completion of an earlier run finds another one.
  /// Guarded by lifecycleMutex_.
  std::uint64_t acceptGeneration_ = 0U;
  // Control strand for the accept chain, engaged in start() once the runtime is
  // known. A default-constructed strand<any_io_executor> holds an empty executor
  // (throws asio::bad_executor), and the strand object must not outlive the
  // executor it runs on — hence optional + explicit reset ordering in start().
  // Guarded by lifecycleMutex_, like the acceptor.
  std::optional<asio::strand<asio::any_io_executor>> acceptStrand_;
  std::optional<tcp::acceptor> acceptor_;
#if MCP_SDK_ENABLE_TLS
  std::shared_ptr<ssl::context> tlsContext_;
#endif
  std::atomic<std::uint16_t> localPort_ {0};
};

HttpServerRuntime::HttpServerRuntime(HttpServerOptions options)
  : impl_(std::make_shared<Impl>(std::move(options)))
{
}

HttpServerRuntime::~HttpServerRuntime()
{
  if (impl_)
  {
    impl_->stop();
  }
}

HttpServerRuntime::HttpServerRuntime(HttpServerRuntime &&other) noexcept = default;

auto HttpServerRuntime::operator=(HttpServerRuntime &&other) noexcept -> HttpServerRuntime &
{
  if (this != &other)
  {
    // Stop the replaced runtime before taking over its server. The state the
    // live sessions share outlives this call while they still hold it; they
    // then finish their teardown on their own.
    if (impl_)
    {
      impl_->stop();
    }

    impl_ = std::move(other.impl_);
  }

  return *this;
}

auto HttpServerRuntime::setRequestHandler(HttpRequestHandler handler) -> void
{
  if (!impl_)
  {
    throw std::logic_error("HttpServerRuntime::setRequestHandler() called on a moved-from runtime");
  }

  impl_->setRequestHandler(std::move(handler));
}

auto HttpServerRuntime::setDeferrableRequestHandler(HttpDeferrableRequestHandler handler) -> void
{
  if (!impl_)
  {
    throw std::logic_error("HttpServerRuntime::setDeferrableRequestHandler() called on a moved-from runtime");
  }

  impl_->setDeferrableRequestHandler(std::move(handler));
}

auto HttpServerRuntime::setFrameHoldingDeferrableRequestHandler(HttpDeferrableRequestHandler handler) -> void
{
  if (!impl_)
  {
    throw std::logic_error("HttpServerRuntime::setFrameHoldingDeferrableRequestHandler() called on a moved-from runtime");
  }

  impl_->setFrameHoldingDeferrableRequestHandler(std::move(handler));
}

auto HttpServerRuntime::setGuardedSecondPassHop(std::function<void(std::function<void()>)> hop) -> void
{
  if (!impl_)
  {
    throw std::logic_error("HttpServerRuntime::setGuardedSecondPassHop() called on a moved-from runtime");
  }

  impl_->setGuardedSecondPassHop(std::move(hop));
}

auto HttpServerRuntime::start() -> void
{
  if (!impl_)
  {
    throw std::logic_error("HttpServerRuntime::start() called on a moved-from runtime");
  }

  impl_->start();
}

auto HttpServerRuntime::stop() noexcept -> void
{
  // The state, not this object, for the whole call: a handler this call waits for may destroy
  // this runtime meanwhile.
  if (const std::shared_ptr<Impl> impl = impl_; impl != nullptr)
  {
    impl->stop();
  }
}

auto HttpServerRuntime::isRunning() const noexcept -> bool
{
  return impl_ && impl_->isRunning();
}

auto HttpServerRuntime::localPort() const noexcept -> std::uint16_t
{
  return impl_ ? impl_->localPort() : std::uint16_t {0};
}

auto HttpServerRuntime::effectiveRuntime() const -> std::shared_ptr<runtime::Runtime>
{
  return impl_ ? impl_->effectiveRuntime() : nullptr;
}

auto HttpServerRuntimeAccess::holdsHandlerFrame(const HttpServerRuntime &runtime) noexcept -> bool
{
  return runtime.impl_ != nullptr && runtime.impl_->holdsHandlerFrame();
}

auto HttpServerRuntimeAccess::runsOnIoThread(const HttpServerRuntime &runtime) noexcept -> bool
{
  return runtime.impl_ != nullptr && runtime.impl_->runsOnIoThread();
}

auto HttpServerRuntimeAccess::runsOnThreadOfShutDownRuntime(const HttpServerRuntime &runtime) noexcept -> bool
{
  return runtime.impl_ != nullptr && runtime.impl_->runsOnThreadOfShutDownRuntime();
}

}  // namespace mcp::transport::http

// NOLINTEND(misc-include-cleaner, llvm-prefer-static-over-anonymous-namespace, readability-identifier-naming,
// cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, bugprone-unused-return-value, cert-err33-c, hicpp-signed-bitwise,
// google-runtime-int, modernize-use-trailing-return-type, readability-implicit-bool-conversion, performance-no-automatic-move,
// bugprone-empty-catch, cppcoreguidelines-pro-bounds-array-to-pointer-decay, hicpp-no-array-decay, modernize-return-braced-init-list)
