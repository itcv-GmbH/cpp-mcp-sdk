#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/server/streamable_http_runner.hpp"

#include <boost/asio/post.hpp>

#include "mcp/detail/async_scope.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/server/server.hpp"
#include "mcp/server/server_factory.hpp"
#include "mcp/server/streamable_http_server_runner_options.hpp"
#include "mcp/server/subscription.hpp"
#include "mcp/server/subscription_registry.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/http_server_runtime.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
#include "mcp/transport/http/session_admission.hpp"
#include "mcp/transport/http/session_directory.hpp"
#include "mcp/transport/http/streamable_http_server.hpp"
#include "mcp/transport/http/streamable_request_result.hpp"
#include "server/server_core.hpp"

namespace
{

constexpr std::string_view kName = "StreamableHttpServerRunner";  // NOLINT(llvm-prefer-static-over-anonymous-namespace)

constexpr std::size_t kDefaultSharedCompletionWorkerCount = 4;
constexpr std::size_t kSessionStopWorkerCount = 2;
namespace detail
{

// No-op helper for suppressing exceptions in destructors
inline auto suppressException() noexcept -> void {}  // NOLINT(llvm-prefer-static-over-anonymous-namespace)

}  // namespace detail

}  // namespace

namespace mcp::server
{

/// The runner's transport as seen by callbacks that may outlive the runner:
/// subscription sinks and completions held by a subscription registry, and
/// outbound senders of servers that detached work (task threads) keeps
/// alive. close() waits for calls in progress; later calls do nothing.
class TransportHandle
{
public:
  explicit TransportHandle(transport::http::StreamableHttpServer &server)
    : server_(&server)
  {
  }

  /// Calls @p function with the transport; false once closed.
  template<typename Function>
  auto use(Function &&function) -> bool
  {
    const auto invocation = scope_.tryEnter();
    if (!invocation.has_value())
    {
      return false;
    }
    return std::forward<Function>(function)(*server_);
  }

  [[nodiscard]] auto createChildScope() -> ::mcp::detail::AsyncScope { return scope_.createChild(); }

  auto close() -> void
  {
    scope_.close();
    scope_.join();
  }

private:
  ::mcp::detail::AsyncScope scope_;
  transport::http::StreamableHttpServer *server_;
};

/// Per-session outbound gate layered over the runner's TransportHandle.
/// Closing it waits for any in-flight enqueue from this session's server and
/// drops every later one, even if the session id is later reused.
class SessionOutboundGate
{
public:
  explicit SessionOutboundGate(std::shared_ptr<TransportHandle> transport)
    : scope_(transport != nullptr ? transport->createChildScope() : ::mcp::detail::AsyncScope {})
    , transport_(std::move(transport))
  {
    if (transport_ == nullptr)
    {
      scope_.close();
    }
  }

  template<typename Function>
  auto use(Function &&function) -> bool
  {
    const auto invocation = scope_.tryEnter();
    if (!invocation.has_value() || transport_ == nullptr)
    {
      return false;
    }
    return transport_->use(std::forward<Function>(function));
  }

  auto close() -> void
  {
    scope_.close();
    scope_.join();
  }

private:
  ::mcp::detail::AsyncScope scope_;
  std::shared_ptr<TransportHandle> transport_;
};

/// The runner's session state machine (plan 6.8, HSV): one entry per
/// session, Creating -> Active -> Closing -> (removed from the registry).
/// This is the registry the transport reaches through SessionDirectory; it
/// also owns the single-server and stateless instances, the start() spare,
/// and the stateless single-flight reservation.
///
/// Its mutex is a leaf: never held across user code, completions, executor
/// posts or waits, and never seen by the transport — the runner mutates the
/// registry first, then posts to the transport (mutate-then-post).
struct SessionRegistry final : public transport::http::SessionDirectory
{
  enum class State : std::uint8_t
  {
    kCreating,
    kActive,
    kClosing,
  };

  struct Session
  {
    std::string id;
    /// Guarded by SessionRegistry::mutex.
    State state = State::kCreating;
    /// Tracks the admitted requests: a session with any request in flight is
    /// protected from eviction and idle expiry, and removes itself once the
    /// scope empties.
    ::mcp::detail::AsyncScope scope;
    std::shared_ptr<Server> server;
    std::shared_ptr<SessionOutboundGate> outboundGate;
    /// Set at admission and at completion; read under SessionRegistry::mutex.
    std::atomic<std::chrono::steady_clock::time_point> lastActivity {};
    /// Mirrors the scope's active count (admitted requests in flight) for
    /// the lock-free emptiness check of eviction and idle expiry.
    std::atomic<std::size_t> inFlight {0};
  };

  explicit SessionRegistry(std::optional<std::chrono::milliseconds> idleTimeoutIn, std::optional<std::size_t> maxCountIn)
    : idleTimeout(idleTimeoutIn)
    , maxCount(maxCountIn)
  {
  }

  /// Admits one request of a session (SessionDirectory): the request keeps
  /// the session's scope occupied until its admission is dropped, and marks
  /// the session in flight. A session that is gone, closing or stopped
  /// refuses the request. The scope's own counter lock is taken under the
  /// registry mutex; an AsyncScope never takes the registry mutex (its
  /// onEmpty callbacks run outside their own lock), so the nesting cannot
  /// cycle.
  auto admit(std::string_view sessionId) -> std::optional<transport::http::SessionAdmission> override
  {
    const std::scoped_lock lock(mutex);
    const auto it = sessions.find(std::string(sessionId));
    if (it == sessions.end() || it->second->state == State::kClosing)
    {
      return std::nullopt;
    }

    const std::shared_ptr<Session> session = it->second;
    auto lease = session->scope.tryAcquire();
    if (!lease.has_value())
    {
      return std::nullopt;
    }

    session->inFlight.fetch_add(1);
    session->lastActivity.store(std::chrono::steady_clock::now());
    return transport::http::SessionAdmission(std::move(*lease),
                                             [session]() -> void
                                             {
                                               session->inFlight.fetch_sub(1);
                                               session->lastActivity.store(std::chrono::steady_clock::now());
                                             });
  }

  std::mutex mutex;
  /// Signals the publication (or the failure) of the stateless server creation.
  std::condition_variable statelessPublished;
  std::unordered_map<std::string, std::shared_ptr<Session>> sessions;
  std::shared_ptr<Server> singleServer;
  std::shared_ptr<Server> statelessServer;
  /// Reserved by the thread creating the stateless server (single-flight).
  bool statelessCreating = false;
  /// Requests deferred while the stateless server is being created
  /// (single-flight; ruling 5 of the request-path reshape): each re-enters its
  /// request's dispatch when the publication is decided, so the request path
  /// never waits on the publication condition variable. Guarded by mutex; the
  /// creator consumes them. The re-entries run on the creator's thread while
  /// the runner is alive (the publication is decided inside the creator's
  /// handler), so their captures stay valid.
  std::vector<std::function<void()>> statelessReentries;
  /// The server start() built to run the start validators before binding.
  /// The first server a request needs is this one, so a runner creates no
  /// more servers than before.
  std::shared_ptr<Server> spareServer;
  /// Set when stop() takes its snapshot of the servers in
  /// cancelTasksThenStopOutboundRequestsOfAllServers(); cleared by start().
  /// A server published while it is set gets the same treatment right after
  /// its publication, so no server misses it.
  bool serversStopping = false;
  const std::optional<std::chrono::milliseconds> idleTimeout;
  const std::optional<std::size_t> maxCount;
};

/// Offloads Server::stop() of closing sessions off the HTTP I/O threads (the
/// session-stop pool) and shuts the pool down at runner stop. Shared: the
/// registry's onEmpty callbacks can schedule a stop after the runner is gone.
struct ServerStopScheduler
{
  auto schedule(std::shared_ptr<Server> server) -> void
  {
    if (!server)
    {
      return;
    }

    bool runInline = false;
    {
      const std::scoped_lock lock(mutex);
      if (shutDown)
      {
        runInline = true;
      }
      else
      {
        if (!pool)
        {
          pool = std::make_unique<boost::asio::thread_pool>(kSessionStopWorkerCount);
        }
        boost::asio::post(*pool,
                          [server = std::move(server)]() mutable -> void
                          {
                            try
                            {
                              server->stop();
                            }
                            catch (...)
                            {
                              ::detail::suppressException();
                            }
                          });
        return;
      }
    }

    if (runInline)
    {
      try
      {
        server->stop();
      }
      catch (...)
      {
        ::detail::suppressException();
      }
    }
  }

  auto markShutDown() -> void
  {
    const std::scoped_lock lock(mutex);
    shutDown = true;
  }

  auto rearm() -> void
  {
    const std::scoped_lock lock(mutex);
    shutDown = false;
  }

  auto joinIfStarted() -> void
  {
    std::unique_ptr<boost::asio::thread_pool> poolToJoin;
    {
      const std::scoped_lock lock(mutex);
      poolToJoin = std::move(pool);
    }
    if (poolToJoin)
    {
      poolToJoin->join();
    }
  }

  std::mutex mutex;
  bool shutDown = false;
  std::unique_ptr<boost::asio::thread_pool> pool;
};

/// Subscriptions: pushes subscription-stream messages through the transport's
/// request-scoped SSE stream. The transport writes the acknowledgment (from
/// preResponseMessages) under its own lock when creating the stream, so any
/// push that follows is ordered after the ack; a failed push means the stream
/// is gone (client disconnect, termination, or a reader too slow for the
/// stream's buffer), which the registry treats as cancellation.
class StreamBackedSubscriptionSink final : public SubscriptionSink
{
public:
  StreamBackedSubscriptionSink(std::shared_ptr<TransportHandle> transport, std::string streamId)
    : transport_(std::move(transport))
    , streamId_(std::move(streamId))
  {
  }

  auto write(const jsonrpc::Message &message) -> bool override
  {
    return transport_->use([this, &message](transport::http::StreamableHttpServer &server) -> bool { return server.enqueueServerMessageToStream(streamId_, message); });
  }

private:
  std::shared_ptr<TransportHandle> transport_;
  std::string streamId_;
};

struct StreamableHttpServerRunner::Impl
{
  /// Passes the runner's runtime down to the transport unless the transport
  /// already carries one. When no runtime is given anywhere, workerThreadCount
  /// (if set) creates a private runtime with that many I/O threads.
  static auto wireRunnerRuntime(StreamableHttpServerRunnerOptions options) -> StreamableHttpServerRunnerOptions
  {
    if (!options.transportOptions.http.runtime && options.runtime)
    {
      options.transportOptions.http.runtime = options.runtime;
    }
    if (!options.transportOptions.http.runtime && options.transportOptions.http.workerThreadCount > 0)
    {
      runtime::RuntimeOptions runtimeOptions;
      runtimeOptions.ioThreads = options.transportOptions.http.workerThreadCount;
      options.transportOptions.http.runtime = runtime::Runtime::create(runtimeOptions);
    }
    return options;
  }

  explicit Impl(ServerFactory serverFactoryIn, StreamableHttpServerRunnerOptions optionsIn)
    : serverFactory(std::move(serverFactoryIn))
    , options(wireRunnerRuntime(std::move(optionsIn)))
    , streamableServer(options.transportOptions)
    , runtime(options.transportOptions.http)
  {
    sessionRegistry = std::make_shared<SessionRegistry>(options.idleSessionTimeout, options.maxSessionCount);
    streamableServer.setSessionDirectory(sessionRegistry);

    for (const transport::http::HttpRoute &route : options.routes)
    {
      streamableServer.addRoute(route);
    }

    // Set up shared thread pools for all per-session Routers.
    // When the user provides pools, use those; otherwise create defaults.
    if (options.sharedCompletionPool)
    {
      completionPool = options.sharedCompletionPool;
    }
    else
    {
      // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
      completionPool = std::make_shared<boost::asio::thread_pool>(kDefaultSharedCompletionWorkerCount);
    }
  }

  // Callbacks that servers or registries keep (sinks, outbound senders) may
  // run after the runner is gone; they reach the transport through the
  // handle, which is closed before the transport is destroyed.
  ~Impl() { transportHandle->close(); }

  Impl(const Impl &) = delete;
  Impl(Impl &&) = delete;
  auto operator=(const Impl &) -> Impl & = delete;
  auto operator=(Impl &&) -> Impl & = delete;

  ServerFactory serverFactory;
  StreamableHttpServerRunnerOptions options;
  transport::http::StreamableHttpServer streamableServer;
  transport::http::HttpServerRuntime runtime;
  std::shared_ptr<TransportHandle> transportHandle = std::make_shared<TransportHandle>(streamableServer);
  std::atomic<bool> running {false};

  // The runner's session registry (plan 6.8, HSV): the state machine of every
  // session, the single-server and stateless instances, the start() spare, and
  // the stateless single-flight reservation. Attached to the transport as its
  // SessionDirectory. Shared: the registry's onEmpty callbacks that remove a
  // Closing session can run after the runner is gone.
  std::shared_ptr<SessionRegistry> sessionRegistry;

  // Subscriptions: listen streams whose transport stream has not been created
  // yet (streamId -> owning subscription registry + listen request id). The
  // transport invokes the stream-opened handler once the stream exists and
  // the acknowledgment is queued; idle entries activate immediately under the
  // transport lock (no sink I/O), and entries with pre-buffered notifications
  // drain asynchronously on completionPool.
  mutable std::mutex pendingActivationMutex;
  std::unordered_map<std::string, std::pair<std::weak_ptr<SubscriptionRegistry>, jsonrpc::RequestId>> pendingActivations;

  // Shared thread pools — O(1) thread count regardless of session count
  std::shared_ptr<boost::asio::thread_pool> completionPool;

  // Offloads Server::stop() of closing sessions off the HTTP I/O threads so
  // joining a session's task workers never stalls unrelated sessions; joined
  // during stopAllServers() before transport teardown. Shared: the registry's
  // onEmpty callbacks can schedule a stop after the runner is gone.
  std::shared_ptr<ServerStopScheduler> stopScheduler = std::make_shared<ServerStopScheduler>();

  /// Closes an active session of the registry: an accepted DELETE, or a 404
  /// for a session the transport no longer serves. The session stops
  /// accepting requests, its transport state goes, and its server stops once
  /// the scope empties. A session that is gone, closing or unknown: nothing
  /// to do.
  auto closeSession(const std::string &sessionId) -> void
  {
    std::shared_ptr<SessionRegistry::Session> session;
    {
      const std::scoped_lock lock(sessionRegistry->mutex);
      const auto it = sessionRegistry->sessions.find(sessionId);
      if (it == sessionRegistry->sessions.end())
      {
        return;
      }
      session = it->second;
      if (session->state != SessionRegistry::State::kActive)
      {
        return;
      }
      session->state = SessionRegistry::State::kClosing;
    }
    finishClosing(session, /*removeEntryWhenEmpty=*/true);
  }

  /// Finishes a Closing session outside the registry mutex: close the
  /// outbound gate, drop the session's transport state, and stop the server
  /// once the session's scope empties. With @p removeEntryWhenEmpty the
  /// registry entry is removed by that completion; otherwise the entry is
  /// already out of the registry and the server stops at once.
  auto finishClosing(const std::shared_ptr<SessionRegistry::Session> &session, bool removeEntryWhenEmpty) -> void
  {
    if (session->outboundGate != nullptr)
    {
      session->outboundGate->close();
    }

    // The transport no longer serves the session: its streams, queued
    // messages and legacy buffers go with it. Mutate-then-post: outside the
    // registry mutex — the transport never sees the registry mutex.
    streamableServer.removeSession(session->id);

    const std::shared_ptr<Server> server = session->server;
    if (!removeEntryWhenEmpty)
    {
      stopScheduler->schedule(server);
      return;
    }

    const std::shared_ptr<SessionRegistry> registry = sessionRegistry;
    const std::shared_ptr<ServerStopScheduler> scheduler = stopScheduler;
    session->scope.onEmpty(
      [registry, session, server, scheduler]() mutable -> void
      {
        std::shared_ptr<Server> serverToStop;
        {
          const std::scoped_lock lock(registry->mutex);
          const auto it = registry->sessions.find(session->id);
          if (it != registry->sessions.end() && it->second == session)
          {
            registry->sessions.erase(it);
            serverToStop = server;
          }
        }
        if (serverToStop != nullptr)
        {
          scheduler->schedule(std::move(serverToStop));
        }
      });
    session->scope.close();
  }

  /// Discards a session whose creation failed: the entry leaves the registry,
  /// the outbound gate closes and the server stops off the request thread.
  /// The session never reached the transport (its initialize did not
  /// succeed), so the removeSession() of finishClosing() is a no-op.
  auto abandonSession(const std::shared_ptr<SessionRegistry::Session> &session) -> void
  {
    {
      const std::scoped_lock lock(sessionRegistry->mutex);
      const auto it = sessionRegistry->sessions.find(session->id);
      if (it != sessionRegistry->sessions.end() && it->second == session)
      {
        sessionRegistry->sessions.erase(it);
      }
    }
    finishClosing(session, /*removeEntryWhenEmpty=*/false);
  }

  /// Commits a created session: Creating -> Active. Returns false when the
  /// entry already left the registry (stop() raced the creation).
  // NOLINTNEXTLINE(readability-make-member-function-const) - writes the session state in the shared registry
  auto commitSession(const std::shared_ptr<SessionRegistry::Session> &session) -> bool
  {
    bool publishedWhileStopping = false;
    {
      const std::scoped_lock lock(sessionRegistry->mutex);
      const auto it = sessionRegistry->sessions.find(session->id);
      if (it == sessionRegistry->sessions.end() || it->second != session)
      {
        return false;
      }
      session->state = SessionRegistry::State::kActive;
      publishedWhileStopping = sessionRegistry->serversStopping;
    }

    if (publishedWhileStopping)
    {
      session->server->core_->cancelTasksThenStopOutboundRequests();
    }
    return true;
  }

  /// Reserves a Creating slot for a new session. Frees capacity first (idle
  /// and LRU eviction down to maxSessionCount - 1); the slot counts against
  /// maxSessionCount and is never evicted while creating (row G-07).
  /// Returns nullptr when no slot is available.
  auto reserveSession(const std::string &sessionId) -> std::shared_ptr<SessionRegistry::Session>
  {
    if (sessionRegistry->maxCount.has_value() && *sessionRegistry->maxCount > 0)
    {
      evictStaleSessions(*sessionRegistry->maxCount - 1);
    }
    else
    {
      evictStaleSessions();
    }

    const std::scoped_lock lock(sessionRegistry->mutex);
    if (sessionRegistry->maxCount.has_value() && sessionRegistry->sessions.size() >= *sessionRegistry->maxCount)
    {
      return nullptr;
    }

    auto session = std::make_shared<SessionRegistry::Session>();
    session->id = sessionId;
    session->lastActivity.store(std::chrono::steady_clock::now());
    if (!sessionRegistry->sessions.emplace(sessionId, session).second)
    {
      return nullptr;
    }
    return session;
  }

  /// Cancels the tasks of every server the runner holds, then completes
  /// their pending outbound requests with an error and makes them refuse new
  /// ones (Server::cancelTasksThenStopOutboundRequests), so a handler that
  /// waits on a peer's reply on an HTTP I/O thread returns and the runtime
  /// can join that thread. Servers keep serving otherwise, except that they
  /// start no new task worker; stopAllServers() stops them afterwards.
  // NOLINTNEXTLINE(readability-make-member-function-const) - sets the registry stopping flag and cancels the servers' tasks
  auto cancelTasksThenStopOutboundRequestsOfAllServers() -> void
  {
    std::vector<std::shared_ptr<Server>> servers;
    {
      const std::scoped_lock lock(sessionRegistry->mutex);
      sessionRegistry->serversStopping = true;
      servers.reserve(sessionRegistry->sessions.size() + 3);
      for (const auto &[sessionId, session] : sessionRegistry->sessions)
      {
        static_cast<void>(sessionId);
        servers.push_back(session->server);
      }
      servers.push_back(sessionRegistry->singleServer);
      servers.push_back(sessionRegistry->statelessServer);
      servers.push_back(sessionRegistry->spareServer);
    }

    for (const std::shared_ptr<Server> &server : servers)
    {
      if (server)
      {
        server->core_->cancelTasksThenStopOutboundRequests();
      }
    }
  }

  auto stopAllServers() -> void
  {
    std::vector<std::shared_ptr<SessionRegistry::Session>> sessions;
    std::vector<std::shared_ptr<Server>> serversToStop;
    std::shared_ptr<Server> singleServerToStop;
    std::shared_ptr<Server> statelessServerToStop;

    {
      const std::scoped_lock lock(sessionRegistry->mutex);

      // Collect every session and its server.
      sessions.reserve(sessionRegistry->sessions.size());
      serversToStop.reserve(sessionRegistry->sessions.size());
      for (auto &[sessionId, session] : sessionRegistry->sessions)
      {
        static_cast<void>(sessionId);
        if (session->state == SessionRegistry::State::kActive)
        {
          session->state = SessionRegistry::State::kClosing;
        }
        sessions.push_back(session);
        serversToStop.push_back(session->server);
      }
      sessionRegistry->sessions.clear();

      singleServerToStop = std::exchange(sessionRegistry->singleServer, nullptr);
      statelessServerToStop = std::exchange(sessionRegistry->statelessServer, nullptr);
      sessionRegistry->spareServer.reset();
    }

    // Later schedules run inline: the pool is shut down before the servers
    // stop, and joined after them.
    stopScheduler->markShutDown();

    // Close every session's outbound gate and drop its transport state
    // (streams, queued messages, legacy buffers) outside the registry mutex.
    // The entries are already out of the registry, so a deferred onEmpty
    // callback of one of these sessions is a no-op.
    for (const auto &session : sessions)
    {
      if (session->outboundGate != nullptr)
      {
        session->outboundGate->close();
      }
      streamableServer.removeSession(session->id);
    }

    // Stop all per-session servers outside lock
    for (const auto &server : serversToStop)
    {
      try
      {
        server->stop();
      }
      catch (...)
      {
        ::detail::suppressException();
      }
    }

    // Stop single server outside lock
    if (singleServerToStop)
    {
      try
      {
        singleServerToStop->stop();
      }
      catch (...)
      {
        ::detail::suppressException();
      }
    }

    // Stop stateless server outside lock
    if (statelessServerToStop)
    {
      try
      {
        statelessServerToStop->stop();
      }
      catch (...)
      {
        ::detail::suppressException();
      }
    }

    // Wait for any previously-offloaded DELETE/eviction server stops to finish
    // before returning from runner shutdown / destroying transportHandle.
    stopScheduler->joinIfStarted();
  }
  /// Evict idle and/or over-capacity sessions. Only sessions with an empty
  /// scope (no admitted request in flight) are candidates: a session with a
  /// request in flight is never evicted, and a Creating session counts
  /// against maxSessionCount but is never evicted (rows G-06, G-07).
  /// @param targetMax When set, LRU-evict down to this count instead of
  ///        options.maxSessionCount (used to free a slot before reserving a
  ///        new session).
  // NOLINTNEXTLINE(readability-function-cognitive-complexity)
  auto evictStaleSessions(std::optional<std::size_t> targetMax = std::nullopt) -> void
  {
    const bool hasIdleTimeout = sessionRegistry->idleTimeout.has_value();
    const std::optional<std::size_t> effectiveMax = targetMax.has_value() ? targetMax : sessionRegistry->maxCount;

    if (!hasIdleTimeout && !effectiveMax.has_value())
    {
      return;
    }

    std::vector<std::shared_ptr<SessionRegistry::Session>> closing;
    const auto now = std::chrono::steady_clock::now();

    {
      const std::scoped_lock lock(sessionRegistry->mutex);

      // Phase 1: collect idle-expired sessions.
      if (hasIdleTimeout)
      {
        for (const auto &[sessionId, session] : sessionRegistry->sessions)
        {
          static_cast<void>(sessionId);
          if (session->state != SessionRegistry::State::kActive || session->inFlight.load() != 0)
          {
            continue;
          }

          const auto idleDuration = now - session->lastActivity.load();
          if (idleDuration >= *sessionRegistry->idleTimeout)
          {
            session->state = SessionRegistry::State::kClosing;
            closing.push_back(session);
          }
        }
      }

      // Phase 2: if still over capacity, evict the least-recently-active excess.
      if (effectiveMax.has_value() && sessionRegistry->sessions.size() > *effectiveMax)
      {
        const std::size_t excess = sessionRegistry->sessions.size() - *effectiveMax;

        std::vector<std::pair<std::chrono::steady_clock::time_point, std::shared_ptr<SessionRegistry::Session>>> sorted;
        sorted.reserve(sessionRegistry->sessions.size());
        for (const auto &[sessionId, session] : sessionRegistry->sessions)
        {
          static_cast<void>(sessionId);
          if (session->state != SessionRegistry::State::kActive || session->inFlight.load() != 0)
          {
            continue;
          }
          sorted.emplace_back(session->lastActivity.load(), session);
        }

        // Only the oldest `excess` candidates are needed.
        const auto byOldestActivity = [](const auto &left, const auto &right) -> bool { return left.first < right.first; };
        if (sorted.size() > excess)
        {
          std::partial_sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(excess), sorted.end(), byOldestActivity);
        }
        else
        {
          std::sort(sorted.begin(), sorted.end(), byOldestActivity);
        }

        for (std::size_t i = 0; i < excess && i < sorted.size(); ++i)
        {
          sorted[i].second->state = SessionRegistry::State::kClosing;
          closing.push_back(sorted[i].second);
        }
      }
    }  // release the registry mutex

    // Close each evicted session's outbound gate before removing its transport
    // state, and offload the server stop so HTTP threads never stall on joins.
    for (const auto &session : closing)
    {
      finishClosing(session, /*removeEntryWhenEmpty=*/true);
    }
  }

  /// Resolve an existing session's server under the registry mutex. Applies
  /// idle expiry for this session before refreshing its activity, so an
  /// already-expired session is not revived by the request that discovered
  /// it; a session with a request in flight (a non-empty scope) is never
  /// expired. Returns nullptr when the session is missing, creating or
  /// closing (and cleans up an expired one).
  auto resolveSession(const std::string &sessionId) -> std::shared_ptr<Server>
  {
    std::shared_ptr<SessionRegistry::Session> expired;
    std::shared_ptr<Server> resolved;
    {
      const std::scoped_lock lock(sessionRegistry->mutex);
      const auto it = sessionRegistry->sessions.find(sessionId);
      if (it == sessionRegistry->sessions.end())
      {
        return nullptr;
      }

      const std::shared_ptr<SessionRegistry::Session> session = it->second;
      if (session->state == SessionRegistry::State::kActive)
      {
        if (sessionRegistry->idleTimeout.has_value() && session->inFlight.load() == 0)
        {
          const auto idleDuration = std::chrono::steady_clock::now() - session->lastActivity.load();
          if (idleDuration >= *sessionRegistry->idleTimeout)
          {
            expired = session;
            session->state = SessionRegistry::State::kClosing;
            sessionRegistry->sessions.erase(it);
          }
        }

        if (!expired)
        {
          session->lastActivity.store(std::chrono::steady_clock::now());
          resolved = session->server;
        }
      }
    }

    if (expired != nullptr)
    {
      // The scope was empty (checked under the mutex) and the entry is
      // already out of the registry: finish the cleanup directly.
      finishClosing(expired, /*removeEntryWhenEmpty=*/false);
    }
    return resolved;
  }

  auto loadSingleServer() const -> std::shared_ptr<Server>
  {
    const std::scoped_lock lock(sessionRegistry->mutex);
    return sessionRegistry->singleServer;
  }

  /// Returns the shared stateless ("modern") server instance, creating and
  /// publishing it race-safely on first use. One instance serves all modern
  /// requests concurrently; server-side outbound messages target the
  /// request-scoped SSE stream via context.streamId (a message without one
  /// has no target and is dropped — row G-25).
  ///
  /// Single-flight creation (the concurrency suite asserts factoryCount == 1
  /// under 8 simultaneous first requests) comes from the registry state: the
  /// statelessCreating reservation. The user's factory and Server::start()
  /// run outside every lock (row G-24); a request that finds the reservation
  /// taken waits for the publication on its own thread.
  ///
  /// This is the blocking form: callers that must have a server synchronously
  /// and cannot defer (notifications, responses, the listen seam). The request
  /// path uses loadStatelessServerForRequest, which defers instead of waiting
  /// (ruling 5: the request path never blocks on the publication).
  auto loadStatelessServer() -> std::shared_ptr<Server>
  {
    const std::shared_ptr<SessionRegistry> registry = sessionRegistry;
    for (;;)
    {
      {
        const std::scoped_lock lock(registry->mutex);
        if (registry->statelessServer != nullptr)
        {
          return registry->statelessServer;
        }
        if (!registry->statelessCreating)
        {
          registry->statelessCreating = true;
          break;
        }
      }

      // Another thread is creating: wait for the publication. The creator
      // runs the factory and start() outside every lock, so publication
      // cannot happen under this mutex.
      std::unique_lock lock(registry->mutex);
      registry->statelessPublished.wait(lock, [registry]() -> bool { return registry->statelessServer != nullptr || !registry->statelessCreating; });
    }

    return createAndPublishStatelessServer();
  }

  /// The creator's work: build, wire and start the stateless server outside
  /// every lock (row G-24), then publish it. Throws if creation fails; the
  /// statelessCreating reservation is cleared so another request can retry.
  auto createAndPublishStatelessServer() -> std::shared_ptr<Server>
  {
    const std::shared_ptr<SessionRegistry> registry = sessionRegistry;
    std::shared_ptr<Server> candidate;
    try
    {
      candidate = createServerWithSharedPools();
      const std::shared_ptr<TransportHandle> handle = transportHandle;
      candidate->setOutboundMessageSender(
        [handle](const jsonrpc::RequestContext &msgContext, const jsonrpc::Message &message) -> void
        {
          // Server-initiated messages are best-effort: a stream that is gone
          // (terminated, expired, overflowed) or a closed runner drops them.
          // A stateless message is addressed to its request stream; without
          // one it has no target on the wire — the modern revision has no
          // session and no session-less GET stream — so it is dropped instead
          // of queued under the key a session-less legacy GET drains
          // (row G-25).
          if (!msgContext.streamId.has_value())
          {
            return;
          }
          static_cast<void>(handle->use([&msgContext, &message](transport::http::StreamableHttpServer &server) -> bool
                                        { return server.enqueueServerMessageToStream(*msgContext.streamId, message); }));
        });

      // Start BEFORE publishing so concurrent handlers never observe an unstarted server.
      candidate->start();
    }
    catch (...)
    {
      {
        const std::scoped_lock lock(registry->mutex);
        registry->statelessCreating = false;
      }
      registry->statelessPublished.notify_all();
      throw;
    }

    std::shared_ptr<Server> published;
    bool publishedWhileStopping = false;
    {
      const std::scoped_lock lock(registry->mutex);
      registry->statelessServer = std::move(candidate);
      published = registry->statelessServer;
      registry->statelessCreating = false;
      publishedWhileStopping = registry->serversStopping;
    }
    registry->statelessPublished.notify_all();

    if (publishedWhileStopping)
    {
      published->core_->cancelTasksThenStopOutboundRequests();
    }
    return published;
  }

  /// Runs the requests deferred while the stateless server was being created.
  /// The creator calls it when the publication is decided (success or failure):
  /// on success they proceed with the published server, on failure the first
  /// retries the creation. Runs on the creator's thread while the runner is
  /// alive, so the re-entries' captures stay valid.
  auto runStatelessReentries() -> void
  {
    const std::shared_ptr<SessionRegistry> registry = sessionRegistry;
    std::vector<std::function<void()>> reentries;
    {
      const std::scoped_lock lock(registry->mutex);
      reentries.swap(registry->statelessReentries);
    }
    for (std::function<void()> &reentry : reentries)
    {
      reentry();
    }
  }

  /// The request-path form of loadStatelessServer (ruling 5): returns the
  /// published server, or - when another thread is creating it - registers the
  /// request's re-entry and returns nullptr, so the request defers instead of
  /// blocking its thread on the publication condition variable. The creator
  /// runs the re-entries when the publication is decided.
  auto loadStatelessServerForRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, const transport::http::StreamableRequestResume &resume)
    -> std::shared_ptr<Server>
  {
    const std::shared_ptr<SessionRegistry> registry = sessionRegistry;
    {
      const std::scoped_lock lock(registry->mutex);
      if (registry->statelessServer != nullptr)
      {
        return registry->statelessServer;
      }
      if (registry->statelessCreating)
      {
        // Creation in progress: defer this request. Its re-entry re-enters the
        // dispatch when the publication is decided; a returned error result
        // (the retry failed) is delivered through the resume, a deferred one
        // (the kickoff) is delivered by the completion.
        registry->statelessReentries.push_back(
          [this, context, request, resume]() -> void
          {
            std::optional<transport::http::StreamableRequestResult> result = handleDeferrableRequest(context, request, resume);
            if (result.has_value())
            {
              resume(std::move(*result));
            }
          });
        return nullptr;
      }
      registry->statelessCreating = true;
    }

    // This request is the creator: the factory and start() run outside every
    // lock (row G-24).
    try
    {
      std::shared_ptr<Server> published = createAndPublishStatelessServer();
      runStatelessReentries();
      return published;
    }
    catch (...)
    {
      runStatelessReentries();
      throw;
    }
  }

  /// The server for the next session, single or stateless instance: the one
  /// start() validated if it is still unused, otherwise a new one.
  // NOLINTNEXTLINE(readability-make-member-function-const) - takes the spare server out of the registry
  auto createServerWithSharedPools() -> std::shared_ptr<Server>
  {
    {
      const std::scoped_lock lock(sessionRegistry->mutex);
      if (sessionRegistry->spareServer != nullptr)
      {
        return std::exchange(sessionRegistry->spareServer, nullptr);
      }
    }

    return buildServer();
  }

  auto buildServer() const -> std::shared_ptr<Server> { return serverFactory(); }

  // Subscriptions: opens a modern `subscriptions/listen` stream without
  // blocking the request thread (the Router's completion workers block on
  // handler futures, so a long-lived listen must never reach them). The
  // acknowledgment travels in preResponseMessages — the transport writes it
  // as the stream's first event — and subsequent notifications are pushed
  // through the stream-backed sink.
  auto handleListenStreamRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, const transport::http::StreamableRequestResume &resume)
    -> std::optional<transport::http::StreamableRequestResult>
  {
    transport::http::StreamableRequestResult result;

    // Single-flight (ruling 5): a listen request that arrives while the
    // stateless server is being created defers - its re-entry is registered -
    // instead of blocking its thread on the publication condition variable.
    const std::shared_ptr<Server> statelessServerInstance = loadStatelessServerForRequest(context, request, resume);
    if (!statelessServerInstance)
    {
      return std::nullopt;
    }

    // Each listen POST has its own transport stream (context.streamId): two
    // callers may use the same request id at once, and the registry keys
    // the subscription by this stream.
    if (!context.streamId.has_value())
    {
      result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Subscription stream unavailable"), request.id);
      return result;
    }

    const std::string streamId = *context.streamId;
    std::vector<jsonrpc::Message> ackOut;
    auto sink = std::make_shared<StreamBackedSubscriptionSink>(transportHandle, streamId);

    // Graceful teardown writes the final response through the sink (which
    // terminates the transport stream). Client cancellation writes nothing,
    // so the stream is ended here: its live reader sees the end instead of
    // an idle stream.
    auto completion = [handle = transportHandle, streamId](const std::optional<jsonrpc::Response> &finalResponse) -> void
    {
      if (!finalResponse.has_value())
      {
        static_cast<void>(handle->use([&streamId](transport::http::StreamableHttpServer &server) -> bool { return server.terminateStream(streamId); }));
      }
    };

    const std::optional<jsonrpc::Response> error = statelessServerInstance->openSubscriptionStream(context, request, std::move(sink), ackOut, std::move(completion));
    if (error.has_value())
    {
      result.response = *error;
      return result;
    }

    // Make the subscription deliverable only after the transport has created
    // the stream AND queued the acknowledgment: the transport invokes
    // onStreamOpened right after createStream + preResponseMessages under its
    // own lock, and we activate there. This closes the race where a
    // concurrent fan-out would enqueue against a not-yet-created stream and
    // be treated as a client disconnect.
    {
      const std::scoped_lock lock(pendingActivationMutex);
      pendingActivations.emplace(streamId, std::make_pair(std::weak_ptr<SubscriptionRegistry>(statelessServerInstance->subscriptionRegistry()), request.id));
    }
    result.useSse = true;
    result.terminateSseAfterResponse = false;
    result.streamId = streamId;
    result.preResponseMessages = std::move(ackOut);
    return result;
  }

  /// Subscriptions: transport seam invoked (under the transport lock) once a
  /// modern request-scoped stream exists and its acknowledgment is queued.
  /// Idle entries activate synchronously without touching the transport; any
  /// entry that already buffered pre-activation notifications transitions to
  /// activating here and posts its drain to `completionPool` so sink writes
  /// never re-enter the transport lock.
  auto onStreamOpened(const std::string &streamId) -> void
  {
    std::weak_ptr<SubscriptionRegistry> weakRegistry;
    jsonrpc::RequestId requestId;
    {
      const std::scoped_lock lock(pendingActivationMutex);
      const auto it = pendingActivations.find(streamId);
      if (it == pendingActivations.end())
      {
        return;
      }
      weakRegistry = it->second.first;
      requestId = it->second.second;
      pendingActivations.erase(it);
    }

    const std::shared_ptr<SubscriptionRegistry> registry = weakRegistry.lock();
    if (!registry)
    {
      boost::asio::post(*completionPool,
                        [handle = transportHandle, streamId]() -> void
                        { static_cast<void>(handle->use([&streamId](transport::http::StreamableHttpServer &server) -> bool { return server.terminateStream(streamId); })); });
      return;
    }

    if (!registry->activateIfIdle(requestId, std::string_view(streamId)))
    {
      boost::asio::post(*completionPool,
                        [weakRegistry = std::move(weakRegistry), handle = transportHandle, requestId = std::move(requestId), streamId]() -> void
                        {
                          const std::shared_ptr<SubscriptionRegistry> targetRegistry = weakRegistry.lock();
                          if (!targetRegistry || !targetRegistry->activate(requestId, std::string_view(streamId)))
                          {
                            static_cast<void>(handle->use([&streamId](transport::http::StreamableHttpServer &server) -> bool { return server.terminateStream(streamId); }));
                          }
                        });
    }
  }
  /// Subscriptions: transport seam invoked (outside the transport lock) when
  /// a listen stream's reader went away, which on Streamable HTTP cancels
  /// the request (the client disconnected or closed the stream, or the
  /// runtime ended it at maxSseStreamDuration), or when the stream could not
  /// be opened. The subscription ends at once instead of at the next delivery.
  auto onStreamClosed(const std::string &streamId) -> void
  {
    {
      const std::scoped_lock lock(pendingActivationMutex);
      static_cast<void>(pendingActivations.erase(streamId));
    }

    std::shared_ptr<Server> server;
    {
      const std::scoped_lock lock(sessionRegistry->mutex);
      server = sessionRegistry->statelessServer;
    }

    if (server && server->subscriptionRegistry())
    {
      static_cast<void>(server->subscriptionRegistry()->cancelStream(streamId));
    }
  }

  /// Dispatches a request to @p server and defers its answer: the completion
  /// runs when the server's handler completes (on the server's executor), builds
  /// the streamable result, commits or abandons a new session's reservation, and
  /// resumes the deferred request. Nothing blocks: the I/O and handler-executor
  /// threads are freed at dispatch, the user handler runs on the server's
  /// handler executor, and the resume delivers.
  ///
  /// The completion is delivered inline (it carries no executor) and fires
  /// during stop() - the router's destroy fails in-flight requests - or when
  /// the handler completes; both are before the runner is torn down, so
  /// capturing @c this is safe.
  auto kickOffServerRequest(const std::shared_ptr<Server> &server,
                            const jsonrpc::RequestContext &context,
                            const jsonrpc::Request &request,
                            const transport::http::StreamableRequestResume &resume,
                            const std::shared_ptr<SessionRegistry::Session> &newSession) -> void
  {
    const jsonrpc::RequestId requestId = request.id;
    ::mcp::detail::Completion<jsonrpc::Response> completion(
      [this, resume, requestId, newSession, server](::mcp::detail::Completion<jsonrpc::Response>::Result result) -> void
      {
        transport::http::StreamableRequestResult streamableResult;
        if (std::holds_alternative<jsonrpc::Response>(result))
        {
          streamableResult.response = std::get<jsonrpc::Response>(result);
        }
        else
        {
          // The request was answered with an error (dropped, cancelled or
          // stopped): the peer still gets an answer.
          streamableResult.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Internal error"), requestId);
        }

        // New session: an error response abandons the reservation; a success
        // commits it. A commit that races stop() ends the server's waits and
        // stops it off this thread.
        if (newSession != nullptr)
        {
          const bool isError = !streamableResult.response.has_value() || std::holds_alternative<jsonrpc::ErrorResponse>(*streamableResult.response);
          if (isError)
          {
            abandonSession(newSession);
          }
          else if (!commitSession(newSession))
          {
            server->core_->cancelTasksThenStopOutboundRequests();
            stopScheduler->schedule(server);
          }
        }

        resume(std::move(streamableResult));
      });
    server->core_->asyncHandleRequest(context, request, std::move(completion));
  }

  // NOLINTNEXTLINE(readability-function-cognitive-complexity)
  auto handleDeferrableRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, const transport::http::StreamableRequestResume &resume)
    -> std::optional<transport::http::StreamableRequestResult>
  {
    const bool requireSessionId = options.transportOptions.http.requireSessionId;
    const std::optional<std::string> routingSessionId = requireSessionId ? context.sessionId : std::nullopt;

    try
    {
      // Stateless ("modern", 2026-07-28+) requests are dispatched by the
      // revision they carry: one shared Server instance serves all of them
      // concurrently, with no session lookup, issuance, or replay.
      if (transport::http::isModernProtocolVersion(context.protocolVersion))
      {
        // Subscriptions: `subscriptions/listen` is long-lived and must not
        // block a Router completion worker; open the request-scoped stream.
        if (request.method == kSubscriptionsListenMethod)
        {
          return handleListenStreamRequest(context, request, resume);
        }

        // Single-flight (ruling 5): a request that finds the stateless server
        // being created defers (its re-entry is registered) instead of waiting
        // on the publication.
        const std::shared_ptr<Server> statelessServerInstance = loadStatelessServerForRequest(context, request, resume);
        if (statelessServerInstance == nullptr)
        {
          return std::nullopt;
        }

        if (const std::optional<std::string> violation = statelessServerInstance->validateRequestHeaders(context, request); violation.has_value())
        {
          transport::http::StreamableRequestResult result;
          result.response = jsonrpc::makeErrorResponse(jsonrpc::makeHeaderMismatchError(std::nullopt, *violation), request.id);
          return result;
        }

        kickOffServerRequest(statelessServerInstance, context, request, resume, /*newSession=*/nullptr);
        return std::nullopt;
      }

      const bool isInitializeRequest = (request.method == "initialize");
      std::shared_ptr<Server> server;

      if (requireSessionId)
      {
        if (!routingSessionId.has_value())
        {
          transport::http::StreamableRequestResult result;
          result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Session ID is required"), request.id);
          return result;
        }

        // Prefer existing session: resolve (idle expiry + activity refresh)
        // before opportunistic eviction of *other* sessions.
        server = resolveSession(*routingSessionId);
        if (server != nullptr)
        {
          evictStaleSessions();
          kickOffServerRequest(server, context, request, resume, /*newSession=*/nullptr);
          return std::nullopt;
        }

        // New session path — only initialize may create
        if (!isInitializeRequest)
        {
          // Evict other stale sessions, then report missing/expired session
          evictStaleSessions();
          transport::http::StreamableRequestResult result;
          result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Session not initialized"), request.id);
          return result;
        }

        // maxSessionCount == 0 means "deny all new sessions"
        if (options.maxSessionCount.has_value() && *options.maxSessionCount == 0)
        {
          transport::http::StreamableRequestResult result;
          result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Maximum session count reached"), request.id);
          return result;
        }

        // Reserve the session in the registry. Single-flight comes from the
        // reserved Creating slot — it counts against maxSessionCount and is
        // never evicted while creating (row G-07); the factory and start()
        // below run outside every lock (row G-24).
        const std::shared_ptr<SessionRegistry::Session> session = reserveSession(*routingSessionId);
        if (session == nullptr)
        {
          transport::http::StreamableRequestResult result;
          result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Maximum session count reached"), request.id);
          return result;
        }

        // Transactional create: build/start/initialize outside the registry,
        // commit on success (in the completion, when the answer arrives),
        // discard the reservation on any failure.
        std::shared_ptr<Server> sessionServer;
        try
        {
          sessionServer = createServerWithSharedPools();
          const std::shared_ptr<SessionOutboundGate> gate = std::make_shared<SessionOutboundGate>(transportHandle);
          {
            const std::scoped_lock lock(sessionRegistry->mutex);
            session->server = sessionServer;
            session->outboundGate = gate;
          }

          // The sender captures the entry, not the id string: its gate closes
          // when the session closes, so a reused id can never reach this
          // server's messages again (plan 6.8). The entry reference is weak —
          // a strong one would pin the server through the entry the sender
          // lives in.
          const std::weak_ptr<SessionRegistry::Session> weakSession = session;
          sessionServer->setOutboundMessageSender(
            [gate, weakSession](const jsonrpc::RequestContext &msgContext, const jsonrpc::Message &message) -> void
            {
              // Server-initiated messages are best-effort: an entry that left
              // the registry drops them.
              const std::shared_ptr<SessionRegistry::Session> entry = weakSession.lock();
              if (!entry)
              {
                return;
              }
              // NOLINTNEXTLINE(misc-const-correctness)
              std::optional<std::string> targetSessionId = msgContext.sessionId.has_value() ? msgContext.sessionId : entry->id;
              static_cast<void>(
                gate->use([&message, &targetSessionId](transport::http::StreamableHttpServer &server) -> bool { return server.enqueueServerMessage(message, targetSessionId); }));
            });

          sessionServer->start();
        }
        catch (...)
        {
          abandonSession(session);
          throw;
        }

        // The commit/abandon of the reservation happens in the completion,
        // when the answer arrives (the response decides it).
        kickOffServerRequest(sessionServer, context, request, resume, session);
        return std::nullopt;
      }

      // --- Single-server mode ---
      server = loadSingleServer();
      if (!server)
      {
        if (!isInitializeRequest)
        {
          transport::http::StreamableRequestResult result;
          result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Server not initialized"), request.id);
          return result;
        }

        const auto candidate = createServerWithSharedPools();
        candidate->setOutboundMessageSender(
          [handle = transportHandle](const jsonrpc::RequestContext & /*msgContext*/, const jsonrpc::Message &message) -> void
          {
            // Server-initiated messages are best-effort.
            static_cast<void>(handle->use([&message](transport::http::StreamableHttpServer &server) -> bool { return server.enqueueServerMessage(message, std::nullopt); }));
          });

        // Start BEFORE publishing so concurrent handlers never observe an unstarted server.
        candidate->start();

        bool publishedWhileStopping = false;
        {
          const std::scoped_lock lock(sessionRegistry->mutex);
          if (sessionRegistry->singleServer != nullptr)
          {
            // Another thread published first — use theirs and discard ours
            server = sessionRegistry->singleServer;
          }
          else
          {
            sessionRegistry->singleServer = candidate;
            server = candidate;
            publishedWhileStopping = sessionRegistry->serversStopping;
          }
        }

        if (server != candidate)
        {
          try
          {
            candidate->stop();
          }
          catch (...)
          {
            ::detail::suppressException();
          }
        }
        else if (publishedWhileStopping)
        {
          candidate->core_->cancelTasksThenStopOutboundRequests();
        }
      }

      kickOffServerRequest(server, context, request, resume, /*newSession=*/nullptr);
      return std::nullopt;
    }
    catch (const std::exception &error)
    {
      // Ruling 3: a throw before the kickoff is answered here (an error
      // result), not left open to the deferred-request timeout; handlePost
      // also catches as a backstop. The reason (for example a start validator
      // refusing a server) goes to the operator, not to the peer.
      sdk::reportError(options.transportOptions.http.errorReporter, kName, error.what());
      transport::http::StreamableRequestResult result;
      result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Internal error"), request.id);
      return result;
    }
  }

  // Posts the notification handler execution (server->handleNotification -> Router ->
  // user handler) as its own guarded handler-executor task. handleNotification keeps
  // the accept/reject decision synchronous (session routing only), so the 202 confirms
  // routing, not handler completion - a notification is fire-and-forget. Keeping the
  // handler off the deferred second-pass stack is the deferred-notification drop fix:
  // a self-drop from inside the handler then unwinds only its own posted task (the
  // server/transportHandle/value captures), never crossing the hop/secondPass/
  // handleRequest frames that reach the raw transportImpl the synchronous ~Runner frees.
  // The guard frame is acquired INSIDE the posted task (executor thread); every throw
  // is reported through the error reporter, never propagated out of the task.
  auto postNotificationHandler(const std::shared_ptr<Server> &server, const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) const -> void
  {
    const std::shared_ptr<runtime::Runtime> asioRuntime = runtime.effectiveRuntime();
    if (!asioRuntime)
    {
      // handleNotification runs while the runtime is up; an empty effective runtime
      // here is a wiring fault. Never fall back to inline execution on the hop stack.
      sdk::reportError(options.transportOptions.http.errorReporter, kName, "notification handler post found no effective runtime");
      return;
    }
    const auto handle = transportHandle;
    const auto errorReporter = options.transportOptions.http.errorReporter;
    boost::asio::post(asioRuntime->handlerExecutor(),
                      [handle, server, context, notification, errorReporter]() -> void
                      {
                        try
                        {
                          static_cast<void>(handle->use(
                            [&](transport::http::StreamableHttpServer &) -> bool
                            {
                              server->handleNotification(context, notification);
                              return true;
                            }));
                        }
                        catch (const std::exception &error)
                        {
                          sdk::reportError(errorReporter, kName, error.what());
                        }
                      });
  }

  auto handleNotification(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> bool
  {
    const bool requireSessionId = options.transportOptions.http.requireSessionId;
    const std::optional<std::string> routingSessionId = requireSessionId ? context.sessionId : std::nullopt;

    try
    {
      // Stateless ("modern") notifications share the single server instance.
      if (transport::http::isModernProtocolVersion(context.protocolVersion))
      {
        const std::shared_ptr<Server> statelessServerInstance = loadStatelessServer();
        postNotificationHandler(statelessServerInstance, context, notification);
        return true;
      }

      std::shared_ptr<Server> server;

      if (requireSessionId)
      {
        if (!routingSessionId.has_value())
        {
          return false;
        }

        server = resolveSession(*routingSessionId);
        if (!server)
        {
          evictStaleSessions();
          return false;
        }
        evictStaleSessions();
      }
      else
      {
        server = loadSingleServer();
        if (!server)
        {
          return false;
        }
      }

      postNotificationHandler(server, context, notification);
      return true;
    }
    catch (const std::exception &)
    {
      return false;
    }
  }

  auto handleResponse(const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool
  {
    const bool requireSessionId = options.transportOptions.http.requireSessionId;
    const std::optional<std::string> routingSessionId = requireSessionId ? context.sessionId : std::nullopt;

    try
    {
      // Stateless ("modern") responses share the single server instance.
      if (transport::http::isModernProtocolVersion(context.protocolVersion))
      {
        const std::shared_ptr<Server> statelessServerInstance = loadStatelessServer();
        return statelessServerInstance->handleResponse(context, response);
      }

      std::shared_ptr<Server> server;

      if (requireSessionId)
      {
        if (!routingSessionId.has_value())
        {
          return false;
        }

        server = resolveSession(*routingSessionId);
        if (!server)
        {
          evictStaleSessions();
          return false;
        }
        evictStaleSessions();
      }
      else
      {
        server = loadSingleServer();
        if (!server)
        {
          return false;
        }
      }

      return server->handleResponse(context, response);
    }
    catch (const std::exception &)
    {
      return false;
    }
  }
};

StreamableHttpServerRunner::StreamableHttpServerRunner(ServerFactory serverFactory)
  : StreamableHttpServerRunner(std::move(serverFactory), StreamableHttpServerRunnerOptions {})
{
}

StreamableHttpServerRunner::StreamableHttpServerRunner(ServerFactory serverFactory, StreamableHttpServerRunnerOptions options)
  : impl_(std::make_unique<Impl>(std::move(serverFactory), std::move(options)))
{
}

StreamableHttpServerRunner::~StreamableHttpServerRunner()
{
  // A moved-from runner owns no state.
  if (!impl_)
  {
    return;
  }
  stop();
  try
  {
    impl_->stopAllServers();
  }
  catch (...)
  {
    ::detail::suppressException();
  }
}

StreamableHttpServerRunner::StreamableHttpServerRunner(StreamableHttpServerRunner &&other) noexcept = default;

auto StreamableHttpServerRunner::operator=(StreamableHttpServerRunner &&other) noexcept -> StreamableHttpServerRunner &
{
  if (this != &other)
  {
    // The replaced state shuts down as the destructor would shut it down:
    // its I/O threads use it until its runtime is stopped.
    if (impl_)
    {
      stop();
      try
      {
        impl_->stopAllServers();
      }
      catch (...)
      {
        ::detail::suppressException();
      }
    }
    impl_ = std::move(other.impl_);
  }
  return *this;
}

auto StreamableHttpServerRunner::start() -> void
{
  if (!impl_)
  {
    throw std::logic_error(std::string(kName) + "::start: the runner was moved from");
  }

  if (impl_->running.load())
  {
    return;
  }

  impl_->stopScheduler->rearm();
  {
    const std::scoped_lock lock(impl_->sessionRegistry->mutex);
    impl_->sessionRegistry->serversStopping = false;
  }
  // A server that would refuse to start (Server::validateStart) stops the
  // runner's start before it accepts connections; the reason reaches the
  // error reporter and propagates. The validated server serves the first
  // session (or the stateless requests) instead of a second factory call.
  {
    std::shared_ptr<Server> probe;
    try
    {
      probe = impl_->buildServer();
      probe->validateStart();
    }
    catch (const std::exception &error)
    {
      sdk::reportError(impl_->options.transportOptions.http.errorReporter, std::string(kName) + "::start", error.what());
      throw;
    }

    const std::scoped_lock lock(impl_->sessionRegistry->mutex);
    impl_->sessionRegistry->spareServer = std::move(probe);
  }

  // The callbacks capture the state, not this runner object: a move hands
  // the state, which owns the transport and the runtime that hold them, to
  // another runner object.
  Impl *const impl = impl_.get();

  // Set up handlers on the streamable server
  impl->streamableServer.setDeferrableRequestHandler([impl](const jsonrpc::RequestContext &context,
                                                            const jsonrpc::Request &request,
                                                            const transport::http::StreamableRequestResume &resume) -> std::optional<transport::http::StreamableRequestResult>
                                                     { return impl->handleDeferrableRequest(context, request, resume); });

  impl->streamableServer.setNotificationHandler([impl](const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> bool
                                                { return impl->handleNotification(context, notification); });

  impl->streamableServer.setResponseHandler([impl](const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool
                                            { return impl->handleResponse(context, response); });

  // Subscriptions: activate listen-stream registry entries once the transport
  // has created the request-scoped stream and queued the acknowledgment, and
  // cancel them as soon as their stream's reader goes away.
  impl->streamableServer.setStreamOpenedHandler([impl](const std::string &streamId) -> void { impl->onStreamOpened(streamId); });
  impl->streamableServer.setStreamClosedHandler([impl](const std::string &streamId) -> void { impl->onStreamClosed(streamId); });

  // What follows every answered HTTP request. The deferred form runs it from a
  // continuation that may outlive the request, so it takes the request's answered
  // method and session header - copied when the resume is built, while the request is
  // alive - instead of the request itself: a weak request capture that skipped the
  // eviction made the behavior depend on when the request was reclaimed, and a strong
  // one closed the settle-record cycle (row G-79, LeakSanitizer).
  const auto afterResponse = [impl](transport::http::ServerRequestMethod answeredMethod,
                                    const std::optional<std::string> &answeredSessionHeader,
                                    const transport::http::ServerResponse &response) -> void
  {
    // Opportunistic eviction on each HTTP request
    impl->evictStaleSessions();

    // A session the transport no longer serves loses its server here: after a DELETE the
    // transport accepted, and after a 404 for an unknown, expired or terminated session.
    // The transport is asked instead of the status being trusted, because a DELETE it
    // refused (401, 403, 405) and a 404 for another reason (an unknown path) leave the
    // session in use.
    if (answeredMethod != transport::http::ServerRequestMethod::kDelete && response.statusCode != transport::http::detail::kHttpStatusNotFound)
    {
      return;
    }

    if (!answeredSessionHeader.has_value())
    {
      return;
    }

    const std::string_view sessionId = transport::http::detail::trimAsciiWhitespace(*answeredSessionHeader);
    if (transport::http::isValidSessionId(sessionId) && impl->streamableServer.sessionState(sessionId) != transport::http::SessionLookupState::kActive)
    {
      impl->closeSession(std::string(sessionId));
    }
  };

  // Set up the runtime to delegate to the streamable server. The request path
  // never blocks: the frame-holding deferral form keeps a deferred request's
  // answer delivery (its handler-scope frame) until the server's handler
  // completes, so stop() waits for the delivery instead of settling the wait
  // under a running handler (ruling D). A request whose bearer token cannot be
  // verified at once is deferred by the same mechanism: no I/O worker waits
  // for the verifier, and the request continues on one when the result is in.
  impl->runtime.setFrameHoldingDeferrableRequestHandler(
    [impl, afterResponse](const std::shared_ptr<const transport::http::ServerRequest> &request,
                          const transport::http::HttpResumeFunction &resume) -> std::optional<transport::http::ServerResponse>
    {
      // Invariant: the settle record must not strongly own the request its
      // deferredSettle points back to; a deferred request's graph must be
      // reclaimable at teardown. The authorization path stores this resume
      // function in the deferred request's settle record
      // (DeferredSettleRecord::settleResume, row G-79) while the request's
      // deferredSettle points back at the record, so the resume chain must not
      // capture the request at all. The continuation takes the request's answered
      // method and session header - copied here, while the request is alive - so
      // the post-response eviction runs unconditionally, whatever the request's
      // lifetime turns out to be.
      const transport::http::ServerRequestMethod answeredMethod = request->method;
      const std::optional<std::string> answeredSessionHeader = transport::http::getHeader(request->headers, transport::http::kHeaderMcpSessionId);
      const transport::http::HttpResumeFunction resumeThenCleanUp = [answeredMethod, answeredSessionHeader, resume, afterResponse](transport::http::HttpResponseContinuation continuation) -> void
      {
        resume(
          [answeredMethod, answeredSessionHeader, afterResponse, continuation = std::move(continuation)]() -> transport::http::ServerResponse
          {
            transport::http::ServerResponse deferredResponse = continuation();
            afterResponse(answeredMethod, answeredSessionHeader, deferredResponse);
            return deferredResponse;
          });
      };

      std::optional<transport::http::ServerResponse> response = impl->streamableServer.handleRequestDeferrable(request, resumeThenCleanUp);
      if (response.has_value())
      {
        afterResponse(request->method, transport::http::getHeader(request->headers, transport::http::kHeaderMcpSessionId), *response);
      }

      return response;
    });

  // Guarded hop for the deferred second pass (HSV notification ruling). The second pass -
  // and the late tool-handler answer that arrives through the same resume chain - runs on the
  // handler executor under the transport guard, the guard frame acquired INSIDE the posted
  // task. ~Impl closes the handle, whose join waits for in-flight guards before the runner
  // chain is destroyed. A closed handle refuses use(), so a hop that starts during shutdown
  // drops - its wait is cancel-settleable at stop (first-wins).
  impl->runtime.setGuardedSecondPassHop(
    [transportHandle = impl->transportHandle](std::function<void()> body)
    {
      transportHandle->use(
        [body = std::move(body)](transport::http::StreamableHttpServer &) -> bool
        {
          body();
          return true;
        });
    });

  // Start the runtime
  impl->runtime.start();
  impl_->running.store(true);
}

auto StreamableHttpServerRunner::stop() noexcept -> void
{
  if (!impl_ || !impl_->running.load())
  {
    return;
  }

  impl_->running.store(false);

  // A handler that waits on a peer's reply would keep its I/O thread, and
  // the runtime's join below, blocked: end those waits first, after the
  // tasks of the waiting task workers are cancelled.
  try
  {
    impl_->cancelTasksThenStopOutboundRequestsOfAllServers();
  }
  catch (...)
  {
    ::detail::suppressException();
  }

  // Stop the runtime
  impl_->runtime.stop();

  // Stop all server instances (stop() is noexcept: an exception, e.g. an
  // allocation failure, would otherwise terminate the process)
  try
  {
    impl_->stopAllServers();
  }
  catch (...)
  {
    ::detail::suppressException();
  }
}

auto StreamableHttpServerRunner::isRunning() const noexcept -> bool
{
  return impl_ != nullptr && impl_->running.load();
}

auto StreamableHttpServerRunner::localPort() const noexcept -> std::uint16_t
{
  return impl_ != nullptr ? impl_->runtime.localPort() : std::uint16_t {0};
}

auto StreamableHttpServerRunner::streamCount() const -> std::size_t
{
  return impl_ != nullptr ? impl_->streamableServer.streamCount() : 0U;
}

auto StreamableHttpServerRunner::pendingSessionCount() const -> std::size_t
{
  return impl_ != nullptr ? impl_->streamableServer.pendingSessionCount() : 0U;
}

auto StreamableHttpServerRunner::options() const -> const StreamableHttpServerRunnerOptions &
{
  if (!impl_)
  {
    throw std::logic_error(std::string(kName) + "::options: the runner was moved from");
  }
  return impl_->options;
}

}  // namespace mcp::server
