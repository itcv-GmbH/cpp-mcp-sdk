#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <istream>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

#include <boost/version.hpp>

// Boost.Process headers differ by version (the v1 API is the one in use):
// - Boost 1.85 and earlier: v1 API at flat paths (boost/process/*.hpp)
// - Boost 1.86 and later:   v1 API moved to boost/process/v1/*.hpp (with an
//   inline namespace); flat paths switched to the v2 API file set
#if BOOST_VERSION < 108600
#  include <boost/process/args.hpp>
#  include <boost/process/child.hpp>  // NOLINT(misc-include-cleaner)
#  include <boost/process/env.hpp>
#  include <boost/process/environment.hpp>
#  include <boost/process/io.hpp>
#  include <boost/process/pipe.hpp>
#  include <boost/process/start_dir.hpp>
#  ifndef _WIN32
#    include <boost/process/posix.hpp>
#  endif
#else
#  include <boost/process/v1/args.hpp>
#  include <boost/process/v1/child.hpp>  // NOLINT(misc-include-cleaner)
#  include <boost/process/v1/env.hpp>
#  include <boost/process/v1/environment.hpp>
#  include <boost/process/v1/io.hpp>
#  include <boost/process/v1/pipe.hpp>
#  include <boost/process/v1/start_dir.hpp>
#  ifndef _WIN32
#    include <boost/process/v1/posix.hpp>
#  endif
#endif

#include "mcp/detail/async_scope.hpp"
#include "mcp/detail/completion.hpp"
#include "mcp/jsonrpc/encode_options.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/message_functions.hpp"
#include "mcp/jsonrpc/message_validation_error.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/session.hpp"
#include "mcp/transport/stdio_attach_options.hpp"
#include "mcp/transport/stdio_client_options.hpp"
#include "mcp/transport/stdio_client_stderr_mode.hpp"
#include "mcp/transport/stdio_server_options.hpp"
#include "mcp/transport/stdio_subprocess.hpp"
#include "mcp/transport/stdio_subprocess_shutdown_options.hpp"
#include "mcp/transport/stdio_subprocess_spawn_options.hpp"
#include "mcp/transport/stdio_transport.hpp"

#ifndef _WIN32
#  include <signal.h>  // NOLINT(hicpp-deprecated-headers,modernize-deprecated-headers)
#  include <unistd.h>
#endif

#include "mcp/jsonrpc/router.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "transport/posix_io.hpp"
#include "transport/stdio_subprocess_access.hpp"

namespace mcp::transport
{
namespace detail
{

static constexpr std::uint8_t kAsciiMask = 0x80U;
static constexpr std::uint8_t kUtf8ByteMask2 = 0xE0U;
static constexpr std::uint8_t kUtf8ByteMask3 = 0xF0U;
static constexpr std::uint8_t kUtf8ByteMask4 = 0xF8U;
static constexpr std::uint8_t kUtf8Lead2 = 0xC0U;
static constexpr std::uint8_t kUtf8Lead3 = 0xE0U;
static constexpr std::uint8_t kUtf8Lead4 = 0xF0U;
static constexpr std::uint8_t kUtf8ContinuationMask = 0xC0U;
static constexpr std::uint8_t kUtf8ContinuationTag = 0x80U;
static constexpr std::uint8_t kUtf8LeadPayload2 = 0x1FU;
static constexpr std::uint8_t kUtf8LeadPayload3 = 0x0FU;
static constexpr std::uint8_t kUtf8LeadPayload4 = 0x07U;
static constexpr std::uint8_t kUtf8ContinuationPayload = 0x3FU;
static constexpr std::uint32_t kUtf8Min2 = 0x80U;
static constexpr std::uint32_t kUtf8Min3 = 0x800U;
static constexpr std::uint32_t kUtf8Min4 = 0x10000U;
static constexpr std::uint32_t kUnicodeMax = 0x10FFFFU;
static constexpr std::uint32_t kHighSurrogateMin = 0xD800U;
static constexpr std::uint32_t kHighSurrogateMax = 0xDFFFU;
static constexpr std::uint32_t kUtf8ContinuationShift = 6U;

static auto containsFramingNewline(std::string_view text) -> bool
{
  return std::any_of(text.begin(), text.end(), [](char character) -> bool { return character == '\n' || character == '\r'; });
}

static auto isValidUtf8(std::string_view text) -> bool
{
  std::size_t index = 0;
  while (index < text.size())
  {
    const auto leadByte = static_cast<unsigned char>(text[index]);

    if ((leadByte & kAsciiMask) == 0)
    {
      ++index;
      continue;
    }

    std::size_t continuationCount = 0;
    std::uint32_t codePoint = 0;

    if ((leadByte & kUtf8ByteMask2) == kUtf8Lead2)
    {
      continuationCount = 1;
      codePoint = static_cast<std::uint32_t>(leadByte & kUtf8LeadPayload2);
      if (codePoint == 0)
      {
        return false;
      }
    }
    else if ((leadByte & kUtf8ByteMask3) == kUtf8Lead3)
    {
      continuationCount = 2;
      codePoint = static_cast<std::uint32_t>(leadByte & kUtf8LeadPayload3);
    }
    else if ((leadByte & kUtf8ByteMask4) == kUtf8Lead4)
    {
      continuationCount = 3;
      codePoint = static_cast<std::uint32_t>(leadByte & kUtf8LeadPayload4);
    }
    else
    {
      return false;
    }

    if (index + continuationCount >= text.size())
    {
      return false;
    }

    for (std::size_t continuationIndex = 0; continuationIndex < continuationCount; ++continuationIndex)
    {
      const auto continuationByte = static_cast<unsigned char>(text[index + continuationIndex + 1]);
      if ((continuationByte & kUtf8ContinuationMask) != kUtf8ContinuationTag)
      {
        return false;
      }

      codePoint = (codePoint << kUtf8ContinuationShift) | static_cast<std::uint32_t>(continuationByte & kUtf8ContinuationPayload);
    }

    if ((continuationCount == 1 && codePoint < kUtf8Min2) || (continuationCount == 2 && codePoint < kUtf8Min3) || (continuationCount == 3 && codePoint < kUtf8Min4)
        || codePoint > kUnicodeMax || (codePoint >= kHighSurrogateMin && codePoint <= kHighSurrogateMax))
    {
      return false;
    }

    index += continuationCount + 1;
  }

  return true;
}

static auto logDiagnostic(std::ostream *stderrOutput, bool allowStderrLogs, std::string_view message) -> void
{
  if (!allowStderrLogs || stderrOutput == nullptr)
  {
    return;
  }

  *stderrOutput << message << '\n';
  stderrOutput->flush();
}

/// A serialized channel over a stdio output stream (G-63). Every writer of the
/// stream - the input loop's responses and parse errors, and the outbound
/// message sender that any router thread may invoke - writes through this one
/// lock, so frames never interleave. The stream is owned by the caller;
/// closing the channel refuses later writes, so a writer retained past the
/// transport call cannot touch a stream that has ended (G-64).
class OutputChannel final
{
public:
  explicit OutputChannel(std::ostream &output)
    : output_(&output)
  {
  }

  /// Serializes, framing-validates and writes @p message as one line. Throws
  /// MessageValidationError when the message cannot be framed. A write after
  /// close() is refused: the transport call this channel served has ended.
  auto write(const jsonrpc::Message &message) -> void
  {
    jsonrpc::EncodeOptions encodeOptions;
    encodeOptions.disallowEmbeddedNewlines = true;

    const std::string serializedMessage = jsonrpc::serializeMessage(message, encodeOptions);
    if (containsFramingNewline(serializedMessage))
    {
      throw jsonrpc::MessageValidationError("Serialized JSON-RPC message contains embedded newlines.");
    }

    if (!isValidUtf8(serializedMessage))
    {
      throw jsonrpc::MessageValidationError("Serialized JSON-RPC message is not valid UTF-8.");
    }

    const std::scoped_lock lock(mutex_);
    if (output_ == nullptr)
    {
      return;
    }

    *output_ << serializedMessage << '\n';
    output_->flush();
  }

  /// Refuses later writes: the transport call this channel served has ended.
  auto close() noexcept -> void
  {
    const std::scoped_lock lock(mutex_);
    output_ = nullptr;
  }

private:
  std::mutex mutex_;
  std::ostream *output_;
};

/// Writes @p response as one framed line through @p channel.
auto writeResponse(const std::shared_ptr<OutputChannel> &channel, const jsonrpc::Response &response) -> void
{
  std::visit([&channel](const auto &typedResponse) -> void { channel->write(jsonrpc::Message {typedResponse}); }, response);
}

/// G-73 correlation limit: when a request's answer cannot be delivered as
/// written - the answer failed framing validation, or the dispatch ended
/// without one - the request still gets an answer: an internal error
/// correlated with its (recoverable) request id.
auto writeCorrelatedError(const std::shared_ptr<OutputChannel> &channel, const jsonrpc::RequestId &requestId) -> void
{
  try
  {
    writeResponse(channel, jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Internal error"), requestId));
  }
  catch (const std::exception &)
  {
    // The error response itself could not be framed; there is nothing left to do.
  }
}

/// G-73: emits the unknown-id parse error for a rejected inbound line, gated on
/// emitParseErrors. The line cannot be correlated with a request (it failed
/// framing validation or did not parse), so per JSON-RPC convention the error
/// carries no id. A server-to-client request whose answer was this line is not
/// completed here; it ends on its own timeout.
auto emitUnknownIdParseError(const std::shared_ptr<OutputChannel> &channel,
                             std::ostream *stderrOutput,
                             const StdioAttachOptions &options,
                             const std::optional<std::string> &detail,
                             std::string_view failureLabel) -> void
{
  if (!options.emitParseErrors)
  {
    return;
  }

  try
  {
    const jsonrpc::ErrorResponse parseError =
      detail.has_value() ? jsonrpc::makeUnknownIdErrorResponse(jsonrpc::makeParseError(std::nullopt, *detail)) : jsonrpc::makeUnknownIdErrorResponse(jsonrpc::makeParseError());
    channel->write(jsonrpc::Message {parseError});
  }
  catch (const std::exception &writeError)
  {
    logDiagnostic(stderrOutput, options.allowStderrLogs, std::string("stdio transport failed writing ") + std::string(failureLabel) + std::string(": ") + writeError.what());
  }
}

/// RAII guard: closes and joins the dispatch scope when the transport loop
/// ends, on every exit path, so every request the loop admitted is answered on
/// the channel before run()/attach() returns (the G-04 settle).
class DispatchSettleGuard final
{
public:
  explicit DispatchSettleGuard(::mcp::detail::AsyncScope &scopeIn)
    : scope_(scopeIn)
  {
  }

  ~DispatchSettleGuard()
  {
    scope_.close();
    scope_.join();
  }

  DispatchSettleGuard(const DispatchSettleGuard &) = delete;
  auto operator=(const DispatchSettleGuard &) -> DispatchSettleGuard & = delete;
  DispatchSettleGuard(DispatchSettleGuard &&) = delete;
  auto operator=(DispatchSettleGuard &&) -> DispatchSettleGuard & = delete;

private:
  ::mcp::detail::AsyncScope &scope_;
};

/// G-64: scopes the outbound sender and the output channel to one transport
/// call (run()/attach()). When the call ends, on every exit path, the sender is
/// uninstalled and the channel closed: a late send finds no sender and writes
/// nothing, and a retained writer cannot touch a stream that has ended.
class TransportScopeGuard final
{
public:
  TransportScopeGuard(jsonrpc::Router &routerIn, std::shared_ptr<OutputChannel> channelIn)
    : router_(routerIn)
    , channel_(std::move(channelIn))
  {
  }

  ~TransportScopeGuard()
  {
    router_.setOutboundMessageSender({});
    channel_->close();
  }

  TransportScopeGuard(const TransportScopeGuard &) = delete;
  auto operator=(const TransportScopeGuard &) -> TransportScopeGuard & = delete;
  TransportScopeGuard(TransportScopeGuard &&) = delete;
  auto operator=(TransportScopeGuard &&) -> TransportScopeGuard & = delete;

private:
  jsonrpc::Router &router_;
  std::shared_ptr<OutputChannel> channel_;
};

static auto dispatchInboundMessage(jsonrpc::Router &router,
                                   const jsonrpc::Message &message,
                                   const std::shared_ptr<OutputChannel> &channel,
                                   ::mcp::detail::AsyncScope &dispatchScope) -> void
{
  const jsonrpc::RequestContext context;

  if (std::holds_alternative<jsonrpc::Request>(message))
  {
    const auto &request = std::get<jsonrpc::Request>(message);

    // G-04: dispatch off the reading thread. The reader never parks on the
    // handler's answer (the STD-2 kickoff pattern), so a handler that awaits a
    // peer reply gets the peer's line read, answered and delivered while it
    // waits. The answer is written by the thread that completes it; responses
    // may complete out of order (id-correlated JSON-RPC) and the channel
    // serializes the bytes.
    const jsonrpc::RequestId requestId = request.id;
    // The dispatch holds a lease of the settle scope until its answer is
    // delivered (the loop joins the scope before it returns). The lease rides
    // the completion in a shared holder: the completion is a std::function
    // target, which must stay copyable.
    const std::shared_ptr<::mcp::detail::AsyncScope::Lease> dispatchLease = std::make_shared<::mcp::detail::AsyncScope::Lease>();
    if (std::optional<::mcp::detail::AsyncScope::Lease> lease = dispatchScope.tryAcquire())
    {
      *dispatchLease = std::move(*lease);
    }
    ::mcp::detail::Completion<jsonrpc::Response> completion(
      [channel, requestId, dispatchLease](::mcp::detail::Completion<jsonrpc::Response>::Result result) -> void
      {
        if (std::holds_alternative<jsonrpc::Response>(result))
        {
          try
          {
            writeResponse(channel, std::get<jsonrpc::Response>(result));
          }
          catch (const std::exception &)
          {
            // G-73: the answer failed framing validation; the request still
            // gets its reply, correlated with its id.
            writeCorrelatedError(channel, requestId);
          }
          return;
        }
        // The request was answered with an error (dropped, cancelled or
        // stopped): the peer still gets an answer.
        writeCorrelatedError(channel, requestId);
      });
    router.dispatchInbound(context, request, std::move(completion));
    return;
  }

  if (std::holds_alternative<jsonrpc::Notification>(message))
  {
    const auto &notification = std::get<jsonrpc::Notification>(message);
    router.dispatchNotification(context, notification);
    return;
  }

  const jsonrpc::Response response = std::holds_alternative<jsonrpc::SuccessResponse>(message) ? jsonrpc::Response {std::get<jsonrpc::SuccessResponse>(message)}
                                                                                               : jsonrpc::Response {std::get<jsonrpc::ErrorResponse>(message)};

  static_cast<void>(router.dispatchResponse(context, response));
}

static auto routeLine(jsonrpc::Router &router,
                      std::string_view line,
                      const std::shared_ptr<OutputChannel> &channel,
                      std::ostream *stderrOutput,
                      const StdioAttachOptions &options,
                      ::mcp::detail::AsyncScope &dispatchScope) -> bool
{
  std::string normalizedLine(line);
  if (!normalizedLine.empty() && normalizedLine.back() == '\r')
  {
    normalizedLine.pop_back();
  }

  if (containsFramingNewline(normalizedLine))
  {
    logDiagnostic(stderrOutput, options.allowStderrLogs, "stdio transport rejected line containing framing newlines.");
    emitUnknownIdParseError(channel, stderrOutput, options, "Message contains embedded framing newlines.", "framing parse error");
    return false;
  }

  if (!isValidUtf8(normalizedLine))
  {
    logDiagnostic(stderrOutput, options.allowStderrLogs, "stdio transport rejected non UTF-8 input.");
    emitUnknownIdParseError(channel, stderrOutput, options, "Message is not valid UTF-8.", "UTF-8 parse error");
    return false;
  }

  if (normalizedLine.size() > options.limits.maxMessageSizeBytes)
  {
    logDiagnostic(stderrOutput,
                  options.allowStderrLogs,
                  "stdio transport rejected message exceeding max message size limit (" + std::to_string(options.limits.maxMessageSizeBytes) + " bytes).");
    emitUnknownIdParseError(channel, stderrOutput, options, "Message exceeds configured max message size.", "oversize parse error");
    return false;
  }

  try
  {
    const jsonrpc::Message message = jsonrpc::parseMessage(normalizedLine);
    dispatchInboundMessage(router, message, channel, dispatchScope);
    return true;
  }
  catch (const std::exception &error)
  {
    logDiagnostic(stderrOutput, options.allowStderrLogs, std::string("stdio transport parse failed: ") + error.what());
    emitUnknownIdParseError(channel, stderrOutput, options, std::nullopt, "parse error");
    return false;
  }
}

static auto routeFramedInput(
  jsonrpc::Router &router, std::istream &input, const std::shared_ptr<OutputChannel> &channel, std::ostream *stderrOutput, const StdioAttachOptions &options) -> void
{
  ::mcp::detail::AsyncScope dispatchScope;
  const DispatchSettleGuard settleGuard(dispatchScope);

  std::string line;
  while (std::getline(input, line))
  {
    if (input.eof())
    {
      logDiagnostic(stderrOutput, options.allowStderrLogs, "stdio transport rejected unterminated EOF frame.");
      return;
    }

    static_cast<void>(routeLine(router, line, channel, stderrOutput, options, dispatchScope));
  }
}

}  // namespace detail

namespace
{

// Boost.Process v1 namespace differs by version:
// - Boost 1.85 and earlier: boost::process
// - Boost 1.86 and later:   boost::process::v1 (inline namespace)
#if BOOST_VERSION < 108600
namespace bp = boost::process;
#else
namespace bp = boost::process::v1;
#endif

constexpr auto kShutdownForceWaitTimeout = std::chrono::milliseconds {500};
constexpr auto kProcessPollInterval = std::chrono::milliseconds {10};

// NOLINTNEXTLINE(llvm-prefer-static-over-anonymous-namespace)
auto sanitizeTimeout(std::chrono::milliseconds timeout) -> std::chrono::milliseconds
{
  if (timeout < std::chrono::milliseconds::zero())
  {
    return std::chrono::milliseconds::zero();
  }

  return timeout;
}

// NOLINTNEXTLINE(llvm-prefer-static-over-anonymous-namespace)
auto buildSubprocessEnvironment(const std::vector<std::string> &envOverrides) -> bp::environment
{
  bp::environment environment = boost::this_process::environment();
  for (const std::string &entry : envOverrides)
  {
    const std::size_t separatorIndex = entry.find('=');
    if (separatorIndex == std::string::npos || separatorIndex == 0)
    {
      throw std::invalid_argument("Environment overrides must use KEY=VALUE format.");
    }

    const std::string key = entry.substr(0, separatorIndex);
    const std::string value = entry.substr(separatorIndex + 1);
    environment[key] = value;
  }

  return environment;
}

struct SpawnCommand
{
  std::string executable;
  std::vector<std::string> arguments;
};

// NOLINTNEXTLINE(llvm-prefer-static-over-anonymous-namespace)
auto buildSpawnCommand(const StdioSubprocessSpawnOptions &options) -> SpawnCommand
{
  if (options.argv.empty())
  {
    throw std::invalid_argument("Subprocess argv must include at least the executable path.");
  }

  SpawnCommand command;
  command.executable = options.argv.front();
  if (options.argv.size() > 1)
  {
    command.arguments.assign(options.argv.begin() + 1, options.argv.end());
  }

  return command;
}

#ifndef _WIN32
template<typename ProcessType>
// NOLINTNEXTLINE(llvm-prefer-static-over-anonymous-namespace)
auto signalProcess(ProcessType &process, int signalNumber) -> void
{
  if (!process.valid())
  {
    return;
  }

  if (::kill(process.id(), signalNumber) != 0 && errno != ESRCH)
  {
    throw std::system_error(errno, std::system_category(), "Failed to signal child process.");
  }
}
#endif

/// How much of a child's stderr output is kept: the end of it.
constexpr std::size_t kStderrTailBytes = std::size_t {64} * 1024U;

/// The last kStderrTailBytes bytes a child wrote to stderr.
class StderrTail final
{
public:
  auto append(std::string_view bytes) -> void
  {
    const std::scoped_lock lock(mutex_);
    appendLocked(bytes);
  }

#ifndef _WIN32
  /// Takes in what the child wrote to @p source, without waiting. True once the child's stderr
  /// has ended.
  auto drain(const detail::posix_io::Descriptor &source) -> bool
  {
    const std::scoped_lock lock(mutex_);
    std::array<char, kChunkBytes> chunk {};
    // Bounded, so that a child that floods stderr does not keep its reader from stdout.
    for (std::size_t round = 0; round < kChunksPerDrain; ++round)
    {
      const detail::posix_io::IoResult result = detail::posix_io::readSome(source, chunk.data(), chunk.size());
      if (result.status != detail::posix_io::IoStatus::kDone)
      {
        return result.status == detail::posix_io::IoStatus::kEnded;
      }
      appendLocked(std::string_view(chunk.data(), result.bytes));
    }
    return false;
  }

  /// Takes in what remains of the child's output in @p source, up to the pipe's end. True once
  /// the child's stderr has ended. False when the pipe holds nothing to read for now: a writer
  /// the child left behind can end the drain as well, so the wait for exit stays bounded.
  auto drainToEnd(const detail::posix_io::Descriptor &source) -> bool
  {
    const std::scoped_lock lock(mutex_);
    std::array<char, kChunkBytes> chunk {};
    for (;;)
    {
      const detail::posix_io::IoResult result = detail::posix_io::readSome(source, chunk.data(), chunk.size());
      if (result.status == detail::posix_io::IoStatus::kEnded)
      {
        return true;
      }
      if (result.status != detail::posix_io::IoStatus::kDone)
      {
        return false;
      }
      appendLocked(std::string_view(chunk.data(), result.bytes));
    }
  }
#endif

  [[nodiscard]] auto text() const -> std::string
  {
    const std::scoped_lock lock(mutex_);
    return text_;
  }

private:
  static constexpr std::size_t kChunkBytes = 4096;
  static constexpr std::size_t kChunksPerDrain = 16;

  auto appendLocked(std::string_view bytes) -> void
  {
    if (bytes.size() >= kStderrTailBytes)
    {
      text_.assign(bytes.substr(bytes.size() - kStderrTailBytes));
      return;
    }
    text_.append(bytes);
    if (text_.size() > kStderrTailBytes)
    {
      text_.erase(0, text_.size() - kStderrTailBytes);
    }
  }

  mutable std::mutex mutex_;
  std::string text_;
};

}  // namespace

#ifdef _WIN32

// Windows: blocking streams over anonymous pipes. A read or a write that is in progress ends
// only when the child ends, and a thread reads the child's stderr.
struct StdioSubprocess::Impl
{
  bp::child process;
  bp::opstream stdinPipe;
  bp::ipstream stdoutPipe;
  bp::ipstream stderrPipe;
  StdioClientStderrMode stderrMode = StdioClientStderrMode::kCapture;
  bool stdinClosed = false;
  std::optional<int> exitCode;
  std::thread stderrReader;
  StderrTail stderrTail;
  ErrorReporter errorReporter;

  Impl() = default;

  ~Impl() { joinStderrCapture(); }

  Impl(const Impl &) = delete;
  auto operator=(const Impl &) -> Impl & = delete;
  Impl(Impl &&) = delete;
  auto operator=(Impl &&) -> Impl & = delete;

  auto startStderrCapture() -> void
  {
    if (stderrMode != StdioClientStderrMode::kCapture)
    {
      return;
    }

    stderrReader = std::thread(
      [this]() noexcept -> void
      {
        try
        {
          std::string line;
          while (std::getline(stderrPipe, line))
          {
            line.push_back('\n');
            stderrTail.append(line);
          }
        }
        catch (...)
        {
          // Suppress all exceptions from background thread
          reportCurrentException(errorReporter, "StdioSubprocess::stderrReader");
        }
      });
  }

  auto joinStderrCapture() noexcept -> void
  {
    if (stderrReader.joinable())
    {
      stderrReader.join();
    }
  }

  auto closeStdinPipe() noexcept -> void
  {
    if (stdinClosed)
    {
      return;
    }

    try
    {
      stdinPipe.flush();
      stdinPipe.pipe().close();
    }
    catch (...)
    {
      stdinPipe.clear();
    }

    stdinClosed = true;
  }

  auto markExited() -> void
  {
    exitCode = process.exit_code();
    joinStderrCapture();
  }

  auto writeSome(std::string_view bytes) -> std::size_t
  {
    stdinPipe.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    stdinPipe.flush();
    if (!stdinPipe.good())
    {
      throw std::runtime_error("Failed writing to subprocess stdin.");
    }
    return bytes.size();
  }

  // NOLINTNEXTLINE(readability-convert-member-functions-to-static) - same interface as on POSIX
  auto waitWritable() -> bool { return true; }

  auto writeLine(std::string_view line) -> void
  {
    stdinPipe << line << '\n';
    stdinPipe.flush();
    if (!stdinPipe.good())
    {
      throw std::runtime_error("Failed writing to subprocess stdin.");
    }
  }

  auto readLine(std::string &line, std::size_t maxLineBytes) -> detail::StdioLineRead
  {
    if (!std::getline(stdoutPipe, line))
    {
      return detail::StdioLineRead::kEnd;
    }
    if (maxLineBytes != 0 && line.size() > maxLineBytes)
    {
      line.clear();
      return detail::StdioLineRead::kTooLong;
    }
    return detail::StdioLineRead::kLine;
  }

  auto interrupt() noexcept -> void {}

  auto waitBeforeNextExitCheck() -> void { std::this_thread::sleep_for(kProcessPollInterval); }
};

#else

// POSIX: the parent's ends of the pipes are read and written without blocking, and every wait
// for the child ends when interrupt() is called. No child started later inherits them, and no
// thread exists for the child: its stderr is taken in by the thread that waits for it, in
// readLine() and in waitForExit().
struct StdioSubprocess::Impl
{
  bp::child process;
  StdioClientStderrMode stderrMode = StdioClientStderrMode::kCapture;
  bool stdinClosed = false;
  std::optional<int> exitCode;

  detail::posix_io::Descriptor stdinWrite;
  detail::posix_io::Descriptor stdoutRead;
  /// Valid in capture mode.
  detail::posix_io::Descriptor stderrRead;
  std::atomic<bool> stderrEnded {false};
  StderrTail stderrTail;
  detail::posix_io::Wake wake;

  // What follows belongs to the thread that reads lines.
  /// Output of the child that no line was made of yet, from lineStart on.
  std::string unread;
  std::size_t lineStart = 0;
  /// No newline lies before this index.
  std::size_t scanned = 0;
  bool stdoutEnded = false;
  /// The line being read was reported as too long; the rest of it is dropped as it arrives.
  bool droppingLine = false;

  auto closeStdinPipe() noexcept -> void
  {
    stdinWrite.reset();
    stdinClosed = true;
  }

  /// Records the exit and takes in the end of the child's stderr: the child can write between
  /// the last poll drain and the exit check that saw it end, so the wait for exit reports an
  /// exit only once everything the child wrote is in the tail.
  auto markExited() -> void
  {
    exitCode = process.exit_code();
    drainStderrToEnd();
  }

  auto interrupt() noexcept -> void { wake.raise(); }

  [[nodiscard]] auto stderrOpen() const noexcept -> bool { return stderrRead.valid() && !stderrEnded.load(std::memory_order_acquire); }

  auto drainStderr() -> void
  {
    if (stderrOpen() && stderrTail.drain(stderrRead))
    {
      stderrEnded.store(true, std::memory_order_release);
    }
  }

  auto drainStderrToEnd() -> void
  {
    if (stderrOpen() && stderrTail.drainToEnd(stderrRead))
    {
      stderrEnded.store(true, std::memory_order_release);
    }
  }

  auto waitBeforeNextExitCheck() -> void
  {
    if (!stderrOpen())
    {
      std::this_thread::sleep_for(kProcessPollInterval);
      return;
    }
    if (detail::posix_io::waitReadable(&stderrRead, nullptr, nullptr, kProcessPollInterval).first)
    {
      drainStderr();
    }
  }

  // NOLINTNEXTLINE(readability-make-member-function-const) - it writes to the child
  auto writeSome(std::string_view bytes) -> std::size_t
  {
    std::size_t written = 0;
    while (written < bytes.size())
    {
      if (wake.isRaised())
      {
        throw std::runtime_error("Writing to subprocess stdin was interrupted.");
      }
      const detail::posix_io::IoResult result = detail::posix_io::writeSome(stdinWrite, bytes.substr(written));
      if (result.status == detail::posix_io::IoStatus::kEnded)
      {
        throw std::runtime_error("Failed writing to subprocess stdin: the subprocess no longer reads it.");
      }
      if (result.status == detail::posix_io::IoStatus::kWouldBlock)
      {
        break;
      }
      written += result.bytes;
    }
    return written;
  }

  [[nodiscard]] auto waitWritable() const -> bool { return detail::posix_io::waitWritable(stdinWrite, wake); }

  auto writeLine(std::string_view line) -> void
  {
    std::string framed;
    framed.reserve(line.size() + 1);
    framed.append(line);
    framed.push_back('\n');

    std::string_view rest = framed;
    for (;;)
    {
      rest.remove_prefix(writeSome(rest));
      if (rest.empty())
      {
        return;
      }
      if (!waitWritable())
      {
        throw std::runtime_error("Writing to subprocess stdin was interrupted.");
      }
    }
  }

  /// Waits for output of the child and takes it in. False once interrupt() was called.
  auto fill() -> bool
  {
    std::array<char, kReadChunkBytes> chunk {};
    for (;;)
    {
      const detail::posix_io::Readable ready = detail::posix_io::waitReadable(&stdoutRead, stderrOpen() ? &stderrRead : nullptr, &wake, std::chrono::milliseconds {-1});
      if (ready.woken)
      {
        return false;
      }
      if (ready.second)
      {
        drainStderr();
      }
      if (!ready.first)
      {
        continue;
      }

      const detail::posix_io::IoResult result = detail::posix_io::readSome(stdoutRead, chunk.data(), chunk.size());
      if (result.status == detail::posix_io::IoStatus::kDone)
      {
        unread.append(chunk.data(), result.bytes);
        return true;
      }
      if (result.status == detail::posix_io::IoStatus::kEnded)
      {
        stdoutEnded = true;
        return true;
      }
    }
  }

  auto forgetUnread() noexcept -> void
  {
    unread.clear();
    lineStart = 0;
    scanned = 0;
  }

  /// Makes a line of the unread output up to @p newline. Nothing when that was the rest of a
  /// line already reported as too long.
  auto takeLine(std::size_t newline, std::string &line, std::size_t maxLineBytes) -> std::optional<detail::StdioLineRead>
  {
    const std::size_t length = newline - lineStart;
    const bool restOfDroppedLine = droppingLine;
    const bool tooLong = !restOfDroppedLine && maxLineBytes != 0 && length > maxLineBytes;
    if (!restOfDroppedLine && !tooLong)
    {
      line.assign(unread, lineStart, length);
    }
    droppingLine = false;
    lineStart = newline + 1;
    scanned = lineStart;
    if (lineStart == unread.size())
    {
      forgetUnread();
    }
    else if (lineStart >= kCompactAfterBytes)
    {
      unread.erase(0, lineStart);
      lineStart = 0;
      scanned = 0;
    }

    if (restOfDroppedLine)
    {
      return std::nullopt;
    }
    return tooLong ? detail::StdioLineRead::kTooLong : detail::StdioLineRead::kLine;
  }

  auto readLine(std::string &line, std::size_t maxLineBytes) -> detail::StdioLineRead
  {
    for (;;)
    {
      if (const std::size_t newline = unread.find('\n', scanned); newline != std::string::npos)
      {
        if (const std::optional<detail::StdioLineRead> taken = takeLine(newline, line, maxLineBytes); taken.has_value())
        {
          return *taken;
        }
        continue;
      }
      scanned = unread.size();

      if (droppingLine)
      {
        forgetUnread();
      }
      else if (maxLineBytes != 0 && unread.size() - lineStart > maxLineBytes)
      {
        // No end of the line in sight: it is reported now and dropped as the rest arrives.
        droppingLine = true;
        forgetUnread();
        return detail::StdioLineRead::kTooLong;
      }

      if (stdoutEnded)
      {
        if (droppingLine || lineStart == unread.size())
        {
          return detail::StdioLineRead::kEnd;
        }
        // Like std::getline(): what the child wrote last without a newline is a line.
        line.assign(unread, lineStart, std::string::npos);
        forgetUnread();
        return detail::StdioLineRead::kLine;
      }

      if (!fill())
      {
        return detail::StdioLineRead::kEnd;
      }
    }
  }

  static constexpr std::size_t kReadChunkBytes = std::size_t {16} * 1024U;
  static constexpr std::size_t kCompactAfterBytes = std::size_t {64} * 1024U;
};

#endif

StdioSubprocess::StdioSubprocess() = default;

StdioSubprocess::StdioSubprocess(std::unique_ptr<Impl> impl)
  : impl_(std::move(impl))
{
}

StdioSubprocess::~StdioSubprocess()
{
  // NOLINTBEGIN(clang-analyzer-optin.cplusplus.VirtualCall) - Boost.Process internal
  static_cast<void>(shutdown());
  impl_.reset();
  // NOLINTEND(clang-analyzer-optin.cplusplus.VirtualCall)
}

StdioSubprocess::StdioSubprocess(StdioSubprocess &&other) noexcept = default;

auto StdioSubprocess::operator=(StdioSubprocess &&other) noexcept -> StdioSubprocess &
{
  if (this != &other)
  {
    // The subprocess this object held ends like one that is destroyed.
    static_cast<void>(shutdown());
    impl_ = std::move(other.impl_);
  }
  return *this;
}

auto StdioSubprocess::valid() const noexcept -> bool
{
  return impl_ != nullptr && impl_->process.valid();
}

auto StdioSubprocess::writeLine(std::string_view line) -> void
{
  if (!valid())
  {
    throw std::runtime_error("Cannot write to an invalid subprocess.");
  }

  if (impl_->stdinClosed)
  {
    throw std::runtime_error("Cannot write to subprocess after stdin was closed.");
  }

  if (detail::containsFramingNewline(line))
  {
    throw std::invalid_argument("Subprocess writeLine expects a single line without framing newlines.");
  }

  impl_->writeLine(line);
}

auto StdioSubprocess::readLine(std::string &line) -> bool
{
  if (!valid())
  {
    throw std::runtime_error("Cannot read from an invalid subprocess.");
  }

  return impl_->readLine(line, 0) == detail::StdioLineRead::kLine;
}

auto StdioSubprocess::closeStdin() noexcept -> void
{
  if (impl_ == nullptr)
  {
    return;
  }

  impl_->closeStdinPipe();
}

auto StdioSubprocess::waitForExit(std::chrono::milliseconds timeout) -> bool
{
  if (!valid())
  {
    return true;
  }

  const auto boundedTimeout = sanitizeTimeout(timeout);
  const auto timeoutDeadline = std::chrono::steady_clock::now() + boundedTimeout;
  while (true)
  {
    std::error_code runningError;
    const bool stillRunning = impl_->process.running(runningError);
    if (runningError)
    {
      throw std::system_error(runningError, "Failed waiting for subprocess exit.");
    }

    if (!stillRunning)
    {
      impl_->markExited();
      return true;
    }

    if (std::chrono::steady_clock::now() >= timeoutDeadline)
    {
      return false;
    }

    impl_->waitBeforeNextExitCheck();
  }
}

auto StdioSubprocess::shutdown(StdioSubprocessShutdownOptions options) noexcept -> bool
{
  if (impl_ == nullptr)
  {
    return true;
  }

  try
  {
    impl_->closeStdinPipe();

    if (waitForExit(options.waitForExitTimeout))
    {
      return true;
    }

#ifdef _WIN32
    std::error_code terminateError;
    impl_->process.terminate(terminateError);
    static_cast<void>(terminateError);

    if (waitForExit(options.waitAfterTerminateTimeout))
    {
      return true;
    }

    impl_->process.terminate(terminateError);
    static_cast<void>(terminateError);
#else
    signalProcess(impl_->process, SIGTERM);
    if (waitForExit(options.waitAfterTerminateTimeout))
    {
      return true;
    }

    signalProcess(impl_->process, SIGKILL);  // NOLINT(misc-include-cleaner)
#endif

    if (!waitForExit(kShutdownForceWaitTimeout))
    {
      std::error_code waitError;
      impl_->process.wait(waitError);
      if (waitError)
      {
        return false;
      }

      impl_->markExited();
    }

    return true;
  }
  catch (...)
  {
    return false;
  }
}

auto StdioSubprocess::isRunning() -> bool
{
  if (!valid())
  {
    return false;
  }

  std::error_code runningError;
  const bool running = impl_->process.running(runningError);
  if (runningError)
  {
    throw std::system_error(runningError, "Failed to query subprocess state.");
  }

  if (!running)
  {
    impl_->markExited();
  }

  return running;
}

auto StdioSubprocess::exitCode() const -> std::optional<int>
{
  if (impl_ == nullptr)
  {
    return std::nullopt;
  }

  return impl_->exitCode;
}

auto StdioSubprocess::capturedStderr() const -> std::string
{
  if (impl_ == nullptr)
  {
    return {};
  }

  return impl_->stderrTail.text();
}

auto detail::StdioSubprocessAccess::readLine(StdioSubprocess &subprocess, std::string &line, std::size_t maxLineBytes) -> StdioLineRead
{
  if (!subprocess.valid())
  {
    throw std::runtime_error("Cannot read from an invalid subprocess.");
  }

  return subprocess.impl_->readLine(line, maxLineBytes);
}

auto detail::StdioSubprocessAccess::interrupt(StdioSubprocess &subprocess) noexcept -> void
{
  if (subprocess.impl_ != nullptr)
  {
    subprocess.impl_->interrupt();
  }
}

auto detail::StdioSubprocessAccess::writeSome(StdioSubprocess &subprocess, std::string_view bytes) -> std::size_t
{
  if (!subprocess.valid())
  {
    throw std::runtime_error("Cannot write to an invalid subprocess.");
  }
  if (subprocess.impl_->stdinClosed)
  {
    throw std::runtime_error("Cannot write to subprocess after stdin was closed.");
  }

  return subprocess.impl_->writeSome(bytes);
}

auto detail::StdioSubprocessAccess::waitWritable(StdioSubprocess &subprocess) -> bool
{
  return subprocess.impl_ != nullptr && subprocess.impl_->waitWritable();
}

StdioTransport::StdioTransport(StdioServerOptions /*options*/)
{
  throw std::logic_error(
    "StdioTransport instance constructors are deprecated and throws. "
    "For servers, use static StdioTransport::run(). "
    "For clients, use mcp::Client::connectStdio() or StdioTransport::spawnSubprocess().");
}

StdioTransport::StdioTransport(const StdioClientOptions & /*options*/)
{
  throw std::logic_error(
    "StdioTransport instance constructors are deprecated and throws. "
    "For servers, use static StdioTransport::run(). "
    "For clients, use mcp::Client::connectStdio() or StdioTransport::spawnSubprocess().");
}

auto StdioTransport::attach(std::weak_ptr<Session> /*session*/) -> void
{
  throw std::logic_error(
    "StdioTransport::attach() is deprecated and throws. "
    "For servers, use static StdioTransport::run(). "
    "For clients, use mcp::Client::connectStdio().");
}

auto StdioTransport::start() -> void
{
  throw std::logic_error(
    "StdioTransport::start() is deprecated and throws. "
    "Use static StdioTransport::run() instead.");
}

auto StdioTransport::stop() -> void
{
  throw std::logic_error(
    "StdioTransport::stop() is deprecated and throws. "
    "Use static StdioTransport::run() instead.");
}

auto StdioTransport::isRunning() const noexcept -> bool
{
  return false;
}

auto StdioTransport::send(jsonrpc::Message /*message*/) -> void
{
  throw std::logic_error(
    "StdioTransport::send() is deprecated and throws. "
    "For servers, use static StdioTransport::run(). "
    "For clients, use mcp::Client::connectStdio().");
}

auto StdioTransport::run(jsonrpc::Router &router, StdioServerOptions options) -> void
{
  StdioAttachOptions attachOptions;
  attachOptions.allowStderrLogs = options.allowStderrLogs;
  attachOptions.emitParseErrors = true;
  attachOptions.limits = options.limits;

  // G-63: one serialized channel over the output stream. The outbound sender
  // (any router thread) and the input loop (responses, parse errors) both
  // write through it, so frames never interleave.
  const auto channel = std::make_shared<detail::OutputChannel>(std::cout);
  router.setOutboundMessageSender([channel](const jsonrpc::RequestContext &, const jsonrpc::Message &outboundMessage) -> void { channel->write(outboundMessage); });

  // G-64: scope the sender and the channel to this call. On every exit path
  // the sender is uninstalled and the channel closed, so a late send writes
  // nothing and a retained writer cannot touch std::cout after the call ends.
  const detail::TransportScopeGuard scopeGuard(router, channel);

  detail::routeFramedInput(router, std::cin, channel, options.allowStderrLogs ? &std::cerr : nullptr, attachOptions);
}

auto StdioTransport::attach(jsonrpc::Router &router, std::istream &serverStdout, std::ostream &serverStdin, StdioAttachOptions options) -> void
{
  // G-63: one serialized channel over the attached output stream. The outbound
  // sender (any router thread) and the input loop (responses, parse errors)
  // both write through it, so frames never interleave.
  const auto channel = std::make_shared<detail::OutputChannel>(serverStdin);
  router.setOutboundMessageSender([channel](const jsonrpc::RequestContext &, const jsonrpc::Message &outboundMessage) -> void { channel->write(outboundMessage); });

  // G-64: scope the sender and the channel to this call. On every exit path
  // the sender is uninstalled and the channel closed, so a late send writes
  // nothing and a retained writer cannot touch the attached stream after the
  // call ends.
  const detail::TransportScopeGuard scopeGuard(router, channel);

  detail::routeFramedInput(router, serverStdout, channel, options.allowStderrLogs ? &std::cerr : nullptr, options);
}

auto StdioTransport::routeIncomingLine(jsonrpc::Router &router, std::string_view line, std::ostream &output, std::ostream *stderrOutput, StdioAttachOptions options) -> bool
{
  const auto channel = std::make_shared<detail::OutputChannel>(output);
  ::mcp::detail::AsyncScope dispatchScope;
  const bool routed = detail::routeLine(router, line, channel, stderrOutput, options, dispatchScope);
  // One-shot contract: a request routed here is answered before the call
  // returns (the settle), as with the synchronous dispatch it replaces.
  dispatchScope.close();
  dispatchScope.join();
  return routed;
}

auto StdioTransport::spawnSubprocess(const StdioSubprocessSpawnOptions &options) -> StdioSubprocess
{
  const SpawnCommand command = buildSpawnCommand(options);
  const bp::environment environment = buildSubprocessEnvironment(options.envOverrides);

  auto impl = std::make_unique<StdioSubprocess::Impl>();
  impl->stderrMode = options.stderrMode;

  const bool useStartDir = !options.cwd.empty();
  const auto spawnChild = [&](auto &&...ioOptions) -> bp::child
  {
    if (useStartDir)
    {
      return bp::child(command.executable, bp::args(command.arguments), bp::env(environment), bp::start_dir(options.cwd), std::forward<decltype(ioOptions)>(ioOptions)...);
    }

    return bp::child(command.executable, bp::args(command.arguments), bp::env(environment), std::forward<decltype(ioOptions)>(ioOptions)...);
  };

#ifdef _WIN32
  impl->errorReporter = options.errorReporter;
  switch (options.stderrMode)
  {
    case StdioClientStderrMode::kCapture:
      impl->process = spawnChild(bp::std_in = impl->stdinPipe, bp::std_out = impl->stdoutPipe, bp::std_err = impl->stderrPipe);
      impl->startStderrCapture();
      break;
    case StdioClientStderrMode::kForward:
      impl->process = spawnChild(bp::std_in = impl->stdinPipe, bp::std_out = impl->stdoutPipe);
      break;
    case StdioClientStderrMode::kIgnore:
      impl->process = spawnChild(bp::std_in = impl->stdinPipe, bp::std_out = impl->stdoutPipe, bp::std_err = bp::null);
      break;
  }
#else
  // The child gets its ends as descriptors 0 to 2. Its ends in this process close when this
  // function returns; the other ends are closed in every process started later.
  detail::posix_io::Pipe toChild = detail::posix_io::makePipe();
  detail::posix_io::Pipe fromChild = detail::posix_io::makePipe();
  const auto childStdin = bp::posix::fd.bind(STDIN_FILENO, toChild.read.get());
  const auto childStdout = bp::posix::fd.bind(STDOUT_FILENO, fromChild.write.get());
  switch (options.stderrMode)
  {
    case StdioClientStderrMode::kCapture:
    {
      detail::posix_io::Pipe errorsFromChild = detail::posix_io::makePipe();
      impl->process = spawnChild(childStdin, childStdout, bp::posix::fd.bind(STDERR_FILENO, errorsFromChild.write.get()));
      impl->stderrRead = std::move(errorsFromChild.read);
      detail::posix_io::setNonBlocking(impl->stderrRead);
      break;
    }
    case StdioClientStderrMode::kForward:
      impl->process = spawnChild(childStdin, childStdout);
      break;
    case StdioClientStderrMode::kIgnore:
      impl->process = spawnChild(childStdin, childStdout, bp::std_err = bp::null);
      break;
  }
  impl->stdinWrite = std::move(toChild.write);
  impl->stdoutRead = std::move(fromChild.read);
  detail::posix_io::setNonBlocking(impl->stdinWrite);
  detail::posix_io::setNonBlocking(impl->stdoutRead);
  detail::posix_io::prepareForWriteSome(impl->stdinWrite);
#endif

  return StdioSubprocess(std::move(impl));
}

}  // namespace mcp::transport
