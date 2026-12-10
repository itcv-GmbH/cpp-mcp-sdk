#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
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

  struct SessionEntry
  {
    std::shared_ptr<Server> server;
    std::shared_ptr<SessionOutboundGate> outboundGate;
    std::chrono::steady_clock::time_point lastActivity;
  };

  ServerFactory serverFactory;
  StreamableHttpServerRunnerOptions options;
  transport::http::StreamableHttpServer streamableServer;
  transport::http::HttpServerRuntime runtime;
  std::shared_ptr<TransportHandle> transportHandle = std::make_shared<TransportHandle>(streamableServer);
  std::atomic<bool> running {false};

  // The server start() built to run the start validators before binding.
  // The first server a request needs is this one, so a runner creates no
  // more servers than before (guarded by spareMutex).
  std::mutex spareMutex;
  std::shared_ptr<Server> spareServer;

  // Per-session server instances (used when requireSessionId == true)
  std::map<std::string, SessionEntry> sessionServers;

  // Single server instance (used when requireSessionId == false)
  std::shared_ptr<Server> singleServer;

  // Subscriptions: listen streams whose transport stream has not been created
  // yet (streamId -> owning subscription registry + listen request id). The
  // transport invokes the stream-opened handler once the stream exists and
  // the acknowledgment is queued; idle entries activate immediately under the
  // transport lock (no sink I/O), and entries with pre-buffered notifications
  // drain asynchronously on completionPool.
  mutable std::mutex pendingActivationMutex;
  std::unordered_map<std::string, std::pair<std::weak_ptr<SubscriptionRegistry>, jsonrpc::RequestId>> pendingActivations;
  // Single shared server instance for stateless ("modern", 2026-07-28+)
  // requests. Modern requests are dispatched per request by their carried
  // revision and never create sessions; one instance serves all modern
  // peers concurrently (the runner also owns the shared completion/timeout
  // pools, so worker counts stay O(1)).
  std::shared_ptr<Server> statelessServer;

  // Shared thread pools — O(1) thread count regardless of session count
  std::shared_ptr<boost::asio::thread_pool> completionPool;

  mutable std::mutex sessionMutex;

  // Set (under sessionMutex) when stop() takes its snapshot of the servers
  // in cancelTasksThenStopOutboundRequestsOfAllServers(); cleared by start().
  // A server published while it is set gets the same treatment right after
  // its publication, so no server misses it.
  bool serversStopping = false;

  // Dedicated lazy pool for stopping evicted/deleted per-session servers off
  // the HTTP I/O threads so joining a session's task workers never stalls
  // unrelated sessions. Joined during stopAllServers() before transport teardown.
  std::mutex stopPoolMutex;
  bool stopPoolShutDown = false;
  std::unique_ptr<boost::asio::thread_pool> sessionStopPool;

  auto scheduleServerStop(std::shared_ptr<Server> server) -> void
  {
    if (!server)
    {
      return;
    }

    bool runInline = false;
    {
      const std::scoped_lock lock(stopPoolMutex);
      if (stopPoolShutDown)
      {
        runInline = true;
      }
      else
      {
        if (!sessionStopPool)
        {
          sessionStopPool = std::make_unique<boost::asio::thread_pool>(kSessionStopWorkerCount);
        }
        boost::asio::post(*sessionStopPool,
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

  auto removeServer(const std::string &sessionId) -> void
  {
    std::shared_ptr<Server> serverToStop;
    std::shared_ptr<SessionOutboundGate> gateToClose;
    {
      const std::scoped_lock lock(sessionMutex);
      const auto it = sessionServers.find(sessionId);
      if (it != sessionServers.end())
      {
        serverToStop = std::move(it->second.server);
        gateToClose = std::move(it->second.outboundGate);
        sessionServers.erase(it);
      }
    }

    // Close the session's outbound gate before removing transport state so
    // nothing its still-stopping server emits can re-create pending queues
    // or deliver stale notifications to a later session.
    if (gateToClose)
    {
      gateToClose->close();
    }

    // Clear transport-level session/stream state immediately so subsequent
    // requests see 404 without waiting on offloaded task-worker joins.
    streamableServer.removeSession(sessionId);

    // Offload server->stop() off the HTTP worker thread so joining any
    // in-flight task workers cannot stall other sessions.
    scheduleServerStop(std::move(serverToStop));
  }

  auto removeServer(const std::optional<std::string> &sessionId) -> void
  {
    if (sessionId.has_value())
    {
      removeServer(*sessionId);
    }
  }

  /// Cancels the tasks of every server the runner holds, then completes
  /// their pending outbound requests with an error and makes them refuse new
  /// ones (Server::cancelTasksThenStopOutboundRequests), so a handler that
  /// waits on a peer's reply on an HTTP I/O thread returns and the runtime
  /// can join that thread. Servers keep serving otherwise, except that they
  /// start no new task worker; stopAllServers() stops them afterwards.
  auto cancelTasksThenStopOutboundRequestsOfAllServers() -> void
  {
    std::vector<std::shared_ptr<Server>> servers;
    {
      const std::scoped_lock lock(sessionMutex);
      serversStopping = true;
      servers.reserve(sessionServers.size() + 3);
      for (const auto &pair : sessionServers)
      {
        servers.push_back(pair.second.server);
      }
      servers.push_back(singleServer);
      servers.push_back(statelessServer);
    }

    {
      const std::scoped_lock lock(spareMutex);
      servers.push_back(spareServer);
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
    std::vector<std::shared_ptr<Server>> serversToStop;
    std::vector<std::shared_ptr<SessionOutboundGate>> gatesToClose;
    std::shared_ptr<Server> singleServerToStop;
    std::shared_ptr<Server> statelessServerToStop;
    std::unique_ptr<boost::asio::thread_pool> stopPoolToJoin;

    {
      const std::scoped_lock lock(sessionMutex);

      // Collect all per-session servers and their outbound gates
      serversToStop.reserve(sessionServers.size());
      gatesToClose.reserve(sessionServers.size());
      for (auto &pair : sessionServers)
      {
        serversToStop.push_back(std::move(pair.second.server));
        gatesToClose.push_back(std::move(pair.second.outboundGate));
      }
      sessionServers.clear();

      // Collect single server
      singleServerToStop = singleServer;
      singleServer.reset();

      // Collect stateless server
      statelessServerToStop = statelessServer;
      statelessServer.reset();
    }

    {
      const std::scoped_lock lock(spareMutex);
      spareServer.reset();
    }

    {
      const std::scoped_lock lock(stopPoolMutex);
      stopPoolShutDown = true;
      stopPoolToJoin = std::move(sessionStopPool);
    }

    // Close per-session outbound gates before stopping servers outside lock
    for (const auto &gate : gatesToClose)
    {
      if (gate)
      {
        gate->close();
      }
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
    if (stopPoolToJoin)
    {
      stopPoolToJoin->join();
    }
  }
  /// Evict idle and/or over-capacity sessions.
  /// @param excludeSessionId When set, that session is never idle-evicted or LRU-evicted
  ///        (used for the session currently being served so a concurrent request cannot
  ///        kill it between lookup and handler dispatch).
  /// @param targetMax When set, LRU-evict down to this count instead of options.maxSessionCount.
  ///        Used to free a slot before accepting a new session (targetMax = maxSessionCount - 1).
  // NOLINTNEXTLINE(readability-function-cognitive-complexity)
  auto evictStaleSessions(const std::optional<std::string> &excludeSessionId = std::nullopt, std::optional<std::size_t> targetMax = std::nullopt) -> void
  {
    const bool hasIdleTimeout = options.idleSessionTimeout.has_value();
    const std::optional<std::size_t> effectiveMax = targetMax.has_value() ? targetMax : options.maxSessionCount;
    const bool hasMaxCount = effectiveMax.has_value();

    if (!hasIdleTimeout && !hasMaxCount)
    {
      return;
    }

    struct EvictedSession
    {
      std::string sessionId;
      std::shared_ptr<Server> server;
      std::shared_ptr<SessionOutboundGate> outboundGate;
    };

    const auto now = std::chrono::steady_clock::now();
    std::vector<EvictedSession> evictedServers;

    {
      const std::scoped_lock lock(sessionMutex);

      // Phase 1: Collect idle-expired sessions (never the excluded active session)
      if (hasIdleTimeout)
      {
        for (auto it = sessionServers.begin(); it != sessionServers.end();)
        {
          if (excludeSessionId.has_value() && it->first == *excludeSessionId)
          {
            ++it;
            continue;
          }

          const auto idleDuration = now - it->second.lastActivity;
          if (idleDuration >= *options.idleSessionTimeout)
          {
            evictedServers.push_back(EvictedSession {it->first, std::move(it->second.server), std::move(it->second.outboundGate)});
            it = sessionServers.erase(it);
          }
          else
          {
            ++it;
          }
        }
      }

      // Phase 2: If still over capacity, evict LRU excess (skip excluded session)
      if (hasMaxCount && sessionServers.size() > *effectiveMax)
      {
        const std::size_t excess = sessionServers.size() - *effectiveMax;

        std::vector<std::pair<std::string, std::chrono::steady_clock::time_point>> sorted;
        sorted.reserve(sessionServers.size());
        for (const auto &[sessionId, entry] : sessionServers)
        {
          if (excludeSessionId.has_value() && sessionId == *excludeSessionId)
          {
            continue;
          }
          sorted.emplace_back(sessionId, entry.lastActivity);
        }

        // Only the oldest `excess` entries are needed
        if (sorted.size() > excess)
        {
          std::partial_sort(sorted.begin(),
                            sorted.begin() + static_cast<std::ptrdiff_t>(excess),
                            sorted.end(),
                            [](const auto &left, const auto &right) -> bool { return left.second < right.second; });
        }
        else
        {
          std::sort(sorted.begin(), sorted.end(), [](const auto &left, const auto &right) -> bool { return left.second < right.second; });
        }

        for (std::size_t i = 0; i < excess && i < sorted.size(); ++i)
        {
          const auto mapIt = sessionServers.find(sorted[i].first);
          if (mapIt != sessionServers.end())
          {
            evictedServers.push_back(EvictedSession {mapIt->first, std::move(mapIt->second.server), std::move(mapIt->second.outboundGate)});
            sessionServers.erase(mapIt);
          }
        }
      }
    }  // release sessionMutex

    // Close each evicted session's outbound gate before removing transport
    // state, then offload server stop so HTTP threads never stall on joins.
    for (auto &evicted : evictedServers)
    {
      if (evicted.outboundGate)
      {
        evicted.outboundGate->close();
      }
      streamableServer.removeSession(evicted.sessionId);
      scheduleServerStop(std::move(evicted.server));
    }
  }

  /// Resolve an existing per-session server under the session mutex.
  /// Applies idle expiry for this session before refreshing lastActivity so an
  /// already-expired session is not revived by the request that discovered it.
  /// Returns nullptr when the session is missing or idle-expired (and removed).
  auto resolveExistingSession(const std::string &sessionId) -> std::shared_ptr<Server>
  {
    std::shared_ptr<Server> expiredServer;
    std::shared_ptr<SessionOutboundGate> expiredGate;
    {
      const std::scoped_lock lock(sessionMutex);
      const auto it = sessionServers.find(sessionId);
      if (it == sessionServers.end())
      {
        return nullptr;
      }

      if (options.idleSessionTimeout.has_value())
      {
        const auto idleDuration = std::chrono::steady_clock::now() - it->second.lastActivity;
        if (idleDuration >= *options.idleSessionTimeout)
        {
          expiredServer = std::move(it->second.server);
          expiredGate = std::move(it->second.outboundGate);
          sessionServers.erase(it);
        }
      }

      if (!expiredServer)
      {
        it->second.lastActivity = std::chrono::steady_clock::now();
        return it->second.server;
      }
    }

    // Finish idle-expiry cleanup outside the lock without stalling HTTP threads.
    if (expiredGate)
    {
      expiredGate->close();
    }
    streamableServer.removeSession(sessionId);
    scheduleServerStop(std::move(expiredServer));
    return nullptr;
  }

  auto loadSingleServer() -> std::shared_ptr<Server>
  {
    const std::scoped_lock lock(sessionMutex);
    return singleServer;
  }

  /// Returns the shared stateless ("modern") server instance, creating and
  /// publishing it race-safely on first use. One instance serves all modern
  /// requests concurrently; server-side outbound messages target the
  /// request-scoped SSE stream via context.streamId when set, else fall back
  /// to session-keyed delivery.
  auto loadStatelessServer() -> std::shared_ptr<Server>
  {
    // Single-flight creation: the factory may be expensive and must run
    // exactly once (the concurrency suite asserts factoryCount == 1 under 8
    // simultaneous first requests). Constructing and starting under
    // sessionMutex is what guarantees that; the critical section covers only
    // the one-time bootstrap, never steady-state request handling.
    std::shared_ptr<Server> published;
    bool publishedWhileStopping = false;
    {
      const std::scoped_lock lock(sessionMutex);
      if (statelessServer)
      {
        return statelessServer;
      }

      auto candidate = createServerWithSharedPools();
      candidate->setOutboundMessageSender(
        [handle = transportHandle](const jsonrpc::RequestContext &msgContext, const jsonrpc::Message &message) -> void
        {
          // Server-initiated messages are best-effort: a stream that is gone
          // (terminated, expired, overflowed) or a closed runner drops them.
          static_cast<void>(handle->use(
            [&msgContext, &message](transport::http::StreamableHttpServer &server) -> bool
            {
              if (msgContext.streamId.has_value())
              {
                return server.enqueueServerMessageToStream(*msgContext.streamId, message);
              }

              return server.enqueueServerMessage(message, msgContext.sessionId);
            }));
        });

      // Start BEFORE publishing so concurrent handlers never observe an unstarted server.
      candidate->start();
      statelessServer = std::move(candidate);
      published = statelessServer;
      publishedWhileStopping = serversStopping;
    }

    if (publishedWhileStopping)
    {
      published->core_->cancelTasksThenStopOutboundRequests();
    }
    return published;
  }

  /// The server for the next session, single or stateless instance: the one
  /// start() validated if it is still unused, otherwise a new one.
  auto createServerWithSharedPools() -> std::shared_ptr<Server>
  {
    {
      const std::scoped_lock lock(spareMutex);
      if (spareServer)
      {
        return std::exchange(spareServer, nullptr);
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
  auto handleListenStreamRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> transport::http::StreamableRequestResult
  {
    transport::http::StreamableRequestResult result;

    const std::shared_ptr<Server> statelessServerInstance = loadStatelessServer();
    if (!statelessServerInstance)
    {
      result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Server unavailable"), request.id);
      return result;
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
      const std::scoped_lock lock(sessionMutex);
      server = statelessServer;
    }

    if (server && server->subscriptionRegistry())
    {
      static_cast<void>(server->subscriptionRegistry()->cancelStream(streamId));
    }
  }

  // NOLINTNEXTLINE(readability-function-cognitive-complexity)
  auto handleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> transport::http::StreamableRequestResult
  {
    transport::http::StreamableRequestResult result;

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
          return handleListenStreamRequest(context, request);
        }

        const std::shared_ptr<Server> statelessServerInstance = loadStatelessServer();
        if (const std::optional<std::string> violation = statelessServerInstance->validateRequestHeaders(context, request); violation.has_value())
        {
          result.response = jsonrpc::makeErrorResponse(jsonrpc::makeHeaderMismatchError(std::nullopt, *violation), request.id);
          return result;
        }
        result.response = statelessServerInstance->handleRequest(context, request).get();
        return result;
      }

      const bool isInitializeRequest = (request.method == "initialize");
      std::shared_ptr<Server> server;

      if (requireSessionId)
      {
        if (!routingSessionId.has_value())
        {
          result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Session ID is required"), request.id);
          return result;
        }

        // Prefer existing session: resolve under lock (idle-expiry + activity refresh)
        // before opportunistic eviction of *other* sessions.
        server = resolveExistingSession(*routingSessionId);
        if (server)
        {
          evictStaleSessions(routingSessionId);
          result.response = server->handleRequest(context, request).get();
          return result;
        }

        // New session path — only initialize may create
        if (!isInitializeRequest)
        {
          // Evict other stale sessions, then report missing/expired session
          evictStaleSessions();
          result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Session not initialized"), request.id);
          return result;
        }

        // maxSessionCount == 0 means "deny all new sessions"
        if (options.maxSessionCount.has_value() && *options.maxSessionCount == 0)
        {
          result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Maximum session count reached"), request.id);
          return result;
        }

        // Free a slot when already at capacity (LRU down to max-1), then create
        if (options.maxSessionCount.has_value())
        {
          evictStaleSessions(std::nullopt, *options.maxSessionCount > 0 ? std::optional<std::size_t>(*options.maxSessionCount - 1) : std::optional<std::size_t>(0));
          {
            const std::scoped_lock lock(sessionMutex);
            if (sessionServers.size() >= *options.maxSessionCount)
            {
              result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Maximum session count reached"), request.id);
              return result;
            }
          }
        }
        else
        {
          evictStaleSessions();
        }

        // Transactional create: build/start/initialize outside the map, commit on success
        server = createServerWithSharedPools();
        const auto outboundGate = std::make_shared<SessionOutboundGate>(transportHandle);
        server->setOutboundMessageSender(
          [handle = outboundGate, sessionId = *routingSessionId](const jsonrpc::RequestContext &msgContext, const jsonrpc::Message &message) -> void
          {
            // NOLINTNEXTLINE(misc-const-correctness)
            std::optional<std::string> targetSessionId = msgContext.sessionId.has_value() ? msgContext.sessionId : sessionId;
            // Server-initiated messages are best-effort.
            static_cast<void>(
              handle->use([&message, &targetSessionId](transport::http::StreamableHttpServer &server) -> bool { return server.enqueueServerMessage(message, targetSessionId); }));
          });

        server->start();

        try
        {
          result.response = server->handleRequest(context, request).get();
        }
        catch (...)
        {
          outboundGate->close();
          try
          {
            server->stop();
          }
          catch (...)
          {
            ::detail::suppressException();
          }
          throw;
        }

        if (!result.response.has_value() || std::holds_alternative<jsonrpc::ErrorResponse>(*result.response))
        {
          outboundGate->close();
          try
          {
            server->stop();
          }
          catch (...)
          {
            ::detail::suppressException();
          }
          return result;
        }

        // Commit only if no other thread won the race for this session id.
        // If concurrent creates pushed us over max, roll our insert back.
        bool committed = false;
        bool overCapacity = false;
        bool publishedWhileStopping = false;
        {
          const std::scoped_lock lock(sessionMutex);
          auto [it, inserted] = sessionServers.try_emplace(*routingSessionId, SessionEntry {server, outboundGate, std::chrono::steady_clock::now()});
          committed = inserted;
          if (inserted && options.maxSessionCount.has_value() && sessionServers.size() > *options.maxSessionCount)
          {
            sessionServers.erase(it);
            overCapacity = true;
            committed = false;
          }
          publishedWhileStopping = committed && serversStopping;
        }

        if (publishedWhileStopping)
        {
          server->core_->cancelTasksThenStopOutboundRequests();
        }

        if (!committed)
        {
          outboundGate->close();
          try
          {
            server->stop();
          }
          catch (...)
          {
            ::detail::suppressException();
          }
          if (overCapacity)
          {
            result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Maximum session count reached"), request.id);
          }
        }
        return result;
      }

      // --- Single-server mode ---
      server = loadSingleServer();
      if (!server)
      {
        if (!isInitializeRequest)
        {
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
          const std::scoped_lock lock(sessionMutex);
          if (singleServer)
          {
            // Another thread published first — use theirs and discard ours
            server = singleServer;
          }
          else
          {
            singleServer = candidate;
            server = candidate;
            publishedWhileStopping = serversStopping;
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

      result.response = server->handleRequest(context, request).get();
    }
    catch (const std::exception &error)
    {
      // The reason (for example a start validator refusing a server) goes to
      // the operator, not to the peer.
      sdk::reportError(options.transportOptions.http.errorReporter, kName, error.what());
      result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Internal error"), request.id);
    }

    return result;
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
        statelessServerInstance->handleNotification(context, notification);
        return true;
      }

      std::shared_ptr<Server> server;

      if (requireSessionId)
      {
        if (!routingSessionId.has_value())
        {
          return false;
        }

        server = resolveExistingSession(*routingSessionId);
        if (!server)
        {
          evictStaleSessions();
          return false;
        }
        evictStaleSessions(routingSessionId);
      }
      else
      {
        server = loadSingleServer();
        if (!server)
        {
          return false;
        }
      }

      server->handleNotification(context, notification);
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

        server = resolveExistingSession(*routingSessionId);
        if (!server)
        {
          evictStaleSessions();
          return false;
        }
        evictStaleSessions(routingSessionId);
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

  {
    const std::scoped_lock lock(impl_->stopPoolMutex);
    impl_->stopPoolShutDown = false;
  }
  {
    const std::scoped_lock lock(impl_->sessionMutex);
    impl_->serversStopping = false;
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

    const std::scoped_lock lock(impl_->spareMutex);
    impl_->spareServer = std::move(probe);
  }

  // The callbacks capture the state, not this runner object: a move hands
  // the state, which owns the transport and the runtime that hold them, to
  // another runner object.
  Impl *const impl = impl_.get();

  // Set up handlers on the streamable server
  impl->streamableServer.setRequestHandler([impl](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> transport::http::StreamableRequestResult
                                           { return impl->handleRequest(context, request); });

  impl->streamableServer.setNotificationHandler([impl](const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> bool
                                                { return impl->handleNotification(context, notification); });

  impl->streamableServer.setResponseHandler([impl](const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool
                                            { return impl->handleResponse(context, response); });

  // Subscriptions: activate listen-stream registry entries once the transport
  // has created the request-scoped stream and queued the acknowledgment, and
  // cancel them as soon as their stream's reader goes away.
  impl->streamableServer.setStreamOpenedHandler([impl](const std::string &streamId) -> void { impl->onStreamOpened(streamId); });
  impl->streamableServer.setStreamClosedHandler([impl](const std::string &streamId) -> void { impl->onStreamClosed(streamId); });

  // What follows every answered HTTP request.
  const auto afterResponse = [impl](const transport::http::ServerRequest &answered, const transport::http::ServerResponse &response) -> void
  {
    // Opportunistic eviction on each HTTP request
    impl->evictStaleSessions();

    // A session the transport no longer serves loses its server here: after a DELETE the
    // transport accepted, and after a 404 for an unknown, expired or terminated session.
    // The transport is asked instead of the status being trusted, because a DELETE it
    // refused (401, 403, 405) and a 404 for another reason (an unknown path) leave the
    // session in use.
    if (answered.method != transport::http::ServerRequestMethod::kDelete && response.statusCode != transport::http::detail::kHttpStatusNotFound)
    {
      return;
    }

    const auto sessionIdHeader = transport::http::getHeader(answered.headers, transport::http::kHeaderMcpSessionId);
    if (!sessionIdHeader.has_value())
    {
      return;
    }

    const std::string_view sessionId = transport::http::detail::trimAsciiWhitespace(*sessionIdHeader);
    if (transport::http::isValidSessionId(sessionId) && impl->streamableServer.sessionState(sessionId) != transport::http::SessionLookupState::kActive)
    {
      impl->removeServer(std::string(sessionId));
    }
  };

  // Set up the runtime to delegate to the streamable server.
  if (!impl->options.transportOptions.http.authorization.has_value())
  {
    impl->runtime.setRequestHandler(
      [impl, afterResponse](const transport::http::ServerRequest &request) -> transport::http::ServerResponse
      {
        transport::http::ServerResponse response = impl->streamableServer.handleRequest(request);
        afterResponse(request, response);
        return response;
      });
  }
  else
  {
    // A request whose bearer token cannot be verified at once is deferred: no
    // I/O worker waits for the verifier, and the request continues on one
    // when the result is in.
    impl->runtime.setDeferrableRequestHandler(
      [impl, afterResponse](const std::shared_ptr<const transport::http::ServerRequest> &request,
                            const transport::http::HttpResumeFunction &resume) -> std::optional<transport::http::ServerResponse>
      {
        const transport::http::HttpResumeFunction resumeThenCleanUp = [request, resume, afterResponse](transport::http::HttpResponseContinuation continuation) -> void
        {
          resume(
            [request, afterResponse, continuation = std::move(continuation)]() -> transport::http::ServerResponse
            {
              transport::http::ServerResponse deferredResponse = continuation();
              afterResponse(*request, deferredResponse);
              return deferredResponse;
            });
        };

        std::optional<transport::http::ServerResponse> response = impl->streamableServer.handleRequestDeferrable(request, resumeThenCleanUp);
        if (response.has_value())
        {
          afterResponse(*request, *response);
        }

        return response;
      });
  }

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
