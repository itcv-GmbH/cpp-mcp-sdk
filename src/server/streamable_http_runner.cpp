#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <initializer_list>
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
#include "mcp/runtime/runtime.hpp"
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
#include "transport/http/http_server_runtime_access.hpp"

namespace
{

constexpr std::string_view kName = "StreamableHttpServerRunner";  // NOLINT(llvm-prefer-static-over-anonymous-namespace)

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
/// the stateless single-flight reservation with the requests deferred behind
/// it, the servers still stopping and the runner's tasks.
///
/// A closed session's server stops without a wait on any thread
/// (Server::Core::asyncStop()); the registry keeps it until that stop has
/// finished, and the runner's stop() stops every server still kept, waiting
/// on its own thread. A server is kept only while its own task work or router
/// work is in flight: their number is bounded by the work the runtime holds
/// for them, each one held by a queued or running task body or a running
/// handler, sender or callback, and none is kept once its work has ended.
///
/// Tasks are the runner's work off the request path, run on the runner's
/// runtime: the activation of a listen stream that buffered notifications,
/// which writes to the transport and runs on the handler executor. A task runs
/// as a frame of the scope of the run it was posted in. closeTasks() ends the
/// run: a task that starts afterwards does nothing, and joining the scope it
/// returns waits for the tasks that run. Outside a run the work runs inline
/// on the caller's thread. Shared: the registry's onEmpty callbacks can stop a
/// server after the runner is gone.
///
/// Its mutex is a leaf: never held across user code, completions, executor
/// posts or waits, and never seen by the transport — the runner mutates the
/// registry first, then posts to the transport (mutate-then-post). Only an
/// AsyncScope's own lock (admit()) and a server's task bookkeeping lock
/// (Server::Core::isCallingThreadInside()) are taken under it; neither is ever
/// held while the registry mutex is taken.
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

  /// A request deferred while the stateless server is being created.
  struct StatelessReentry
  {
    jsonrpc::RequestContext context;
    jsonrpc::Request request;
    transport::http::StreamableRequestResume resume;
  };

  /// Server::stop() with a failure contained: the runner stops servers on
  /// paths that cannot propagate one (stop(), destructors).
  static auto stopQuietly(Server &server) noexcept -> void
  {
    try
    {
      server.stop();
    }
    catch (...)
    {
      ::detail::suppressException();
    }
  }

  /// Opens a run of tasks on @p runtime.
  auto openTasks(std::shared_ptr<runtime::Runtime> runtime) -> void
  {
    auto scope = std::make_shared<::mcp::detail::AsyncScope>();
    const std::scoped_lock lock(mutex);
    std::swap(taskRuntime, runtime);
    std::swap(taskScope, scope);
  }

  /// Runs @p task on the handler executor; inline outside a run. A task whose
  /// run closed before it started does not run.
  auto runTask(std::function<void()> task) -> void
  {
    std::shared_ptr<runtime::Runtime> runtime;
    std::shared_ptr<::mcp::detail::AsyncScope> scope;
    {
      const std::scoped_lock lock(mutex);
      runtime = taskRuntime;
      scope = taskScope;
    }

    if (runtime == nullptr)
    {
      task();
      return;
    }

    boost::asio::post(runtime->handlerExecutor(),
                      [scope = std::move(scope), task = std::move(task)]() -> void
                      {
                        const std::optional<::mcp::detail::AsyncScope::Invocation> frame = scope->tryEnter();
                        if (frame.has_value())
                        {
                          task();
                        }
                      });
  }

  /// Ends the open run of tasks and returns its scope; joining it waits for
  /// the tasks that run. The closed scope stays until the next run opens, so
  /// a later call for the same run (the destructor's) waits for the same
  /// tasks; the runtime is let go.
  auto closeTasks() -> std::shared_ptr<::mcp::detail::AsyncScope>
  {
    std::shared_ptr<::mcp::detail::AsyncScope> scope;
    std::shared_ptr<runtime::Runtime> runtime;
    {
      const std::scoped_lock lock(mutex);
      scope = taskScope;
      std::swap(runtime, taskRuntime);
    }
    if (scope != nullptr)
    {
      scope->close();
    }
    return scope;
  }

  /// Keeps @p server until releaseStopping() with the returned id. Called
  /// under mutex.
  auto keepStoppingLocked(std::shared_ptr<Server> server) -> std::uint64_t
  {
    const std::uint64_t stopId = ++lastStopId;
    stoppingServers.emplace(stopId, std::move(server));
    return stopId;
  }

  /// Lets go of the server kept under @p stopId, if it is still kept. The
  /// server is destroyed outside the lock when this was its last reference.
  auto releaseStopping(std::uint64_t stopId) -> void
  {
    std::shared_ptr<Server> released;
    const std::scoped_lock lock(mutex);
    const auto entry = stoppingServers.find(stopId);
    if (entry != stoppingServers.end())
    {
      released = std::move(entry->second);
      stoppingServers.erase(entry);
    }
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
  /// (single-flight): the creator re-enters their dispatch when the
  /// publication is decided, on either of its exits, so the request path
  /// never waits on the publication condition variable. The creator, a member
  /// of the live runner state, runs them, so a record holds no reference to
  /// the runner; the runner's stop answers the ones left, so none survives
  /// into a later start(). Guarded by mutex.
  std::vector<StatelessReentry> statelessReentries;
  /// The server start() built to run the start validators before binding.
  /// The first server a request needs is this one, so a runner creates no
  /// more servers than before.
  std::shared_ptr<Server> spareServer;
  /// Set when stop() takes its snapshot of the servers in
  /// beginStopOfAllServers(); cleared by start(). A server published while it
  /// is set goes through the beginning of that stop (beginStopOf()) right after
  /// its publication, so no server misses it.
  bool serversStopping = false;
  const std::optional<std::chrono::milliseconds> idleTimeout;
  const std::optional<std::size_t> maxCount;
  /// The run of tasks: the runtime its tasks go to, empty outside a run, and
  /// the scope they run in, which stays closed after its run until the next
  /// one opens. Guarded by mutex.
  std::shared_ptr<runtime::Runtime> taskRuntime;
  std::shared_ptr<::mcp::detail::AsyncScope> taskScope;
  /// The servers that are stopping, by stop id: closed sessions' servers
  /// whose asynchronous stop has not finished, and the servers a runner's
  /// stop() is stopping. Guarded by mutex.
  std::unordered_map<std::uint64_t, std::shared_ptr<Server>> stoppingServers;
  std::uint64_t lastStopId = 0;
  /// Marks the runner's own frames: the HTTP request frame, a deferred second
  /// pass and a posted notification handler hold a frame of it on their thread
  /// while they run. It is never closed and never joined; a stop() asks it
  /// whether it is called from inside the runner's work.
  ::mcp::detail::AsyncScope work;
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

struct StreamableHttpServerRunner::Impl final : public std::enable_shared_from_this<Impl>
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
  /// The stop() that ends a run holds a frame of it until it returns; a stop()
  /// that finds the run ended waits for that frame.
  ::mcp::detail::AsyncScope stopWork;
  /// Set while a stop() that ended the run runs its steps (endRun()); a stop()
  /// that finds the run ended holds its frame of stopWork for a few
  /// instructions only.
  std::atomic<bool> endingRun {false};
  /// How often a call that waits for a stop() in progress checks whether it
  /// may wait any longer.
  static constexpr std::chrono::milliseconds kStopCheckInterval {50};

  /// What a stopping server answers to an inbound request it gives up.
  static constexpr std::string_view kShuttingDown = "Server is shutting down.";

  // The runner's session registry (plan 6.8, HSV): the state machine of every
  // session, the single-server and stateless instances, the start() spare, the
  // stateless single-flight reservation, the servers still stopping and the
  // runner's tasks. Attached to the transport as its SessionDirectory. Shared:
  // the registry's onEmpty callbacks that remove a Closing session can run
  // after the runner is gone.
  std::shared_ptr<SessionRegistry> sessionRegistry;

  // Subscriptions: listen streams whose transport stream has not been created
  // yet (streamId -> owning subscription registry + listen request id). The
  // transport invokes the stream-opened handler once the stream exists and
  // the acknowledgment is queued; idle entries activate there (no sink I/O),
  // and entries with pre-buffered notifications drain as a runner task.
  mutable std::mutex pendingActivationMutex;
  std::unordered_map<std::string, std::pair<std::weak_ptr<SubscriptionRegistry>, jsonrpc::RequestId>> pendingActivations;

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
    finishClosing(session);
  }

  /// Finishes a Closing session outside the registry mutex: close the
  /// outbound gate, drop the session's transport state, and stop the server
  /// once the session's scope empties; that completion removes the registry
  /// entry.
  auto finishClosing(const std::shared_ptr<SessionRegistry::Session> &session) -> void
  {
    releaseTransportState(*session);

    const std::shared_ptr<Server> server = session->server;
    const std::shared_ptr<SessionRegistry> registry = sessionRegistry;
    session->scope.onEmpty(
      [registry, session, server]() -> void
      {
        std::optional<std::uint64_t> stopId;
        {
          // Out of the sessions and kept as stopping in one step: a runner's
          // stop() finds the server in either.
          const std::scoped_lock lock(registry->mutex);
          const auto it = registry->sessions.find(session->id);
          if (it != registry->sessions.end() && it->second == session)
          {
            registry->sessions.erase(it);
            stopId = registry->keepStoppingLocked(server);
          }
        }
        if (stopId.has_value())
        {
          stopKeptServer(registry, *server, *stopId);
        }
      });
    session->scope.close();
  }

  /// Finishes a session that already left the registry, its @p server kept
  /// as stopping under @p stopId when it has one: close the outbound gate,
  /// drop the session's transport state, and stop the server.
  auto finishRemovedSession(const SessionRegistry::Session &session, const std::shared_ptr<Server> &server, std::optional<std::uint64_t> stopId) -> void
  {
    releaseTransportState(session);
    if (stopId.has_value())
    {
      stopKeptServer(sessionRegistry, *server, *stopId);
    }
  }

  /// Closes the outbound gate of a Closing session and drops its transport
  /// state: its streams, queued messages and legacy buffers.
  /// Mutate-then-post: outside the registry mutex — the transport never sees
  /// the registry mutex.
  auto releaseTransportState(const SessionRegistry::Session &session) -> void
  {
    if (session.outboundGate != nullptr)
    {
      session.outboundGate->close();
    }
    streamableServer.removeSession(session.id);
  }

  /// Stops a server of a closed session, which no request reaches any more,
  /// without waiting on this thread: see SessionRegistry.
  static auto stopClosedServer(const std::shared_ptr<SessionRegistry> &registry, const std::shared_ptr<Server> &server) -> void
  {
    if (server == nullptr)
    {
      return;
    }
    std::uint64_t stopId = 0;
    {
      const std::scoped_lock lock(registry->mutex);
      stopId = registry->keepStoppingLocked(server);
    }
    stopKeptServer(registry, *server, stopId);
  }

  /// Starts the asynchronous stop of @p server, kept under @p stopId; its
  /// completion lets go of it.
  static auto stopKeptServer(const std::shared_ptr<SessionRegistry> &registry, Server &server, std::uint64_t stopId) -> void
  {
    try
    {
      server.core_->asyncStop(
        [weakRegistry = std::weak_ptr<SessionRegistry>(registry), stopId]() -> void
        {
          if (const std::shared_ptr<SessionRegistry> owner = weakRegistry.lock())
          {
            owner->releaseStopping(stopId);
          }
        });
    }
    catch (...)
    {
      // The stop could not be set up (an allocation failed): the server stays
      // kept, and the runner's stop() stops it.
      ::detail::suppressException();
    }
  }

  /// Discards a session whose creation failed: the entry leaves the registry,
  /// the outbound gate closes and the server stops without a wait on this
  /// thread. The session never reached the transport (its initialize did not
  /// succeed), so the removeSession() of releaseTransportState() is a no-op.
  auto abandonSession(const std::shared_ptr<SessionRegistry::Session> &session) -> void
  {
    std::shared_ptr<Server> server;
    std::optional<std::uint64_t> stopId;
    {
      const std::scoped_lock lock(sessionRegistry->mutex);
      const auto it = sessionRegistry->sessions.find(session->id);
      if (it != sessionRegistry->sessions.end() && it->second == session)
      {
        sessionRegistry->sessions.erase(it);
      }
      server = session->server;
      if (server != nullptr)
      {
        stopId = sessionRegistry->keepStoppingLocked(server);
      }
    }
    finishRemovedSession(*session, server, stopId);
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
      beginStopOf(*session->server);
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

  /// The steps of stop() that come before the HTTP runtime's stop, for one
  /// server. Its tasks are cancelled, then its pending outbound requests
  /// complete with an error and it refuses new ones
  /// (Server::cancelTasksThenStopOutboundRequests), so a handler that waits on
  /// a peer's reply returns; that step waits for the router work in flight.
  /// Then the server takes no inbound request any more and answers, with an
  /// error, each one whose handler does not run: one whose handler has not
  /// started, and one whose handler returned without answering it (a legacy
  /// handler whose future is still pending). The HTTP runtime's stop waits
  /// for the delivery of every deferred answer, so these are delivered first;
  /// a request whose handler runs is answered by that handler. The server
  /// keeps its sessions otherwise; stopAllServers() stops it afterwards.
  static auto beginStopOf(Server &server) -> void
  {
    server.core_->cancelTasksThenStopOutboundRequests();
    static_cast<void>(server.core_->router_.stopInboundRequests(kShuttingDown));
    static_cast<void>(server.core_->router_.abortAllInboundRequests(kShuttingDown));
  }

  /// beginStopOf() for every server the runner holds; a server published
  /// later gets it at its publication (serversStopping).
  // NOLINTNEXTLINE(readability-make-member-function-const) - sets the registry stopping flag and cancels the servers' tasks
  auto beginStopOfAllServers() -> void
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
        beginStopOf(*server);
      }
    }
  }

  /// Answers the requests still deferred behind the stateless server's
  /// creation with an error: the runner is stopping, so none of them
  /// survives into a later start().
  // NOLINTNEXTLINE(readability-make-member-function-const) - takes the deferred requests out of the shared registry
  auto abandonStatelessReentries() -> void
  {
    std::vector<SessionRegistry::StatelessReentry> abandoned;
    {
      const std::scoped_lock lock(sessionRegistry->mutex);
      abandoned.swap(sessionRegistry->statelessReentries);
    }

    for (const SessionRegistry::StatelessReentry &reentry : abandoned)
    {
      transport::http::StreamableRequestResult result;
      result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Server is shutting down."), reentry.request.id);
      reentry.resume(std::move(result));
    }
  }

  auto stopAllServers() -> void
  {
    std::vector<std::shared_ptr<SessionRegistry::Session>> sessions;
    std::vector<std::pair<std::uint64_t, std::shared_ptr<Server>>> stopping;
    // Destroyed after the registry mutex is released, like every server here.
    std::shared_ptr<Server> spareServer;

    {
      const std::scoped_lock lock(sessionRegistry->mutex);

      // Every session leaves the registry, and its server, the single and the
      // stateless server are kept as stopping with the closed sessions'
      // servers whose stop has not finished.
      sessions.reserve(sessionRegistry->sessions.size());
      for (auto &[sessionId, session] : sessionRegistry->sessions)
      {
        static_cast<void>(sessionId);
        if (session->state == SessionRegistry::State::kActive)
        {
          session->state = SessionRegistry::State::kClosing;
        }
        sessions.push_back(session);
        if (session->server != nullptr)
        {
          static_cast<void>(sessionRegistry->keepStoppingLocked(session->server));
        }
      }
      sessionRegistry->sessions.clear();

      for (std::shared_ptr<Server> *instance : {&sessionRegistry->singleServer, &sessionRegistry->statelessServer})
      {
        if (*instance != nullptr)
        {
          static_cast<void>(sessionRegistry->keepStoppingLocked(std::exchange(*instance, nullptr)));
        }
      }
      spareServer = std::exchange(sessionRegistry->spareServer, nullptr);

      // Every server kept as stopping is taken, the closed sessions' servers
      // whose asynchronous stop has not finished included.
      stopping.assign(sessionRegistry->stoppingServers.begin(), sessionRegistry->stoppingServers.end());
    }

    // The runner's tasks: none starts any more.
    const std::shared_ptr<::mcp::detail::AsyncScope> taskScope = sessionRegistry->closeTasks();

    abandonStatelessReentries();

    // Close every session's outbound gate and drop its transport state
    // outside the registry mutex. The entries are already out of the
    // registry, so a deferred onEmpty callback of one of these sessions is a
    // no-op.
    for (const auto &session : sessions)
    {
      releaseTransportState(*session);
    }

    // The servers stop on this thread, waiting for their work, the closed
    // sessions' servers whose asynchronous stop has not finished included.
    for (const std::pair<std::uint64_t, std::shared_ptr<Server>> &entry : stopping)
    {
      SessionRegistry::stopQuietly(*entry.second);
    }
    for (const std::pair<std::uint64_t, std::shared_ptr<Server>> &entry : stopping)
    {
      sessionRegistry->releaseStopping(entry.first);
    }

    // The tasks that run (an activation) end before the runner's stop returns
    // or its transport goes.
    if (taskScope != nullptr)
    {
      taskScope->join();
    }
  }

  /// Ends the run, or waits until the stop() that ends it has returned. A call
  /// made from inside the runner's work (isCallingThreadInside()) while another
  /// stop() is in progress returns at once instead: that stop waits for the
  /// work the call is made from. So does a call made on one of the runtime's own
  /// threads once the runtime is shut down, as soon as it finds it shut down:
  /// that stop waits until those threads are joined. False for such a call,
  /// true otherwise.
  auto stop() noexcept -> bool
  {
    {
      // Entered before the run is marked ended: a call that finds the run
      // ended while the call that ended it still runs finds this frame too.
      const std::optional<::mcp::detail::AsyncScope::Invocation> stopping = stopWork.tryEnter();
      if (running.exchange(false))
      {
        endingRun.store(true);
        endRun();
        endingRun.store(false);
        return true;
      }
    }
    if (isCallingThreadInside())
    {
      return false;
    }
    for (bool returned = stopWork.join(std::chrono::milliseconds {0}); !returned; returned = stopWork.join(kStopCheckInterval))
    {
      if (transport::http::HttpServerRuntimeAccess::runsOnThreadOfShutDownRuntime(runtime))
      {
        return false;
      }
    }
    return true;
  }

  /// The steps of the stop() that ends the run.
  auto endRun() noexcept -> void
  {
    // A handler that waits on a peer's reply would keep the runtime's wait for
    // it, and the request it answers, open: end those waits first, after the
    // tasks of the waiting task workers are cancelled. A request whose handler
    // does not run, and one deferred behind the stateless server's creation,
    // is answered now for the same reason: the runtime's stop waits for its
    // answer.
    try
    {
      beginStopOfAllServers();
      abandonStatelessReentries();
    }
    catch (...)
    {
      ::detail::suppressException();
    }

    runtime.stop();

    // Stop all server instances (stop() is noexcept: an exception, e.g. an
    // allocation failure, would otherwise terminate the process)
    try
    {
      stopAllServers();
    }
    catch (...)
    {
      ::detail::suppressException();
    }
  }

  /// Waits until a stop() in progress has returned: it still uses the state a
  /// start() resets. Throws std::logic_error instead when called by that stop(),
  /// or from inside the work it waits for (isCallingThreadInside()) while it
  /// ends the run, and std::runtime_error once the runtime is shut down when
  /// called on one of the runtime's own threads: that stop() waits until those
  /// threads are joined.
  auto awaitStopInProgress() -> void
  {
    if (stopWork.isCurrentThreadActive())
    {
      throw std::logic_error(std::string(kName) + "::start: called by a stop() in progress");
    }
    for (bool returned = stopWork.join(std::chrono::milliseconds {0}); !returned; returned = stopWork.join(kStopCheckInterval))
    {
      if (endingRun.load() && isCallingThreadInside())
      {
        throw std::logic_error(std::string(kName) + "::start: called from inside the work of a stop() in progress");
      }
      if (transport::http::HttpServerRuntimeAccess::runsOnThreadOfShutDownRuntime(runtime))
      {
        throw std::runtime_error(std::string(kName) + "::start: the runtime is shut down");
      }
    }
  }

  /// True when the calling thread runs work of this runner that a stop() waits
  /// for, or that it may need: one of the runner's own frames
  /// (SessionRegistry::work), a handler frame of the HTTP runtime (a request
  /// frame or a deferred continuation, also while the runtime reports what it
  /// threw), an I/O thread of the runtime the HTTP runtime runs on, a runner
  /// task, or work of a server the runner holds - a handler or callback of its
  /// router, or its task work. The HTTP runtime's own lock is taken before the
  /// registry mutex, never under it.
  auto isCallingThreadInside() const -> bool
  {
    if (sessionRegistry->work.isCurrentThreadActive() || transport::http::HttpServerRuntimeAccess::holdsHandlerFrame(runtime)
        || transport::http::HttpServerRuntimeAccess::runsOnIoThread(runtime))
    {
      return true;
    }
    const auto runsWorkOf = [](const std::shared_ptr<Server> &server) -> bool { return server != nullptr && server->core_->isCallingThreadInside(); };
    const std::scoped_lock lock(sessionRegistry->mutex);
    if (sessionRegistry->taskScope != nullptr && sessionRegistry->taskScope->isCurrentThreadActive())
    {
      return true;
    }
    for (const auto &[sessionId, session] : sessionRegistry->sessions)
    {
      static_cast<void>(sessionId);
      if (runsWorkOf(session->server))
      {
        return true;
      }
    }
    for (const auto &[stopId, server] : sessionRegistry->stoppingServers)
    {
      static_cast<void>(stopId);
      if (runsWorkOf(server))
      {
        return true;
      }
    }
    return runsWorkOf(sessionRegistry->singleServer) || runsWorkOf(sessionRegistry->statelessServer) || runsWorkOf(sessionRegistry->spareServer);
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
    // state; the server stops without a wait on this thread.
    for (const auto &session : closing)
    {
      finishClosing(session);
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
    std::optional<std::uint64_t> expiredStopId;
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
            expiredStopId = sessionRegistry->keepStoppingLocked(session->server);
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
      finishRemovedSession(*expired, expired->server, expiredStopId);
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
  /// and cannot defer (notifications, responses). The request path uses
  /// loadStatelessServerForRequest, which defers instead of waiting (ruling 5:
  /// the request path never blocks on the publication). A creation either form
  /// makes re-enters the requests deferred behind it.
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

    return createStatelessServerThenReenter();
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
      beginStopOf(*published);
    }
    return published;
  }

  /// The creator's exits: after the creation succeeded or failed, the
  /// requests deferred behind it are re-entered - on success they proceed
  /// with the published server, on failure the first retries the creation.
  /// Rethrows the failure of the creation.
  ///
  /// The re-entry recursion (a re-entered request may become the next
  /// creator) ends: each deferred request is re-entered once, and only a
  /// failed creation makes one of them create again.
  // NOLINTNEXTLINE(misc-no-recursion) - bounded, see above
  auto createStatelessServerThenReenter() -> std::shared_ptr<Server>
  {
    std::shared_ptr<Server> published;
    std::exception_ptr failure;
    try
    {
      published = createAndPublishStatelessServer();
    }
    catch (...)
    {
      failure = std::current_exception();
    }

    runStatelessReentries();
    if (failure != nullptr)
    {
      std::rethrow_exception(failure);
    }
    return published;
  }

  /// Re-enters the dispatch of the requests deferred while the stateless
  /// server was being created. A returned error result (the retry failed) is
  /// delivered through the resume, a deferred one (the kickoff) by the
  /// completion.
  // NOLINTNEXTLINE(misc-no-recursion) - bounded, see createStatelessServerThenReenter
  auto runStatelessReentries() -> void
  {
    std::vector<SessionRegistry::StatelessReentry> reentries;
    {
      const std::scoped_lock lock(sessionRegistry->mutex);
      reentries.swap(sessionRegistry->statelessReentries);
    }
    for (const SessionRegistry::StatelessReentry &reentry : reentries)
    {
      std::optional<transport::http::StreamableRequestResult> result = handleDeferrableRequest(reentry.context, reentry.request, reentry.resume);
      if (result.has_value())
      {
        reentry.resume(std::move(*result));
      }
    }
  }

  /// The request-path form of loadStatelessServer (ruling 5): returns the
  /// published server, or - when another thread is creating it - defers the
  /// request behind the creation and returns nullptr, so the request does not
  /// block its thread on the publication condition variable.
  // NOLINTNEXTLINE(misc-no-recursion) - bounded, see createStatelessServerThenReenter
  auto loadStatelessServerForRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, const transport::http::StreamableRequestResume &resume)
    -> std::shared_ptr<Server>
  {
    {
      const std::scoped_lock lock(sessionRegistry->mutex);
      if (sessionRegistry->statelessServer != nullptr)
      {
        return sessionRegistry->statelessServer;
      }
      if (sessionRegistry->statelessCreating)
      {
        sessionRegistry->statelessReentries.push_back(SessionRegistry::StatelessReentry {context, request, resume});
        return nullptr;
      }
      sessionRegistry->statelessCreating = true;
    }

    // This request is the creator: the factory and start() run outside every
    // lock (row G-24).
    return createStatelessServerThenReenter();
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
  // NOLINTNEXTLINE(misc-no-recursion) - bounded, see createStatelessServerThenReenter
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

  /// Subscriptions: transport seam invoked, with no transport lock held, once
  /// a modern request-scoped stream exists and its acknowledgment is queued.
  /// Idle entries activate synchronously without touching the transport; an
  /// entry that already buffered pre-activation notifications transitions to
  /// activating here and drains as a runner task on the handler executor.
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
      sessionRegistry->runTask(
        [handle = transportHandle, streamId]() -> void
        { static_cast<void>(handle->use([&streamId](transport::http::StreamableHttpServer &server) -> bool { return server.terminateStream(streamId); })); });
      return;
    }

    if (!registry->activateIfIdle(requestId, std::string_view(streamId)))
    {
      sessionRegistry->runTask(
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
  /// when the handler completes or when the server stops - the router's
  /// destroy fails in-flight requests. It holds the runner state weakly: once
  /// the state is gone, the runner's stop has stopped the new session's
  /// server, and only the answer is left to deliver.
  auto kickOffServerRequest(const std::shared_ptr<Server> &server,
                            const jsonrpc::RequestContext &context,
                            const jsonrpc::Request &request,
                            const transport::http::StreamableRequestResume &resume,
                            const std::shared_ptr<SessionRegistry::Session> &newSession) -> void
  {
    const jsonrpc::RequestId requestId = request.id;
    ::mcp::detail::Completion<jsonrpc::Response> completion(
      [weakRunner = weak_from_this(), resume, requestId, newSession, server](::mcp::detail::Completion<jsonrpc::Response>::Result result) -> void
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
        // commits it. A commit that races stop() stops the server without a
        // wait on this thread.
        const std::shared_ptr<Impl> runner = newSession != nullptr ? weakRunner.lock() : nullptr;
        if (runner != nullptr)
        {
          const bool isError = !streamableResult.response.has_value() || std::holds_alternative<jsonrpc::ErrorResponse>(*streamableResult.response);
          if (isError)
          {
            runner->abandonSession(newSession);
          }
          else if (!runner->commitSession(newSession))
          {
            stopClosedServer(runner->sessionRegistry, server);
          }
        }

        resume(std::move(streamableResult));
      });
    server->core_->asyncHandleRequest(context, request, std::move(completion));
  }

  // NOLINTNEXTLINE(readability-function-cognitive-complexity, misc-no-recursion) - the recursion is bounded, see createStatelessServerThenReenter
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
          beginStopOf(*candidate);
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
    const auto registry = sessionRegistry;
    const auto errorReporter = options.transportOptions.http.errorReporter;
    boost::asio::post(asioRuntime->handlerExecutor(),
                      [handle, registry, server, context, notification, errorReporter]() -> void
                      {
                        try
                        {
                          const std::optional<::mcp::detail::AsyncScope::Invocation> marked = registry->work.tryEnter();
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
  // Value-initialised through the options' own constructor: brace initialisation would
  // initialise the deprecated pool fields at this site.
  : StreamableHttpServerRunner(std::move(serverFactory), StreamableHttpServerRunnerOptions())
{
}

StreamableHttpServerRunner::StreamableHttpServerRunner(ServerFactory serverFactory, StreamableHttpServerRunnerOptions options)
  : impl_(std::make_shared<Impl>(std::move(serverFactory), std::move(options)))
{
}

StreamableHttpServerRunner::~StreamableHttpServerRunner()
{
  // A moved-from runner owns no state. A destruction made from inside the
  // runner's work while another stop() is in progress leaves the servers to
  // that stop, which waits for the work the destruction runs in.
  if (!impl_ || !impl_->stop())
  {
    return;
  }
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
    if (impl_ && impl_->stop())
    {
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
  // A stop() marks its frame before it marks the run ended: one that ended the
  // run is found here, also when it still runs.
  impl_->awaitStopInProgress();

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

  // The callbacks hold the state weakly, not this runner object: a move hands
  // the state, which owns the transport and the runtime that hold them, to
  // another runner object, and the transport's own state may outlive the
  // runner's while a request still runs on it. A callback holds the state while
  // it runs and does nothing once the state is gone.
  const std::weak_ptr<Impl> weakImpl = impl_;

  // Set up handlers on the streamable server
  impl_->streamableServer.setDeferrableRequestHandler(
    [weakImpl](const jsonrpc::RequestContext &context,
               const jsonrpc::Request &request,
               const transport::http::StreamableRequestResume &resume) -> std::optional<transport::http::StreamableRequestResult>
    {
      const std::shared_ptr<Impl> impl = weakImpl.lock();
      if (impl == nullptr)
      {
        transport::http::StreamableRequestResult result;
        result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Internal error"), request.id);
        return result;
      }
      return impl->handleDeferrableRequest(context, request, resume);
    });

  impl_->streamableServer.setNotificationHandler(
    [weakImpl](const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> bool
    {
      const std::shared_ptr<Impl> impl = weakImpl.lock();
      return impl != nullptr && impl->handleNotification(context, notification);
    });

  impl_->streamableServer.setResponseHandler(
    [weakImpl](const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool
    {
      const std::shared_ptr<Impl> impl = weakImpl.lock();
      return impl != nullptr && impl->handleResponse(context, response);
    });

  // Subscriptions: activate listen-stream registry entries once the transport
  // has created the request-scoped stream and queued the acknowledgment, and
  // cancel them as soon as their stream's reader goes away.
  impl_->streamableServer.setStreamOpenedHandler(
    [weakImpl](const std::string &streamId) -> void
    {
      if (const std::shared_ptr<Impl> impl = weakImpl.lock(); impl != nullptr)
      {
        impl->onStreamOpened(streamId);
      }
    });
  impl_->streamableServer.setStreamClosedHandler(
    [weakImpl](const std::string &streamId) -> void
    {
      if (const std::shared_ptr<Impl> impl = weakImpl.lock(); impl != nullptr)
      {
        impl->onStreamClosed(streamId);
      }
    });

  // What follows every answered HTTP request. The deferred form runs it from a
  // continuation that may outlive the request, so it takes the request's answered
  // method and session header - copied when the resume is built, while the request is
  // alive - instead of the request itself: a weak request capture that skipped the
  // eviction made the behavior depend on when the request was reclaimed, and a strong
  // one closed the settle-record cycle (row G-79, LeakSanitizer).
  const auto afterResponse = [weakImpl](transport::http::ServerRequestMethod answeredMethod,
                                        const std::optional<std::string> &answeredSessionHeader,
                                        const transport::http::ServerResponse &response) -> void
  {
    const std::shared_ptr<Impl> impl = weakImpl.lock();
    if (impl == nullptr)
    {
      return;
    }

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
  impl_->runtime.setFrameHoldingDeferrableRequestHandler(
    [weakImpl, afterResponse](const std::shared_ptr<const transport::http::ServerRequest> &request,
                              const transport::http::HttpResumeFunction &resume) -> std::optional<transport::http::ServerResponse>
    {
      // The request's frame holds the state until it returns: the scopes
      // resolver, the token verifier and route handlers run on it as user code
      // and may release the last runner handle, which stops the runner while
      // this frame still goes on through its transport. A frame always finds
      // the state: the runtime starts none once stop() closed it, and the
      // state's owner stops it before letting go.
      const std::shared_ptr<Impl> impl(weakImpl);
      // Marks this thread as running the runner's work while the request's frame runs.
      const std::optional<::mcp::detail::AsyncScope::Invocation> marked = impl->sessionRegistry->work.tryEnter();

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
      const transport::http::HttpResumeFunction resumeThenCleanUp =
        [answeredMethod, answeredSessionHeader, resume, afterResponse](transport::http::HttpResponseContinuation continuation) -> void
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
  impl_->runtime.setGuardedSecondPassHop(
    [transportHandle = impl_->transportHandle, registry = impl_->sessionRegistry](std::function<void()> body)
    {
      const std::optional<::mcp::detail::AsyncScope::Invocation> marked = registry->work.tryEnter();
      transportHandle->use(
        [body = std::move(body)](transport::http::StreamableHttpServer &) -> bool
        {
          body();
          return true;
        });
    });

  // Start the runtime; the runner's tasks run on the runtime it resolved.
  impl_->runtime.start();
  impl_->sessionRegistry->openTasks(impl_->runtime.effectiveRuntime());
  impl_->running.store(true);
}

auto StreamableHttpServerRunner::stop() noexcept -> void
{
  // The state, not this object, for the whole call: work this call waits for
  // may destroy the runner meanwhile.
  if (const std::shared_ptr<Impl> impl = impl_; impl != nullptr)
  {
    static_cast<void>(impl->stop());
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
