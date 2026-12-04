#include <atomic>
#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/server/stdio_runner.hpp"

#include "mcp/detail/thread_boundary.hpp"
#include "mcp/jsonrpc/encode_options.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/message_functions.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/server/server.hpp"
#include "mcp/server/server_factory.hpp"
#include "mcp/server/stdio_server_runner_options.hpp"
#include "mcp/server/subscription.hpp"
#include "mcp/server/subscription_registry.hpp"

namespace
{

constexpr std::string_view kName = "StdioServerRunner";  // NOLINT(llvm-prefer-static-over-anonymous-namespace)

}  // namespace

namespace mcp::server
{

/// Shared synchronized channel wrapping the stdio output stream.
/// Every writer (the input loop, outbound message sender, catch-all error
/// responses, and subscription fan-out threads) writes through this single
/// mutex. Closing the channel on exit from `run()` waits for any in-flight
/// write and prevents callbacks retained past `run()` from touching a
/// destroyed stream.
class StdioOutputChannel final
{
public:
  explicit StdioOutputChannel(std::ostream &output)
    : output_(&output)
  {
  }

  auto write(const jsonrpc::Message &message) -> bool
  {
    jsonrpc::EncodeOptions options;
    options.disallowEmbeddedNewlines = true;
    const std::string serialized = jsonrpc::serializeMessage(message, options);

    const std::scoped_lock lock(mutex_);
    if (output_ == nullptr)
    {
      return false;
    }
    *output_ << serialized << '\n';
    output_->flush();
    return true;
  }

  auto close() noexcept -> void
  {
    const std::scoped_lock lock(mutex_);
    output_ = nullptr;
  }

private:
  std::mutex mutex_;
  std::ostream *output_;
};

/// Writes subscription-stream messages to the stdio output channel.
/// All writers (the input loop, outbound sender, and fan-out threads) serialize
/// on the shared output channel so stream messages never interleave.
class StdioSubscriptionSink final : public SubscriptionSink
{
public:
  explicit StdioSubscriptionSink(std::shared_ptr<StdioOutputChannel> outputChannel)
    : outputChannel_(std::move(outputChannel))
  {
  }

  auto write(const jsonrpc::Message &message) -> bool override { return outputChannel_ && outputChannel_->write(message); }

private:
  std::shared_ptr<StdioOutputChannel> outputChannel_;
};

struct StdioServerRunner::Impl
{
  explicit Impl(ServerFactory serverFactoryIn, StdioServerRunnerOptions optionsIn)
    : serverFactory(std::move(serverFactoryIn))
    , options(std::move(optionsIn))
  {
  }

  ServerFactory serverFactory;
  StdioServerRunnerOptions options;
  std::shared_ptr<Server> server;
  std::atomic<bool> stopRequested {false};

  /// Subscriptions: long-lived `subscriptions/listen` handling that never
  /// blocks the input loop (the listen request stays open until cancelled or
  /// closed by the server; the ack is written synchronously and fan-out
  /// deliveries flow through the subscription sink).
  auto handleListenRequest(const jsonrpc::Request &request, const jsonrpc::RequestContext &context, const std::shared_ptr<StdioOutputChannel> &outputChannel) const -> void
  {
    if (!server)
    {
      return;
    }

    std::vector<jsonrpc::Message> ackOut;
    auto sink = std::make_shared<StdioSubscriptionSink>(outputChannel);

    // Completion: invoked exactly once when the subscription ends. Graceful
    // server teardown already wrote the final response via the sink (see
    // SubscriptionRegistry::close); client cancellation writes nothing.
    auto completion = [](const std::optional<jsonrpc::Response> &) -> void {};

    const std::optional<jsonrpc::Response> error = server->openSubscriptionStream(context, request, std::move(sink), ackOut, std::move(completion));
    if (error.has_value())
    {
      const jsonrpc::Message errorMessage = std::visit([](const auto &typedResponse) -> jsonrpc::Message { return jsonrpc::Message {typedResponse}; }, *error);
      static_cast<void>(outputChannel->write(errorMessage));
      return;
    }

    // Deliver the acknowledgment first, then make the subscription
    // deliverable so no notification can precede it on the channel.
    for (const jsonrpc::Message &ack : ackOut)
    {
      static_cast<void>(outputChannel->write(ack));
    }
    static_cast<void>(server->subscriptionRegistry()->activate(request.id));
  }

  auto writeError(const std::exception &error, std::ostream &errorStream) const -> void
  {
    if (options.transportOptions.allowStderrLogs)
    {
      errorStream << kName << " error: " << error.what() << '\n';
      errorStream.flush();
    }
  }

  auto writeError(std::string_view message, std::ostream &errorStream) const -> void
  {
    if (options.transportOptions.allowStderrLogs)
    {
      errorStream << kName << " error: " << message << '\n';
      errorStream.flush();
    }
  }

  auto processMessage(const jsonrpc::Message &message,
                      const jsonrpc::RequestContext &context,
                      const std::shared_ptr<StdioOutputChannel> &outputChannel,
                      std::ostream &errorStream) const -> void;
};

StdioServerRunner::StdioServerRunner(ServerFactory serverFactory)
  : StdioServerRunner(std::move(serverFactory), StdioServerRunnerOptions {})
{
}

StdioServerRunner::StdioServerRunner(ServerFactory serverFactory, StdioServerRunnerOptions options)
  : impl_(std::make_unique<Impl>(std::move(serverFactory), std::move(options)))
{
}

StdioServerRunner::~StdioServerRunner() = default;

StdioServerRunner::StdioServerRunner(StdioServerRunner &&other) noexcept = default;

auto StdioServerRunner::operator=(StdioServerRunner &&other) noexcept -> StdioServerRunner & = default;

auto StdioServerRunner::run() -> void
{
  run(std::cin, std::cout, std::cerr);
}

namespace
{

namespace detail
{

// No-op helper for suppresssing exceptions in destructors
inline auto suppressException() noexcept -> void {}  // NOLINT(llvm-prefer-static-over-anonymous-namespace)

}  // namespace detail

/// RAII guard to ensure server stop is called on all exit paths
class ServerStopGuard final
{
public:
  explicit ServerStopGuard(std::shared_ptr<Server> serverIn)
    : server_(std::move(serverIn))
  {
  }

  ~ServerStopGuard() noexcept
  {
    if (server_ != nullptr)
    {
      try
      {
        server_->stop();
      }
      catch (...)
      {
        // Suppress all exceptions from stop() - it must not throw from destructor
        detail::suppressException();
      }
    }
  }

  // Non-copyable, non-movable
  ServerStopGuard(const ServerStopGuard &) = delete;
  auto operator=(const ServerStopGuard &) -> ServerStopGuard & = delete;
  ServerStopGuard(ServerStopGuard &&) = delete;
  auto operator=(ServerStopGuard &&) -> ServerStopGuard & = delete;

private:
  std::shared_ptr<Server> server_;
};

/// RAII guard to close the shared stdio output channel after Server::stop()
/// finishes so retained callbacks cannot touch a destroyed ostream.
class OutputChannelGuard final
{
public:
  explicit OutputChannelGuard(std::shared_ptr<StdioOutputChannel> channelIn)
    : channel_(std::move(channelIn))
  {
  }

  ~OutputChannelGuard() noexcept
  {
    if (channel_ != nullptr)
    {
      channel_->close();
    }
  }

  OutputChannelGuard(const OutputChannelGuard &) = delete;
  auto operator=(const OutputChannelGuard &) -> OutputChannelGuard & = delete;
  OutputChannelGuard(OutputChannelGuard &&) = delete;
  auto operator=(OutputChannelGuard &&) -> OutputChannelGuard & = delete;

private:
  std::shared_ptr<StdioOutputChannel> channel_;
};

}  // namespace

auto StdioServerRunner::run(std::istream &input, std::ostream &output, std::ostream &errorStream) -> void
{
  // Shared synchronized output channel: closed last (after ServerStopGuard
  // stops the server and gracefully closes open subscriptions).
  const auto outputChannel = std::make_shared<StdioOutputChannel>(output);
  const OutputChannelGuard channelGuard(outputChannel);
  // Create exactly one Server instance via the factory
  impl_->server = impl_->serverFactory();

  // Set up the outbound message sender to write serialized JSON-RPC through
  // the same synchronized output channel as responses and subscriptions.
  impl_->server->setOutboundMessageSender([outputChannel](const jsonrpc::RequestContext &, const jsonrpc::Message &message) -> void
                                          { static_cast<void>(outputChannel->write(message)); });

  // Call server->start() before processing messages
  impl_->server->start();

  // RAII guard ensures server->stop() is called on all exit paths (including exceptions)
  const ServerStopGuard stopGuard(impl_->server);
  const auto &limits = impl_->options.transportOptions.limits;
  const auto maxMessageSize = limits.maxMessageSizeBytes;

  const jsonrpc::RequestContext context {};

  std::string line;

  // Input loop: read lines until EOF or stop requested
  while (!impl_->stopRequested.load() && std::getline(input, line))
  {
    // Ignore empty lines
    if (line.empty())
    {
      continue;
    }

    // Check for unterminated EOF frame
    if (input.eof() && !line.empty())
    {
      // Reject unterminated EOF frame - write parse error to output
      static_cast<void>(outputChannel->write(
        jsonrpc::Message {jsonrpc::makeUnknownIdErrorResponse(jsonrpc::makeParseError(std::nullopt, "Unterminated EOF frame: message not followed by newline"))}));
      break;
    }

    // Reject lines that exceed maxMessageSizeBytes before parsing (unconditionally enforced)
    if (line.size() > static_cast<std::size_t>(maxMessageSize))
    {
      static_cast<void>(outputChannel->write(jsonrpc::Message {
        jsonrpc::makeUnknownIdErrorResponse(jsonrpc::makeParseError(std::nullopt, "Message exceeds maximum size limit of " + std::to_string(maxMessageSize) + " bytes"))}));
      continue;
    }

    try
    {
      const jsonrpc::Message message = jsonrpc::parseMessage(line);

      impl_->processMessage(message, context, outputChannel, errorStream);
    }
    catch (const std::exception &error)
    {
      impl_->writeError(error, errorStream);
      // Report error through error reporter if configured
      reportError(impl_->options.errorReporter, "StdioServerRunner", error.what());
      // Emit parse error response with fixed non-sensitive message
      static_cast<void>(outputChannel->write(jsonrpc::Message {jsonrpc::makeUnknownIdErrorResponse(jsonrpc::makeParseError(std::nullopt, "Parse error"))}));
    }
    catch (...)
    {
      impl_->writeError("Unknown exception", errorStream);
      // Report unknown exception through error reporter if configured
      reportError(impl_->options.errorReporter, "StdioServerRunner", "Unknown exception");
      // Emit parse error response with fixed non-sensitive message
      static_cast<void>(outputChannel->write(jsonrpc::Message {jsonrpc::makeUnknownIdErrorResponse(jsonrpc::makeParseError(std::nullopt, "Parse error"))}));
    }
  }

  // Guard destructors stop the server first, then close the output channel.
}

auto StdioServerRunner::Impl::processMessage(const jsonrpc::Message &message,
                                             const jsonrpc::RequestContext &context,
                                             const std::shared_ptr<StdioOutputChannel> &outputChannel,
                                             std::ostream &errorStream) const -> void
{
  if (std::holds_alternative<jsonrpc::Request>(message))
  {
    const auto &request = std::get<jsonrpc::Request>(message);
    try
    {
      // Subscriptions: `subscriptions/listen` is a long-lived request; handle
      // it without blocking the input loop so cancellation notifications and
      // other traffic keep flowing while the stream is open.
      if (request.method == kSubscriptionsListenMethod)
      {
        handleListenRequest(request, context, outputChannel);
        return;
      }

      const jsonrpc::Response response = server->handleRequest(context, request).get();
      // Write response - convert Response variant to Message variant
      if (std::holds_alternative<jsonrpc::SuccessResponse>(response))
      {
        static_cast<void>(outputChannel->write(jsonrpc::Message {std::get<jsonrpc::SuccessResponse>(response)}));
      }
      else
      {
        static_cast<void>(outputChannel->write(jsonrpc::Message {std::get<jsonrpc::ErrorResponse>(response)}));
      }
    }
    catch (const std::exception &error)
    {
      writeError(error, errorStream);
      // Report error through error reporter if configured
      reportError(options.errorReporter, "StdioServerRunner", error.what());
      // Emit internal error response with fixed non-sensitive message
      static_cast<void>(outputChannel->write(jsonrpc::Message {jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Internal error"), request.id)}));
    }
    catch (...)
    {
      writeError("Unknown exception", errorStream);
      // Report unknown exception through error reporter if configured
      reportError(options.errorReporter, "StdioServerRunner", "Unknown exception");
      // Emit internal error response with fixed non-sensitive message
      static_cast<void>(outputChannel->write(jsonrpc::Message {jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Internal error"), request.id)}));
    }
  }
  else if (std::holds_alternative<jsonrpc::Notification>(message))
  {
    const auto &notification = std::get<jsonrpc::Notification>(message);
    try
    {
      server->handleNotification(context, notification);
    }
    catch (const std::exception &error)
    {
      writeError(error, errorStream);
      // Report error through error reporter if configured
      reportError(options.errorReporter, "StdioServerRunner", error.what());
      // For notification dispatch exceptions, emit no output
    }
    catch (...)
    {
      writeError("Unknown exception", errorStream);
      // Report unknown exception through error reporter if configured
      reportError(options.errorReporter, "StdioServerRunner", "Unknown exception");
      // For notification dispatch exceptions, emit no output
    }
  }
  else if (std::holds_alternative<jsonrpc::SuccessResponse>(message))
  {
    const auto response = jsonrpc::Response {std::get<jsonrpc::SuccessResponse>(message)};
    try
    {
      static_cast<void>(server->handleResponse(context, response));
    }
    catch (const std::exception &error)
    {
      writeError(error, errorStream);
      // Report error through error reporter if configured
      reportError(options.errorReporter, "StdioServerRunner", error.what());
      // For response dispatch exceptions, emit no output
    }
    catch (...)
    {
      writeError("Unknown exception", errorStream);
      // Report unknown exception through error reporter if configured
      reportError(options.errorReporter, "StdioServerRunner", "Unknown exception");
      // For response dispatch exceptions, emit no output
    }
  }
  else if (std::holds_alternative<jsonrpc::ErrorResponse>(message))
  {
    const auto response = jsonrpc::Response {std::get<jsonrpc::ErrorResponse>(message)};
    try
    {
      static_cast<void>(server->handleResponse(context, response));
    }
    catch (const std::exception &error)
    {
      writeError(error, errorStream);
      // Report error through error reporter if configured
      reportError(options.errorReporter, "StdioServerRunner", error.what());
      // For response dispatch exceptions, emit no output
    }
    catch (...)
    {
      writeError("Unknown exception", errorStream);
      // Report unknown exception through error reporter if configured
      reportError(options.errorReporter, "StdioServerRunner", "Unknown exception");
      // For response dispatch exceptions, emit no output
    }
  }
}

auto StdioServerRunner::startAsync() -> std::thread
{
  return std::thread(mcp::detail::threadBoundary([this]() -> void { run(); }, impl_->options.errorReporter, "StdioServerRunner"));
}

auto StdioServerRunner::stop() noexcept -> void
{
  impl_->stopRequested.store(true);
}

auto StdioServerRunner::options() const -> const StdioServerRunnerOptions &
{
  return impl_->options;
}

}  // namespace mcp::server
