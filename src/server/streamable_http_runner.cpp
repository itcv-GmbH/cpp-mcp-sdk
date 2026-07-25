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
#include <utility>
#include <variant>
#include <vector>

#include "mcp/server/streamable_http_runner.hpp"

#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/server/server.hpp"
#include "mcp/server/server_factory.hpp"
#include "mcp/server/streamable_http_server_runner_options.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/http_server_runtime.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
#include "mcp/transport/http/streamable_http_server.hpp"
#include "mcp/transport/http/streamable_request_result.hpp"

namespace
{

constexpr std::string_view kName = "StreamableHttpServerRunner";  // NOLINT(llvm-prefer-static-over-anonymous-namespace)

constexpr std::size_t kDefaultSharedCompletionWorkerCount = 4;

namespace detail
{

// No-op helper for suppressing exceptions in destructors
inline auto suppressException() noexcept -> void {}  // NOLINT(llvm-prefer-static-over-anonymous-namespace)

}  // namespace detail

}  // namespace

namespace mcp::server
{

struct StreamableHttpServerRunner::Impl
{
  explicit Impl(ServerFactory serverFactoryIn, StreamableHttpServerRunnerOptions optionsIn)
    : serverFactory(std::move(serverFactoryIn))
    , options(std::move(optionsIn))
    , streamableServer(options.transportOptions)
    , runtime(options.transportOptions.http)
  {
    // Set up shared thread pools for all per-session Routers.
    // When the user provides pools, use those; otherwise create defaults.
    if (options.sharedCompletionPool)
    {
      completionPool_ = options.sharedCompletionPool;
    }
    else
    {
      // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
      completionPool_ = std::make_shared<boost::asio::thread_pool>(kDefaultSharedCompletionWorkerCount);
    }

    if (options.sharedTimeoutPool)
    {
      timeoutPool_ = options.sharedTimeoutPool;
    }
    else
    {
      // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
      timeoutPool_ = std::make_shared<boost::asio::thread_pool>(1);
    }
  }

  struct SessionEntry
  {
    std::shared_ptr<Server> server;
    std::chrono::steady_clock::time_point lastActivity;
  };

  ServerFactory serverFactory;
  StreamableHttpServerRunnerOptions options;
  transport::http::StreamableHttpServer streamableServer;
  transport::http::HttpServerRuntime runtime;
  std::atomic<bool> running {false};

  // Per-session server instances (used when requireSessionId == true)
  std::map<std::string, SessionEntry> sessionServers;

  // Single server instance (used when requireSessionId == false)
  std::shared_ptr<Server> singleServer;

  // Shared thread pools — O(1) thread count regardless of session count
  std::shared_ptr<boost::asio::thread_pool> completionPool_;
  std::shared_ptr<boost::asio::thread_pool> timeoutPool_;

  mutable std::mutex sessionMutex;

  auto removeServer(const std::string &sessionId) -> void
  {
    std::shared_ptr<Server> serverToStop;

    {
      const std::scoped_lock lock(sessionMutex);
      const auto it = sessionServers.find(sessionId);
      if (it != sessionServers.end())
      {
        serverToStop = it->second.server;
        sessionServers.erase(it);
      }
    }

    // Stop server outside the lock
    if (serverToStop)
    {
      try
      {
        serverToStop->stop();
      }
      catch (...)
      {
        ::detail::suppressException();
      }
    }

    // Always clear transport-level session/stream state so runner and transport stay aligned
    // even when removeServer is invoked outside the DELETE/404 cleanup paths.
    streamableServer.removeSession(sessionId);
  }

  auto removeServer(const std::optional<std::string> &sessionId) -> void
  {
    if (sessionId.has_value())
    {
      removeServer(*sessionId);
    }
  }

  auto stopAllServers() -> void
  {
    std::vector<std::shared_ptr<Server>> serversToStop;
    std::shared_ptr<Server> singleServerToStop;

    {
      const std::scoped_lock lock(sessionMutex);

      // Collect all per-session servers
      for (auto &pair : sessionServers)
      {
        serversToStop.push_back(pair.second.server);
      }
      sessionServers.clear();

      // Collect single server
      singleServerToStop = singleServer;
      singleServer.reset();
    }

    // Stop all per-session servers outside lock
    for (auto &server : serversToStop)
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

    const auto now = std::chrono::steady_clock::now();
    std::vector<std::pair<std::string, std::shared_ptr<Server>>> evictedServers;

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
            evictedServers.emplace_back(it->first, it->second.server);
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
            evictedServers.emplace_back(mapIt->first, mapIt->second.server);
            sessionServers.erase(mapIt);
          }
        }
      }
    }  // release sessionMutex

    // Stop evicted servers and clean up transport state outside the lock
    for (const auto &[sessionId, server] : evictedServers)
    {
      try
      {
        server->stop();
      }
      catch (...)
      {
        ::detail::suppressException();
      }

      streamableServer.removeSession(sessionId);
    }
  }

  /// Resolve an existing per-session server under the session mutex.
  /// Applies idle expiry for this session before refreshing lastActivity so an
  /// already-expired session is not revived by the request that discovered it.
  /// Returns nullptr when the session is missing or idle-expired (and removed).
  auto resolveExistingSession(const std::string &sessionId) -> std::shared_ptr<Server>
  {
    std::shared_ptr<Server> expiredServer;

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
          expiredServer = it->second.server;
          sessionServers.erase(it);
        }
      }

      if (!expiredServer)
      {
        it->second.lastActivity = std::chrono::steady_clock::now();
        return it->second.server;
      }
    }

    // Finish idle-expiry cleanup outside the lock
    try
    {
      expiredServer->stop();
    }
    catch (...)
    {
      ::detail::suppressException();
    }
    streamableServer.removeSession(sessionId);
    return nullptr;
  }

  auto loadSingleServer() -> std::shared_ptr<Server>
  {
    const std::scoped_lock lock(sessionMutex);
    return singleServer;
  }

  auto createServerWithSharedPools() -> std::shared_ptr<Server>
  {
    auto server = serverFactory();
    // Prefer construction-time injection via applySharedThreadPools before start().
    // Router lazily allocates dedicated pools only on first use, so this swap does
    // not create/destroy temporary worker threads when called before dispatch.
    server->applySharedThreadPools(completionPool_, timeoutPool_);
    return server;
  }

  // NOLINTNEXTLINE(readability-function-cognitive-complexity)
  auto handleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> transport::http::StreamableRequestResult
  {
    transport::http::StreamableRequestResult result;

    const bool requireSessionId = options.transportOptions.http.requireSessionId;
    const std::optional<std::string> routingSessionId = requireSessionId ? context.sessionId : std::nullopt;

    try
    {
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

        server->setOutboundMessageSender(
          [this, sessionId = *routingSessionId](const jsonrpc::RequestContext &msgContext, const jsonrpc::Message &message) -> void
          {
            // NOLINTNEXTLINE(misc-const-correctness)
            std::optional<std::string> targetSessionId = msgContext.sessionId.has_value() ? msgContext.sessionId : sessionId;
            if (!streamableServer.enqueueServerMessage(message, targetSessionId))
            {
              // Server-initiated messages are best-effort
            }
          });

        server->start();

        try
        {
          result.response = server->handleRequest(context, request).get();
        }
        catch (...)
        {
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
        {
          const std::scoped_lock lock(sessionMutex);
          auto [it, inserted] = sessionServers.try_emplace(*routingSessionId, SessionEntry {server, std::chrono::steady_clock::now()});
          committed = inserted;
          if (inserted && options.maxSessionCount.has_value() && sessionServers.size() > *options.maxSessionCount)
          {
            sessionServers.erase(it);
            overCapacity = true;
            committed = false;
          }
        }

        if (!committed)
        {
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

        auto candidate = createServerWithSharedPools();
        candidate->setOutboundMessageSender(
          [this](const jsonrpc::RequestContext & /*msgContext*/, const jsonrpc::Message &message) -> void
          {
            if (!streamableServer.enqueueServerMessage(message, std::nullopt))
            {
              // Server-initiated messages are best-effort
            }
          });

        // Start BEFORE publishing so concurrent handlers never observe an unstarted server.
        candidate->start();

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
      }

      result.response = server->handleRequest(context, request).get();
    }
    catch (const std::exception & /*error*/)
    {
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
  if (impl_->running.load())
  {
    stop();
  }
  impl_->stopAllServers();
}

StreamableHttpServerRunner::StreamableHttpServerRunner(StreamableHttpServerRunner &&other) noexcept = default;

auto StreamableHttpServerRunner::operator=(StreamableHttpServerRunner &&other) noexcept -> StreamableHttpServerRunner & = default;

auto StreamableHttpServerRunner::start() -> void
{
  if (impl_->running.load())
  {
    return;
  }

  // Set up handlers on the streamable server
  impl_->streamableServer.setRequestHandler([this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> transport::http::StreamableRequestResult
                                            { return impl_->handleRequest(context, request); });

  impl_->streamableServer.setNotificationHandler([this](const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> bool
                                                 { return impl_->handleNotification(context, notification); });

  impl_->streamableServer.setResponseHandler([this](const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool
                                             { return impl_->handleResponse(context, response); });

  // Set up the runtime to delegate to the streamable server
  impl_->runtime.setRequestHandler(
    [this](const transport::http::ServerRequest &request) -> transport::http::ServerResponse
    {
      const auto response = impl_->streamableServer.handleRequest(request);

      // Opportunistic eviction on each HTTP request
      impl_->evictStaleSessions();

      // Handle session cleanup on HTTP DELETE
      if (request.method == transport::http::ServerRequestMethod::kDelete)
      {
        const auto sessionIdHeader = transport::http::getHeader(request.headers, transport::http::kHeaderMcpSessionId);
        if (sessionIdHeader.has_value())
        {
          const std::string_view sessionId = transport::http::detail::trimAsciiWhitespace(*sessionIdHeader);
          if (transport::http::isValidSessionId(sessionId))
          {
            impl_->removeServer(std::string(sessionId));
          }
        }
      }

      // Handle session cleanup on HTTP 404
      if (response.statusCode == transport::http::detail::kHttpStatusNotFound)
      {
        const auto sessionIdHeader = transport::http::getHeader(request.headers, transport::http::kHeaderMcpSessionId);
        if (sessionIdHeader.has_value())
        {
          const std::string_view sessionId = transport::http::detail::trimAsciiWhitespace(*sessionIdHeader);
          if (transport::http::isValidSessionId(sessionId))
          {
            impl_->removeServer(std::string(sessionId));
          }
        }
      }

      return response;
    });

  // Start the runtime
  impl_->runtime.start();
  impl_->running.store(true);
}

auto StreamableHttpServerRunner::stop() noexcept -> void
{
  if (!impl_->running.load())
  {
    return;
  }

  impl_->running.store(false);

  // Stop the runtime
  impl_->runtime.stop();

  // Stop all server instances
  impl_->stopAllServers();
}

auto StreamableHttpServerRunner::isRunning() const noexcept -> bool
{
  return impl_->running.load();
}

auto StreamableHttpServerRunner::localPort() const noexcept -> std::uint16_t
{
  return impl_->runtime.localPort();
}

auto StreamableHttpServerRunner::options() const -> const StreamableHttpServerRunnerOptions &
{
  return impl_->options;
}

}  // namespace mcp::server
