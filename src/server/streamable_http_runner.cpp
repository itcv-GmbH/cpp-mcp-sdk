#include <algorithm>  // NOLINT(misc-include-cleaner)
#include <atomic>
#include <chrono>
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

  auto evictStaleSessions() -> void
  {
    const bool hasIdleTimeout = options.idleSessionTimeout.has_value();
    const bool hasMaxCount = options.maxSessionCount.has_value();

    if (!hasIdleTimeout && !hasMaxCount)
    {
      return;
    }

    const auto now = std::chrono::steady_clock::now();
    std::vector<std::pair<std::string, std::shared_ptr<Server>>> evictedServers;

    {
      const std::scoped_lock lock(sessionMutex);

      // Phase 1: Collect idle-expired sessions
      if (hasIdleTimeout)
      {
        for (auto it = sessionServers.begin(); it != sessionServers.end();)
        {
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

      // Phase 2: If still over maxSessionCount, evict LRU excess
      if (hasMaxCount && sessionServers.size() > *options.maxSessionCount)
      {
        const std::size_t excess = sessionServers.size() - *options.maxSessionCount;

        // Sort by lastActivity ascending (oldest first)
        std::vector<std::pair<std::string, std::chrono::steady_clock::time_point>> sorted;
        sorted.reserve(sessionServers.size());
        for (const auto &[sessionId, entry] : sessionServers)
        {
          sorted.emplace_back(sessionId, entry.lastActivity);
        }

        std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) -> bool { return a.second < b.second; });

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

  // NOLINTNEXTLINE(readability-function-cognitive-complexity)
  auto handleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> transport::http::StreamableRequestResult
  {
    // Opportunistic eviction of stale sessions before processing
    evictStaleSessions();

    const auto now = std::chrono::steady_clock::now();
    transport::http::StreamableRequestResult result;

    const bool requireSessionId = options.transportOptions.http.requireSessionId;

    // Determine the session ID to use for routing
    std::optional<std::string> routingSessionId;
    if (requireSessionId)
    {
      routingSessionId = context.sessionId;
    }
    else
    {
      routingSessionId = std::nullopt;
    }

    try
    {
      // Determine if this is an initialize request
      const bool isInitializeRequest = (request.method == "initialize");

      // Determine if this is a new session (only when requireSessionId=true and no server exists yet)
      const bool isNewSession = [&]() -> bool
      {
        if (!requireSessionId || !routingSessionId.has_value())
        {
          return false;
        }
        const std::scoped_lock lock(sessionMutex);
        const auto it = sessionServers.find(*routingSessionId);
        return it == sessionServers.end();
      }();

      std::shared_ptr<Server> server;

      // For requireSessionId=true: create/start ONLY on first initialize for new session
      // For requireSessionId=false: create/start ONLY on first initialize
      if (requireSessionId)
      {
        // Explicit validation: sessionId must be present when requireSessionId=true
        if (!routingSessionId.has_value())
        {
          result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Session ID is required"), request.id);
          return result;
        }

        if (isNewSession)
        {
          // New session - only create server for initialize request
          if (!isInitializeRequest)
          {
            // Non-initialize request for new session - return error
            result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Session not initialized"), request.id);
            return result;
          }

          // Create new server for this session but do NOT insert into sessionServers yet
          // This ensures transactional creation - only commit to map after initialize succeeds
          server = serverFactory();

          // Inject shared thread pools so this session's Router does not create
          // its own dedicated 5-thread pool pair. All sessions share the same
          // pools, keeping thread count bounded to O(1).
          server->applySharedThreadPools(completionPool_, timeoutPool_);

          // Check max session count before proceeding
          if (options.maxSessionCount.has_value())
          {
            evictStaleSessions();
            const std::scoped_lock lock(sessionMutex);
            if (sessionServers.size() > *options.maxSessionCount)
            {
              result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Maximum session count reached"), request.id);
              return result;
            }
          }

          // Set up outbound message sender
          server->setOutboundMessageSender(
            [this, sessionId = *routingSessionId](const jsonrpc::RequestContext &msgContext, const jsonrpc::Message &message) -> void
            {
              // Use the session ID from the message context if available, otherwise use the stored session ID
              // NOLINTNEXTLINE(misc-const-correctness)
              std::optional<std::string> targetSessionId = msgContext.sessionId.has_value() ? msgContext.sessionId : sessionId;
              if (!streamableServer.enqueueServerMessage(message, targetSessionId))
              {
                // Log error but don't throw - server-initiated messages are best-effort
              }
            });

          // Start the server before handling any messages
          server->start();

          // Now handle the initialize request - if this throws or returns an error, we clean up
          try
          {
            result.response = server->handleRequest(context, request).get();
          }
          catch (...)
          {
            // Cleanup: stop the server and do NOT insert into sessionServers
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

          // Check if the response indicates a successful initialize
          // If it's an error response, rollback the session creation
          if (!result.response.has_value() || std::holds_alternative<jsonrpc::ErrorResponse>(*result.response))
          {
            // Rollback: stop the server and do NOT insert into sessionServers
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

          // SUCCESS: Atomically commit only if no-one beat us
          {
            const std::scoped_lock lock(sessionMutex);
            auto [it, inserted] = sessionServers.try_emplace(*routingSessionId, SessionEntry {server, std::chrono::steady_clock::now()});

            if (!inserted)
            {
              // Another thread committed first for this session.
              // Our candidate loses — stop it and discard.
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
          return result;
        }
        // NOLINTNEXTLINE(llvm-else-after-return,readability-else-after-return)
        else
        {
          // Existing session - get the server
          std::shared_ptr<Server> existingServer;
          {
            const std::scoped_lock lock(sessionMutex);
            const auto it = sessionServers.find(*routingSessionId);
            if (it == sessionServers.end())
            {
              // Should not happen, but just in case
              result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Session not found"), request.id);
              return result;
            }
            it->second.lastActivity = now;
            existingServer = it->second.server;
          }

          // Handle the request for existing session
          result.response = existingServer->handleRequest(context, request).get();
          return result;
        }
      }
      else
      {
        // Single server mode - create/start ONLY on first initialize
        // Fast check under lock to avoid unnecessary work
        {
          const std::scoped_lock lock(sessionMutex);
          if (singleServer)
          {
            server = singleServer;
          }
        }

        if (!server)
        {
          // No server yet - only create for initialize request
          if (!isInitializeRequest)
          {
            // Non-initialize request before initialize - return error
            result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Server not initialized"), request.id);
            return result;
          }

          // Build candidate outside lock to minimize contention
          auto candidate = serverFactory();

          // Set up outbound message sender
          candidate->setOutboundMessageSender(
            [this](const jsonrpc::RequestContext & /*msgContext*/, const jsonrpc::Message &message) -> void
            {
              // In single-server mode, session ID is always nullopt
              if (!streamableServer.enqueueServerMessage(message, std::nullopt))
              {
                // Log error but don't throw - server-initiated messages are best-effort
              }
            });

          // Commit under lock with double-check
          {
            const std::scoped_lock lock(sessionMutex);
            if (singleServer)
            {
              // Another thread beat us — use their server
              server = singleServer;
            }
            else
            {
              singleServer = candidate;
              server = candidate;
            }
          }

          // Start only the winning server, outside lock
          if (server == candidate)
          {
            try
            {
              server->start();
            }
            catch (...)
            {
              // Rollback: remove our candidate from singleServer
              {
                const std::scoped_lock lock(sessionMutex);
                if (singleServer == candidate)
                {
                  singleServer.reset();
                }
              }
              throw;
            }
          }
        }
      }

      // Handle the request
      result.response = server->handleRequest(context, request).get();
    }
    catch (const std::exception & /*error*/)
    {
      // Return internal error response with original request ID
      result.response = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Internal error"), request.id);
    }

    return result;
  }

  auto handleNotification(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> bool
  {
    evictStaleSessions();

    const bool requireSessionId = options.transportOptions.http.requireSessionId;

    std::optional<std::string> routingSessionId;
    if (requireSessionId)
    {
      routingSessionId = context.sessionId;
    }
    else
    {
      routingSessionId = std::nullopt;
    }

    try
    {
      std::shared_ptr<Server> server;

      if (requireSessionId)
      {
        // For per-session mode, server must already exist (created by initialize request)
        if (!routingSessionId.has_value())
        {
          return false;
        }
        {
          const std::scoped_lock lock(sessionMutex);
          const auto it = sessionServers.find(*routingSessionId);
          if (it == sessionServers.end())
          {
            return false;
          }
          it->second.lastActivity = std::chrono::steady_clock::now();
          server = it->second.server;
        }
      }
      else
      {
        // For single-server mode, use existing single server
        if (!singleServer)
        {
          return false;
        }
        server = singleServer;
      }

      server->handleNotification(context, notification);
      return true;
    }
    catch (const std::exception &)
    {
      // For notification dispatch exceptions, return false
      return false;
    }
  }

  auto handleResponse(const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool
  {
    evictStaleSessions();

    const bool requireSessionId = options.transportOptions.http.requireSessionId;

    std::optional<std::string> routingSessionId;
    if (requireSessionId)
    {
      routingSessionId = context.sessionId;
    }
    else
    {
      routingSessionId = std::nullopt;
    }

    try
    {
      std::shared_ptr<Server> server;

      if (requireSessionId)
      {
        // For per-session mode, server must already exist (created by initialize request)
        if (!routingSessionId.has_value())
        {
          return false;
        }
        {
          const std::scoped_lock lock(sessionMutex);
          const auto it = sessionServers.find(*routingSessionId);
          if (it == sessionServers.end())
          {
            return false;
          }
          it->second.lastActivity = std::chrono::steady_clock::now();
          server = it->second.server;
        }
      }
      else
      {
        // For single-server mode, use existing single server
        if (!singleServer)
        {
          return false;
        }
        server = singleServer;
      }

      return server->handleResponse(context, response);
    }
    catch (const std::exception &)
    {
      // For response dispatch exceptions, return false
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
