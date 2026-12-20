#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/server/stdio_runner.hpp"

#include "mcp/detail/async_scope.hpp"
#include "mcp/detail/completion.hpp"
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
#include "server/server_core.hpp"
#ifndef _WIN32
#  include <poll.h>
#  include <unistd.h>

#  include "transport/posix_io.hpp"
#endif

namespace
{

constexpr std::string_view kName = "StdioServerRunner";  // NOLINT(llvm-prefer-static-over-anonymous-namespace)

/// Bound on ~StdioServerRunner waiting for a run() that is still reading on another thread (G-77
/// bounded destroy). A self-drop on the read thread never waits; this bounds the other-thread case.
/// The bound stays well under the 2 s a teardown caller allows for the runner to go away: the wake
/// ends a real-fd read at once, so the bound only caps a read the given stream cannot interrupt.
constexpr std::chrono::milliseconds kRunJoinLimit {1000};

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

/// Writes a response through the output channel. Request dispatch completes the
/// response on another thread (G-04: the reader never parks on the handler's
/// answer), so every writer serializes on the channel.
auto writeResponse(const std::shared_ptr<StdioOutputChannel> &outputChannel, const jsonrpc::Response &response) -> void
{
  static_cast<void>(std::visit([&outputChannel](const auto &typedResponse) -> void { static_cast<void>(outputChannel->write(jsonrpc::Message {typedResponse})); }, response));
}

struct StdioServerRunner::Impl
{
  explicit Impl(ServerFactory serverFactoryIn, StdioServerRunnerOptions optionsIn)
    : serverFactory(std::move(serverFactoryIn))
    , options(std::move(optionsIn))
  {
  }

  ServerFactory serverFactory;
  StdioServerRunnerOptions options;
#ifndef _WIN32
  ::mcp::transport::detail::posix_io::Wake wake;
#endif
  std::shared_ptr<Server> server;
  /// Set with release ordering once run() has assigned `server` (exactly once). stop() and the
  /// destructor read `server` from other threads; the acquire load in cancelServerWork pairs
  /// with this store.
  std::atomic<bool> serverReady {false};
  std::atomic<bool> stopRequested {false};

  /// G-77: run() liveness. run() enters one frame of this scope for its whole duration; the
  /// last handle's destructor stops the core and joins the scope with a bound - a drop on the
  /// read thread itself excludes its own frame from the join and returns at once, a drop from
  /// another thread waits for run() to end. The core outlives the handle through run()'s shared
  /// reference and destructs there.
  ::mcp::detail::AsyncScope runScope;

  /// G-04: the in-flight request dispatches. Every kickoff takes a lease of this
  /// scope and the completion carries it until its answer is delivered. run()
  /// closes and joins the scope at its end, after cancelling the server's work,
  /// so every request the reader processed is answered on the channel before the
  /// guards stop the server and close it.
  mutable ::mcp::detail::AsyncScope dispatchScope;

  /// Stops the read loop and wakes a read blocked on the stdin descriptor. Idempotent.
  auto requestStop() noexcept -> void
  {
    stopRequested.store(true);
#ifndef _WIN32
    wake.raise();
#endif
  }

  /// Ends the held server's tasks and outbound requests - the parity of the HTTP runner's stop,
  /// which answers in-flight work before it returns. Idempotent; contained: teardown must not throw.
  auto cancelServerWork() noexcept -> void
  {
    if (!serverReady.load(std::memory_order_acquire))
    {
      return;
    }
    try
    {
      server->core_->cancelTasksThenStopOutboundRequests();
    }
    catch (...)
    {
      reportCurrentException(options.errorReporter, "StdioServerRunner::stop");
    }
  }

  /// G-77: the destructor's teardown, also that of the state a move assignment replaces: stops
  /// the run, ends the held server's work and waits (bounded) for a run() on another thread to
  /// end. A call on the read thread itself excludes run()'s own frame and returns at once; the
  /// core then outlives the handle through run()'s shared reference and destructs there.
  auto shutDown() noexcept -> void
  {
    requestStop();
    cancelServerWork();
    static_cast<void>(runScope.join(kRunJoinLimit));
  }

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
  : impl_(std::make_shared<Impl>(std::move(serverFactory), std::move(options)))
{
}

StdioServerRunner::~StdioServerRunner()
{
  if (impl_ != nullptr)
  {
    impl_->shutDown();
  }
}

StdioServerRunner::StdioServerRunner(StdioServerRunner &&other) noexcept = default;

auto StdioServerRunner::operator=(StdioServerRunner &&other) noexcept -> StdioServerRunner &
{
  if (this != &other)
  {
    // The replaced state shuts down as the destructor would shut it down: a run() of it on
    // another thread would otherwise keep reading and serving with no handle left to stop it.
    if (impl_ != nullptr)
    {
      impl_->shutDown();
    }
    impl_ = std::move(other.impl_);
  }
  return *this;
}

#ifndef _WIN32
namespace
{

/// Size of the read chunk the descriptor buffer pulls per poll cycle.
constexpr std::size_t kReadChunkBytes = 4096;

/// Reads the stdin descriptor with poll() so stop() can interrupt a blocked read while the peer
/// keeps its end open and sends nothing (G-28). It waits on the descriptor and on the runner's wake
/// pipe and returns end-of-file once either is ready, feeding std::getline the way a pipe-backed
/// file buffer would so the read loop's frame semantics are preserved.
// NOLINTBEGIN(bugprone-signed-bitwise, hicpp-signed-bitwise) - poll(2) revents are short
class StdioDescriptorInputBuffer final : public std::streambuf
{
public:
  StdioDescriptorInputBuffer(int descriptor, const ::mcp::transport::detail::posix_io::Wake &wake, const std::atomic<bool> &stopRequestedIn)
    : descriptor_(descriptor)
    , wake_(&wake)
    , stopRequested_(&stopRequestedIn)
  {
  }

protected:
  auto underflow() -> int_type override
  {
    for (;;)
    {
      if (stopRequested_->load(std::memory_order_acquire) || wake_->isRaised())
      {
        return traits_type::eof();
      }

      struct pollfd descriptors[2];  // NOLINT(cppcoreguidelines-avoid-c-arrays, modernize-avoid-c-arrays) - poll(2) API
      descriptors[0] = {descriptor_, POLLIN, 0};
      descriptors[1] = {wake_->readable().get(), POLLIN, 0};
      const int ready = ::poll(descriptors, 2, -1);  // NOLINT(cppcoreguidelines-pro-bounds-array-to-pointer-decay) - poll(2) API
      if (ready < 0)
      {
        if (errno == EINTR)
        {
          continue;
        }
        return traits_type::eof();
      }
      if ((descriptors[1].revents & POLLIN) != 0)
      {
        return traits_type::eof();
      }
      if ((descriptors[0].revents & POLLIN) != 0)
      {
        const auto count = ::read(descriptor_, buffer_.data(), buffer_.size());
        if (count > 0)
        {
          char *const data = buffer_.data();
          setg(data, data, data + static_cast<std::size_t>(count));  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic) - the streambuf get area ends one past the chunk
          return traits_type::to_int_type(*data);
        }
        if (count == 0 || (errno != EINTR && errno != EAGAIN))
        {
          return traits_type::eof();
        }
        continue;
      }
      if ((descriptors[0].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0)
      {
        return traits_type::eof();
      }
    }
  }

private:
  int descriptor_;
  const ::mcp::transport::detail::posix_io::Wake *wake_;
  const std::atomic<bool> *stopRequested_;
  std::array<char, kReadChunkBytes> buffer_ {};
};
// NOLINTEND(bugprone-signed-bitwise, hicpp-signed-bitwise)

}  // namespace
#endif

auto StdioServerRunner::run() -> void
{
  if (!impl_)
  {
    throw std::logic_error(std::string(kName) + "::run: the runner was moved from");
  }
#ifndef _WIN32
  // G-28 (POSIX): read the stdin descriptor through poll so stop() interrupts a blocked read.
  StdioDescriptorInputBuffer descriptorInput(STDIN_FILENO, impl_->wake, impl_->stopRequested);
  std::istream descriptorStream(&descriptorInput);
  run(descriptorStream, std::cout, std::cerr);
#else
  // Windows: run() reads std::cin on the calling thread, and that read cannot be interrupted, so
  // a stop() is noticed when the next line or the end of the input arrives.
  run(std::cin, std::cout, std::cerr);
#endif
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
  if (!impl_)
  {
    throw std::logic_error(std::string(kName) + "::run: the runner was moved from");
  }
  // G-77: hold a shared reference so the core outlives the handle; dropping the last handle
  // (even from this read thread) must not destroy the core while run() still uses it.
  const std::shared_ptr<Impl> core = impl_;
  // G-77: the run's liveness is one frame of the core's scope. A handle destructor joining
  // from another thread waits for this frame; a drop on this thread excludes its own frame
  // from the join and returns at once. The frame ends on every exit path (exceptions too).
  const std::optional<::mcp::detail::AsyncScope::Invocation> runFrame = core->runScope.tryEnter();

  // Shared synchronized output channel: closed last (after ServerStopGuard
  // stops the server and gracefully closes open subscriptions).
  const auto outputChannel = std::make_shared<StdioOutputChannel>(output);
  const OutputChannelGuard channelGuard(outputChannel);
  // Create exactly one Server instance via the factory
  core->server = core->serverFactory();
  core->serverReady.store(true, std::memory_order_release);

  // Set up the outbound message sender to write serialized JSON-RPC through
  // the same synchronized output channel as responses and subscriptions.
  core->server->setOutboundMessageSender([outputChannel](const jsonrpc::RequestContext &, const jsonrpc::Message &message) -> void
                                         { static_cast<void>(outputChannel->write(message)); });

  // Call server->start() before processing messages
  core->server->start();

  // RAII guard ensures server->stop() is called on all exit paths (including exceptions)
  const ServerStopGuard stopGuard(core->server);
  const auto &limits = core->options.transportOptions.limits;
  const auto maxMessageSize = limits.maxMessageSizeBytes;

  const jsonrpc::RequestContext context {};

  std::string line;

  // Input loop: read lines until EOF or stop requested. The stop flag is checked before the read
  // and again before dispatch: a line that arrived after the stop was requested ends the run
  // without starting anything.
  while (!core->stopRequested.load())
  {
    if (!std::getline(input, line))
    {
      break;
    }
    if (core->stopRequested.load())
    {
      break;
    }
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

      core->processMessage(message, context, outputChannel, errorStream);
    }
    catch (const std::exception &error)
    {
      core->writeError(error, errorStream);
      // Report error through error reporter if configured
      reportError(core->options.errorReporter, "StdioServerRunner", error.what());
      // Emit parse error response with fixed non-sensitive message
      static_cast<void>(outputChannel->write(jsonrpc::Message {jsonrpc::makeUnknownIdErrorResponse(jsonrpc::makeParseError(std::nullopt, "Parse error"))}));
    }
    catch (...)
    {
      core->writeError("Unknown exception", errorStream);
      // Report unknown exception through error reporter if configured
      reportError(core->options.errorReporter, "StdioServerRunner", "Unknown exception");
      // Emit parse error response with fixed non-sensitive message
      static_cast<void>(outputChannel->write(jsonrpc::Message {jsonrpc::makeUnknownIdErrorResponse(jsonrpc::makeParseError(std::nullopt, "Parse error"))}));
    }
  }

  // G-04 end-of-run settle: close the dispatch scope (the read loop ended; no
  // new dispatch starts), cancel the server's work first - a handler awaiting a
  // peer reply gets its outbound request ended instead of waiting for a reply
  // the ended stream can no longer carry - then wait for the in-flight
  // dispatches to deliver their answers. Every request the reader processed
  // before the loop ended is answered on the channel before the guards stop the
  // server and close it. A handler that blocks beyond the cancellation is
  // waited for without a bound, as stop() waits for a running callback
  // (decision D8).
  core->dispatchScope.close();
  core->cancelServerWork();
  core->dispatchScope.join();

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

      // G-04: dispatch off the reader thread. The reader never parks on the
      // handler's answer (the HTTP runner's kickoff pattern), so a handler that
      // awaits a peer reply gets the peer's line read, answered and delivered
      // while it waits. The answer is written by the thread that completes it;
      // responses may complete out of order (id-correlated JSON-RPC) and the
      // output channel serializes the bytes.
      const jsonrpc::RequestId requestId = request.id;
      // The dispatch holds a lease of the run-end settle scope until its answer
      // is delivered (run() joins the scope before it stops the server and
      // closes the channel). The lease rides the completion in a shared holder:
      // the completion is a std::function target, which must stay copyable.
      const std::shared_ptr<::mcp::detail::AsyncScope::Lease> dispatchLease = std::make_shared<::mcp::detail::AsyncScope::Lease>();
      if (std::optional<::mcp::detail::AsyncScope::Lease> lease = dispatchScope.tryAcquire())
      {
        *dispatchLease = std::move(*lease);
      }
      ::mcp::detail::Completion<jsonrpc::Response> completion(
        [outputChannel, requestId, dispatchLease](::mcp::detail::Completion<jsonrpc::Response>::Result result) -> void
        {
          if (std::holds_alternative<jsonrpc::Response>(result))
          {
            writeResponse(outputChannel, std::get<jsonrpc::Response>(result));
            return;
          }
          // The request was answered with an error (dropped, cancelled or
          // stopped): the peer still gets an answer.
          writeResponse(outputChannel, jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Internal error"), requestId));
        });
      server->core_->asyncHandleRequest(context, request, std::move(completion));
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

auto StdioServerRunner::stop() noexcept -> void
{
  // The state, not this object, for the whole call, as the HTTP runner's stop() holds it; a
  // moved-from runner has none and its stop() does nothing.
  const std::shared_ptr<Impl> impl = impl_;
  if (impl == nullptr)
  {
    return;
  }
  // G-28: set the stop flag and raise the wake so a read loop blocked on the stdin descriptor
  // is interrupted even while the peer keeps its end open and sends nothing.
  impl->requestStop();
  // The parity of the HTTP runner's stop: the held server's tasks and outbound requests are
  // ended before stop() returns, so no in-flight work outlives the stop.
  impl->cancelServerWork();
}

auto StdioServerRunner::options() const -> const StdioServerRunnerOptions &
{
  if (!impl_)
  {
    throw std::logic_error(std::string(kName) + "::options: the runner was moved from");
  }
  return impl_->options;
}

}  // namespace mcp::server
