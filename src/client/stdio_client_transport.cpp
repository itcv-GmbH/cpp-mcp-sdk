#include <atomic>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>

#include "client/client_core.hpp"
#include "mcp/detail/async_scope.hpp"
#include "mcp/detail/completion.hpp"
#include "mcp/jsonrpc/encode_options.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/message_functions.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/runtime/runtime.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/transport/stdio_client_options.hpp"
#include "mcp/transport/stdio_client_stderr_mode.hpp"
#include "mcp/transport/stdio_subprocess.hpp"
#include "mcp/transport/stdio_subprocess_spawn_options.hpp"
#include "mcp/transport/stdio_transport.hpp"
#include "mcp/transport/transport.hpp"
#include "runtime/reader_thread.hpp"
#include "transport/http/waiting_caller.hpp"
#include "transport/stdio_subprocess_access.hpp"

namespace mcp::client
{
namespace
{

using SendCompletion = ::mcp::detail::Completion<void>;
using SubprocessAccess = transport::detail::StdioSubprocessAccess;
using transport::detail::StdioLineRead;
using Strand = boost::asio::strand<boost::asio::any_io_executor>;

constexpr std::string_view kNotRunning = "Stdio subprocess transport must be running before send().";
constexpr std::string_view kStopped = "Stdio subprocess transport stopped before the message was written.";
constexpr std::string_view kClosed = "Stdio subprocess transport closed";

/// What the transport calls. Shared with the work it posts, which may outlive it.
struct StdioCallbacks
{
  /// Every message of the child. Runs no code of the application and does not block.
  std::function<void(const jsonrpc::Message &)> inboundMessageHandler;
  /// The child's output ended, or cannot be used any more, without stop(): why.
  std::function<void(std::string_view)> onDisconnected;
  ErrorReporter errorReporter;
  std::size_t maxMessageBytes = 0;
};

/// A message on its way to the child: its line, newline included.
struct PendingWrite
{
  std::string bytes;
  std::size_t written = 0;
  SendCompletion completion;
};

/// One child and the work around it; shared by the transport, the thread that reads the
/// child's output and the work both post. It holds no thread, so whichever of them lets go of
/// it last may do so.
struct StdioChannel
{
  StdioChannel(transport::StdioSubprocess child, const runtime::Runtime &runtime)
    : subprocess(std::move(child))
    , deliverStrand(boost::asio::make_strand(runtime.ioExecutor()))
    , writeStrand(boost::asio::make_strand(runtime.blockingExecutor()))
  {
  }

  transport::StdioSubprocess subprocess;
  /// False once stop() was called or the child's output ended.
  std::atomic<bool> running {true};
  /// Entered by whatever hands a line of the child, or the end of its output, to the client.
  /// stop() closes it and waits for what is inside.
  ::mcp::detail::AsyncScope deliveries;
  /// Entered by a write to the child. stop() closes it and waits for what is inside.
  ::mcp::detail::AsyncScope writes;
  /// The child's lines reach the client one after the other, on the runtime's I/O executor.
  Strand deliverStrand;
  /// Where a write goes on that the child did not take at once, and the writes queued behind
  /// it: the runtime's blocking executor, so a child that does not read keeps one of its
  /// threads and no other.
  Strand writeStrand;

  /// Guards the two members below. Held for no write and no call out of this file.
  std::mutex writeMutex;
  /// One thread at a time writes to the child: the one that set this.
  bool writerActive = false;
  /// What other threads sent while a writer was active, in the order they sent it.
  std::deque<std::shared_ptr<PendingWrite>> writeQueue;
};

}  // namespace

static auto sendFailure(std::string_view message) -> SendCompletion::Error
{
  return SendCompletion::Error::failed(std::string(message), std::make_exception_ptr(std::runtime_error(std::string(message))));
}

/// What a thread of the transport reports with. Such a thread runs no code of the application,
/// also not once the runtime has been shut down, when a report is made where it is raised:
/// the report goes to the handler executor, and a runtime that was shut down lets go of it.
static auto reporterForThreads(const std::shared_ptr<runtime::Runtime> &runtime, const ErrorReporter &reporter) -> ErrorReporter
{
  if (!reporter)
  {
    return {};
  }

  return [runtime, reporter](const ErrorEvent &event) -> void
  {
    try
    {
      boost::asio::post(runtime->handlerExecutor(),
                        [reporter, component = std::string(event.component()), message = std::string(event.message())]() -> void { reportError(reporter, component, message); });
    }
    catch (...)  // NOLINT(bugprone-empty-catch)
    {
      // Not posted: nobody is told.
    }
  };
}

/// On the deliver strand: a line of the child.
static auto deliverLine(StdioChannel &channel, const StdioCallbacks &callbacks, const std::string &line) -> void
{
  const auto delivery = channel.deliveries.tryEnter();
  if (!delivery.has_value() || !callbacks.inboundMessageHandler)
  {
    return;
  }

  try
  {
    callbacks.inboundMessageHandler(jsonrpc::parseMessage(line));
  }
  catch (const std::exception &error)
  {
    reportError(callbacks.errorReporter, "SubprocessStdioClientTransport::parseMessage", error.what());
  }
  catch (...)
  {
    reportError(callbacks.errorReporter, "SubprocessStdioClientTransport::parseMessage", "Unknown exception");
  }
}

/// On the deliver strand, after every line read before it: the child's output has ended, or
/// reading it failed for @p failure.
static auto deliverEnd(StdioChannel &channel, const StdioCallbacks &callbacks, const std::string &failure) -> void
{
  const auto delivery = channel.deliveries.tryEnter();
  if (!delivery.has_value() || !channel.running.exchange(false))
  {
    return;  // stop() got there first
  }

  if (!failure.empty())
  {
    reportError(callbacks.errorReporter, "SubprocessStdioClientTransport::readLine", failure);
  }
  if (!callbacks.onDisconnected)
  {
    return;
  }

  try
  {
    callbacks.onDisconnected(failure.empty() ? kClosed : std::string_view(failure));
  }
  catch (...)
  {
    reportCurrentException(callbacks.errorReporter, "SubprocessStdioClientTransport::onDisconnected");
  }
}

/// The body of the reader thread. It calls nothing of the application, the error reporter
/// included: what it reads, and how reading ended, goes to the deliver strand.
static auto readChild(const std::shared_ptr<StdioChannel> &channel, const std::shared_ptr<const StdioCallbacks> &callbacks) noexcept -> void
{
  std::string failure;
  try
  {
    for (;;)
    {
      std::string line;
      const StdioLineRead read = SubprocessAccess::readLine(channel->subprocess, line, callbacks->maxMessageBytes);
      if (read == StdioLineRead::kEnd)
      {
        break;
      }
      if (read == StdioLineRead::kTooLong)
      {
        // Which request the message answered is not known, so every request ends with this.
        failure = "The stdio subprocess sent a message of more than " + std::to_string(callbacks->maxMessageBytes) + " bytes (limits.maxMessageSizeBytes)";
        break;
      }
      if (line.empty())
      {
        continue;
      }
      boost::asio::post(channel->deliverStrand, [channel, callbacks, line = std::move(line)]() -> void { deliverLine(*channel, *callbacks, line); });
    }
  }
  catch (const std::exception &error)
  {
    failure = std::string("Reading from the stdio subprocess failed: ") + error.what();
  }
  catch (...)
  {
    failure = "Reading from the stdio subprocess failed";
  }

  try
  {
    boost::asio::post(channel->deliverStrand, [channel, callbacks, failure = std::move(failure)]() -> void { deliverEnd(*channel, *callbacks, failure); });
  }
  catch (...)
  {
    // Nothing is left that could carry the report.
  }
}

/// Writes what is left of @p write as far as the child takes it without waiting. True when
/// nothing is left to do for it: its completion was called.
static auto advanceWrite(StdioChannel &channel, PendingWrite &write) -> bool
{
  try
  {
    write.written += SubprocessAccess::writeSome(channel.subprocess, std::string_view(write.bytes).substr(write.written));
  }
  catch (const std::exception &error)
  {
    write.completion.fail(SendCompletion::Error::failed(error.what(), std::current_exception()));
    return true;
  }
  catch (...)
  {
    write.completion.fail(SendCompletion::Error::failed("Writing to the stdio subprocess failed", std::current_exception()));
    return true;
  }

  if (write.written < write.bytes.size())
  {
    return false;
  }
  write.completion.complete();
  return true;
}

/// For the writer, after a write: the next queued one. Without one, the writer's role ends.
static auto nextWrite(StdioChannel &channel) -> std::shared_ptr<PendingWrite>
{
  const std::scoped_lock lock(channel.writeMutex);
  if (channel.writeQueue.empty())
  {
    channel.writerActive = false;
    return nullptr;
  }
  std::shared_ptr<PendingWrite> next = std::move(channel.writeQueue.front());
  channel.writeQueue.pop_front();
  return next;
}

/// Ends @p write (may be null) and every queued write with @p reason, and the writer's role.
static auto failWrites(StdioChannel &channel, const std::shared_ptr<PendingWrite> &write, std::string_view reason) noexcept -> void
{
  std::deque<std::shared_ptr<PendingWrite>> queued;
  try
  {
    const std::scoped_lock lock(channel.writeMutex);
    queued.swap(channel.writeQueue);
    channel.writerActive = false;
  }
  catch (...)
  {
    // What is queued then fails when the channel goes.
  }

  if (write != nullptr)
  {
    queued.push_front(write);
  }
  for (const std::shared_ptr<PendingWrite> &pending : queued)
  {
    try
    {
      pending->completion.fail(sendFailure(reason));
    }
    catch (...)
    {
      // The others still get theirs.
    }
  }
}

/// On the write strand, as the writer: writes @p write and what is queued behind it, and waits
/// for the child where it has to.
static auto writeQueued(const std::shared_ptr<StdioChannel> &channel, std::shared_ptr<PendingWrite> write) -> void
{
  while (write != nullptr)
  {
    {
      const auto frame = channel->writes.tryEnter();
      if (!frame.has_value())
      {
        failWrites(*channel, write, kStopped);
        return;
      }
      while (!advanceWrite(*channel, *write))
      {
        if (!SubprocessAccess::waitWritable(channel->subprocess))
        {
          write->completion.fail(sendFailure(kStopped));
          break;
        }
      }
    }
    write = nextWrite(*channel);
  }
}

/// Hands the writer's role, with @p write as the next thing to write, to the write strand.
static auto continueOnWriteStrand(const std::shared_ptr<StdioChannel> &channel, const std::shared_ptr<PendingWrite> &write) noexcept -> void
{
  try
  {
    boost::asio::post(channel->writeStrand, [channel, write]() -> void { writeQueued(channel, write); });
  }
  catch (...)
  {
    failWrites(*channel, write, "The stdio subprocess transport could not queue the message.");
  }
}

/// Sends @p write. While no other write is under way the calling thread writes it itself, as
/// far as the child takes it at once, so that a send normally ends, well or not, before this
/// returns. What is left then, and what other threads queued meanwhile, the write strand does.
static auto startWrite(const std::shared_ptr<StdioChannel> &channel, std::shared_ptr<PendingWrite> write) -> void
{
  {
    const std::scoped_lock lock(channel->writeMutex);
    if (channel->writerActive)
    {
      channel->writeQueue.push_back(std::move(write));
      return;
    }
    channel->writerActive = true;
  }

  bool finished = true;
  if (const auto frame = channel->writes.tryEnter(); frame.has_value())
  {
    finished = advanceWrite(*channel, *write);
  }
  else
  {
    write->completion.fail(sendFailure(kStopped));
  }

  if (const std::shared_ptr<PendingWrite> rest = finished ? nextWrite(*channel) : std::move(write); rest != nullptr)
  {
    continueOnWriteStrand(channel, rest);
  }
}

/// Client transport over a child process that speaks MCP on its stdin and stdout. Its one
/// thread reads the child's output and hands every line to the runtime's I/O executor. A send
/// writes on the calling thread what the child takes at once; the runtime's blocking executor
/// waits for a child that takes its time.
class SubprocessStdioClientTransport final : public transport::Transport
{
public:
  SubprocessStdioClientTransport(transport::StdioClientOptions options, std::shared_ptr<runtime::Runtime> runtime, StdioCallbacks callbacks)
    : options_(std::move(options))
    , runtime_(runtime != nullptr ? std::move(runtime) : runtime::Runtime::shared())
    , callbacks_(std::make_shared<const StdioCallbacks>(std::move(callbacks)))
  {
    if (options_.executablePath.empty())
    {
      throw std::invalid_argument("StdioClientOptions.executablePath must not be empty");
    }
  }

  ~SubprocessStdioClientTransport() noexcept override { stop(); }

  SubprocessStdioClientTransport(const SubprocessStdioClientTransport &) = delete;
  auto operator=(const SubprocessStdioClientTransport &) -> SubprocessStdioClientTransport & = delete;
  SubprocessStdioClientTransport(SubprocessStdioClientTransport &&) = delete;
  auto operator=(SubprocessStdioClientTransport &&) -> SubprocessStdioClientTransport & = delete;

  auto attach(std::weak_ptr<lifecycle::Session> session) -> void override { static_cast<void>(session); }

  auto start() -> void override
  {
    Run ended;
    {
      const std::scoped_lock lock(mutex_);
      if (run_.channel != nullptr && run_.channel->running.load())
      {
        return;  // idempotent: already running
      }
      ended = std::move(run_);
      run_ = Run {};
    }
    // A child whose output ended is still there until it is shut down.
    stopRun(ended);

    Run started = startRun();
    {
      const std::scoped_lock lock(mutex_);
      if (run_.channel == nullptr)
      {
        run_ = std::move(started);
        return;
      }
    }
    // Another thread started the transport meanwhile.
    stopRun(started);
  }

  auto stop() noexcept -> void override
  {
    Run run;
    try
    {
      const std::scoped_lock lock(mutex_);
      run = std::move(run_);
      run_ = Run {};
    }
    catch (...)
    {
      return;
    }
    stopRun(run);
  }

  auto isRunning() const noexcept -> bool override
  {
    try
    {
      const std::scoped_lock lock(mutex_);
      return run_.channel != nullptr && run_.channel->running.load();
    }
    catch (...)
    {
      return false;
    }
  }

  /// Returns when the message is written, and throws what writing it failed with. When the
  /// child does not take the message at once, the calling thread waits for the runtime's
  /// blocking executor, which must then not be the executor it runs on.
  auto send(jsonrpc::Message message) -> void override
  {
    const auto caller = std::make_shared<transport::http::detail::WaitingCaller<SendCompletion::Result>>();
    asyncSend(std::move(message), SendCompletion(boost::asio::any_io_executor {}, [caller](SendCompletion::Result result) -> void { caller->finish(std::move(result)); }));

    const SendCompletion::Result result = caller->wait();
    if (const auto *error = std::get_if<SendCompletion::Error>(&result); error != nullptr)
    {
      if (error->exception != nullptr)
      {
        std::rethrow_exception(error->exception);
      }
      throw std::runtime_error(error->message);
    }
  }

  auto asyncSend(jsonrpc::Message message, SendCompletion completion) -> void override
  {
    std::shared_ptr<StdioChannel> channel;
    {
      const std::scoped_lock lock(mutex_);
      channel = run_.channel;
    }
    if (channel == nullptr || !channel->running.load())
    {
      throw std::runtime_error(std::string(kNotRunning));
    }

    jsonrpc::EncodeOptions encodeOptions;
    encodeOptions.disallowEmbeddedNewlines = true;
    auto write = std::make_shared<PendingWrite>();
    write->bytes = jsonrpc::serializeMessage(message, encodeOptions);
    write->bytes.push_back('\n');
    write->completion = std::move(completion);
    startWrite(channel, std::move(write));
  }

private:
  /// One start() to stop() of the transport: one child.
  struct Run
  {
    std::shared_ptr<StdioChannel> channel;
    std::unique_ptr<runtime::detail::ReaderThread> reader;
  };

  auto startRun() const -> Run
  {
    transport::StdioSubprocessSpawnOptions spawnOptions;
    spawnOptions.argv.push_back(options_.executablePath);
    spawnOptions.argv.insert(spawnOptions.argv.end(), options_.arguments.begin(), options_.arguments.end());
    spawnOptions.envOverrides = options_.environment;
    spawnOptions.stderrMode = transport::StdioClientStderrMode::kCapture;
    spawnOptions.errorReporter = reporterForThreads(runtime_, callbacks_->errorReporter);

    transport::StdioSubprocess subprocess = transport::StdioTransport::spawnSubprocess(spawnOptions);
    if (!subprocess.valid())
    {
      throw std::runtime_error("Failed to spawn stdio subprocess transport");
    }

    Run run;
    run.channel = std::make_shared<StdioChannel>(std::move(subprocess), *runtime_);
    try
    {
      run.reader = std::make_unique<runtime::detail::ReaderThread>([channel = run.channel, callbacks = callbacks_]() -> void { readChild(channel, callbacks); },
                                                                   [channel = run.channel]() -> void { SubprocessAccess::interrupt(channel->subprocess); },
                                                                   reporterForThreads(runtime_, callbacks_->errorReporter));
    }
    catch (...)
    {
      stopRun(run);
      throw;
    }
    return run;
  }

  /// Ends @p run: afterwards nothing of it reaches the client, no write is in progress, the
  /// child has ended and the reader thread is gone. Work of the run that this thread is inside
  /// of (a delivery or a write that led here) is not waited for.
  static auto stopRun(Run &run) noexcept -> void
  {
    if (run.channel == nullptr)
    {
      return;
    }
    StdioChannel &channel = *run.channel;
    channel.running.store(false);

    // A write and the read in progress end now; where the platform cannot do that (Windows),
    // they end with the child below.
    SubprocessAccess::interrupt(channel.subprocess);
    channel.writes.close();
    channel.writes.join();
    failWrites(channel, nullptr, kStopped);
    static_cast<void>(channel.subprocess.shutdown());
    if (run.reader != nullptr)
    {
      run.reader->stop();
    }
    channel.deliveries.close();
    channel.deliveries.join();
  }

  transport::StdioClientOptions options_;
  std::shared_ptr<runtime::Runtime> runtime_;
  std::shared_ptr<const StdioCallbacks> callbacks_;
  /// Guards run_. Held for no call out of this class.
  mutable std::mutex mutex_;
  Run run_;
};

auto Client::Core::connectStdio(const transport::StdioClientOptions &options) -> void
{
  {
    const std::scoped_lock lock(mutex_);
    // The stdio subprocess carries no authorization identity; clear any
    // inherited one so private cache entries cannot cross transports.
    dynamicAuthContext_.reset();
  }

  // The transport's work refers to the core weakly, and calls it on the runtime's I/O executor:
  // handleMessage() runs no code of the application there and waits for nothing.
  StdioCallbacks callbacks;
  callbacks.errorReporter = errorReporter_;
  callbacks.maxMessageBytes = options.limits.maxMessageSizeBytes;
  callbacks.inboundMessageHandler = [weakSelf = weak_from_this()](const jsonrpc::Message &inboundMessage) -> void
  {
    const std::shared_ptr<Core> self = weakSelf.lock();
    if (!self)
    {
      return;
    }
    try
    {
      self->handleMessage(jsonrpc::RequestContext(), inboundMessage);
    }
    catch (const std::exception &error)
    {
      reportError(self->errorReporter_, "Client::handleMessage", error.what());
    }
  };
  callbacks.onDisconnected = [weakSelf = weak_from_this()](std::string_view reason) -> void
  {
    if (const std::shared_ptr<Core> self = weakSelf.lock())
    {
      self->handleTransportDisconnected(reason);
    }
  };

  attachTransport(std::make_shared<SubprocessStdioClientTransport>(options, runtime_, std::move(callbacks)));
}
}  // namespace mcp::client
