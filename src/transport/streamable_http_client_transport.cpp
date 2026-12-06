#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/transport/http/streamable_http_client.hpp"

#include "mcp/detail/inbound_loop.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/lifecycle/session.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/session.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/streamable_http_client_options.hpp"
#include "mcp/transport/streamable_http_client_transport.hpp"

namespace mcp::transport
{

static constexpr std::string_view kInitializedNotificationMethod = "notifications/initialized";

static auto isInitializedNotification(const jsonrpc::Message &message) -> bool
{
  return std::holds_alternative<jsonrpc::Notification>(message) && std::get<jsonrpc::Notification>(message).method == kInitializedNotificationMethod;
}

namespace
{

inline auto suppressException() noexcept -> void {}  // NOLINT(llvm-prefer-static-over-anonymous-namespace)

class StreamableHttpClientTransport final : public Transport
{
public:
  StreamableHttpClientTransport(http::StreamableHttpClientOptions options,
                                http::StreamableHttpClient::RequestExecutor requestExecutor,
                                std::function<void(const jsonrpc::Message &)> inboundMessageHandler)
    : errorReporter_(options.errorReporter)
    , enableGetListen_(options.enableGetListen)
    , client_(withLiveMessageHandler(std::move(options), inboundMessageHandler), wrapExecutor(std::move(requestExecutor)))
    , inboundMessageHandler_(std::move(inboundMessageHandler))
  {
  }

  StreamableHttpClientTransport(const StreamableHttpClientTransport &) = delete;
  auto operator=(const StreamableHttpClientTransport &) -> StreamableHttpClientTransport & = delete;
  StreamableHttpClientTransport(StreamableHttpClientTransport &&) = delete;
  auto operator=(StreamableHttpClientTransport &&) -> StreamableHttpClientTransport & = delete;

  ~StreamableHttpClientTransport() noexcept override
  {
    try
    {
      stop();
    }
    catch (...)
    {
      // Suppress exceptions from destructor - noexcept guarantee
      suppressException();
    }
  }

  auto attach(std::weak_ptr<Session> session) -> void override { static_cast<void>(session); }

  auto start() -> void override
  {
    const std::scoped_lock lock(mutex_);
    if (running_)
    {
      // Idempotent: already running
      return;
    }
    running_ = true;
  }

  auto stop() noexcept -> void override
  {
    bool wasRunning = false;
    std::unique_ptr<detail::InboundLoop> inboundLoop;
    {
      const std::scoped_lock lock(mutex_);
      wasRunning = running_;
      running_ = false;

      // Signal the listen loop to stop and detach the loop instance while protected by mutex.
      listenLoopRunning_.store(false);
      inboundLoop = std::move(inboundLoop_);

      // Reset the listen loop started flag to allow restart on subsequent start/stop cycles.
      listenLoopStarted_ = false;
    }

    // Unblock any in-flight send()/listen() calls (before or after headers) and
    // clear remembered early-cancel request ids unconditionally.
    closeStreams();

    if (inboundLoop != nullptr)
    {
      try
      {
        inboundLoop->stop();
        closeStreams();
        inboundLoop->join();
      }
      catch (...)
      {
        // Suppress exceptions - stop() is noexcept
        suppressException();
      }
    }

    if (!wasRunning)
    {
      return;
    }

    try
    {
      // Terminate the MCP session via HTTP DELETE if one was captured during initialize.
      // This is unconditional: terminateSession() no-ops when no session is active.
      static_cast<void>(client_.terminateSession());
    }
    catch (...)
    {
      // Suppress all exceptions - stop() is noexcept
      suppressException();
    }
  }

  auto isRunning() const noexcept -> bool override
  {
    const std::scoped_lock lock(mutex_);
    return running_;
  }

  auto closeStreams() noexcept -> void override { client_.closeLiveStreams(); }

  auto closeRequestStream(const jsonrpc::RequestId &requestId) noexcept -> bool override { return client_.closeRequestStream(requestId); }

  auto send(jsonrpc::Message message) -> void override
  {
    std::function<void(const jsonrpc::Message &)> inboundMessageHandler;
    bool shouldStartListenLoop = false;
    {
      const std::scoped_lock lock(mutex_);

      if (!running_)
      {
        throw std::runtime_error("HTTP transport must be running before send().");
      }

      inboundMessageHandler = inboundMessageHandler_;

      // Detect if this is the notifications/initialized message and we should start the listen loop
      if (enableGetListen_ && !listenLoopStarted_ && isInitializedNotification(message))
      {
        listenLoopStarted_ = true;
        shouldStartListenLoop = true;
      }
    }

    const auto sendResult = client_.send(message);
    if (inboundMessageHandler == nullptr)
    {
      return;
    }

    for (const auto &inboundMessage : sendResult.messages)
    {
      inboundMessageHandler(inboundMessage);
    }

    if (sendResult.response.has_value())
    {
      std::visit([&inboundMessageHandler](const auto &typedResponse) -> void { inboundMessageHandler(jsonrpc::Message {typedResponse}); }, *sendResult.response);
    }

    // Start the listen loop after sending notifications/initialized
    if (shouldStartListenLoop)
    {
      startListenLoop();
    }
  }

private:
  auto wrapExecutor(http::StreamableHttpClient::RequestExecutor requestExecutor) -> http::StreamableHttpClient::RequestExecutor
  {
    if (!requestExecutor)
    {
      return requestExecutor;
    }

    return [this, executor = std::move(requestExecutor)](const http::ServerRequest &request) -> http::ServerResponse
    {
      if (request.method != http::ServerRequestMethod::kDelete)
      {
        const std::scoped_lock lock(mutex_);
        if (!running_)
        {
          throw std::runtime_error("HTTP transport stopped before request completed.");
        }
      }

      return executor(request);
    };
  }

  /// Messages of response streams read live reach the transport's inbound
  /// handler as they arrive, like every other inbound message.
  static auto withLiveMessageHandler(http::StreamableHttpClientOptions options, const std::function<void(const jsonrpc::Message &)> &inboundMessageHandler)
    -> http::StreamableHttpClientOptions
  {
    options.liveMessageHandler = inboundMessageHandler;
    return options;
  }
  auto startListenLoop() -> void
  {
    const std::scoped_lock lock(mutex_);
    if (!running_ || inboundLoop_ != nullptr)
    {
      return;
    }

    // Set flag before starting the loop to ensure proper synchronization.
    listenLoopRunning_.store(true);

    // Create the InboundLoop with the listen loop body.
    auto loopBody = [this]() -> void { runListenLoop(); };
    inboundLoop_ = std::make_unique<detail::InboundLoop>(std::move(loopBody), errorReporter_);
    inboundLoop_->start();
  }

  auto runListenLoop() -> void
  {
    // Continue while transport is running and GET listen is enabled
    while (listenLoopRunning_.load())
    {
      try
      {
        if (!client_.hasActiveListenStream())
        {
          // Open the listen stream
          const auto openResult = client_.openListenStream();

          // Handle HTTP 405 Method Not Allowed - server doesn't support GET
          if (openResult.statusCode == http::detail::kHttpStatusMethodNotAllowed)
          {
            enableGetListen_.store(false);
            return;
          }

          // Handle HTTP 404 - session terminated by server, stop the loop
          if (openResult.statusCode == http::detail::kHttpStatusNotFound)
          {
            return;
          }

          // Dispatch any messages from the initial open
          dispatchMessages(openResult.messages);

          // If stream is not open after initial open, stop the loop
          if (!openResult.streamOpen)
          {
            return;
          }
        }
        if (!listenLoopRunning_.load())
        {
          return;
        }

        // Poll the listen stream for new messages
        const auto pollResult = client_.pollListenStream();
        // Handle HTTP 404 - session terminated by server, stop the loop
        if (pollResult.statusCode == http::detail::kHttpStatusNotFound)
        {
          return;
        }

        // Dispatch any messages from polling
        dispatchMessages(pollResult.messages);

        // If stream is closed, stop the loop
        if (!pollResult.streamOpen)
        {
          return;
        }
      }
      catch (...)
      {
        if (!listenLoopRunning_.load())
        {
          break;
        }
        // Error containment: listen loop failures should not crash the process
        // Keep POST send operational even if listen loop fails
        // Report the exception through the error reporter if configured
        reportCurrentException(errorReporter_, "StreamableHttpClientTransport");
        break;
      }
    }
  }

  auto dispatchMessages(const std::vector<jsonrpc::Message> &messages) -> void
  {
    std::function<void(const jsonrpc::Message &)> handler;
    {
      const std::scoped_lock lock(mutex_);
      handler = inboundMessageHandler_;
    }

    if (handler == nullptr)
    {
      return;
    }

    for (const auto &message : messages)
    {
      handler(message);
    }
  }

  // Read from the options before they are moved into client_, so both are
  // declared (and initialised) before it.
  ErrorReporter errorReporter_;
  std::atomic<bool> enableGetListen_ {false};
  mutable std::mutex mutex_;
  bool running_ = false;
  http::StreamableHttpClient client_;
  std::function<void(const jsonrpc::Message &)> inboundMessageHandler_;

  // GET listen loop state
  std::atomic<bool> listenLoopRunning_ {false};
  bool listenLoopStarted_ = false;
  std::unique_ptr<detail::InboundLoop> inboundLoop_;
};

}  // namespace

auto makeStreamableHttpClientTransport(http::StreamableHttpClientOptions options,
                                       http::StreamableHttpClient::RequestExecutor requestExecutor,
                                       std::function<void(const jsonrpc::Message &)> inboundMessageHandler) -> std::shared_ptr<Transport>
{
  return std::make_shared<StreamableHttpClientTransport>(std::move(options), std::move(requestExecutor), std::move(inboundMessageHandler));
}

}  // namespace mcp::transport
