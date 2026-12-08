// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "client/client_core.hpp"
#include "client/client_internal.hpp"
#include "mcp/detail/inbound_loop.hpp"
#include "mcp/jsonrpc/encode_options.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/message_functions.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/lifecycle/session.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/transport/stdio_client_options.hpp"
#include "mcp/transport/stdio_client_stderr_mode.hpp"
#include "mcp/transport/stdio_subprocess.hpp"
#include "mcp/transport/stdio_subprocess_spawn_options.hpp"
#include "mcp/transport/stdio_transport.hpp"
#include "mcp/transport/transport.hpp"

namespace mcp::client
{
class SubprocessStdioClientTransport final : public transport::Transport
{
public:
  SubprocessStdioClientTransport(transport::StdioClientOptions options,
                                 std::function<void(const jsonrpc::Message &)> inboundMessageHandler,
                                 ErrorReporter errorReporter = {},
                                 std::function<void()> onDisconnected = {})
    : options_(std::move(options))
    , inboundMessageHandler_(std::move(inboundMessageHandler))
    , errorReporter_(std::move(errorReporter))
    , onDisconnected_(std::move(onDisconnected))
  {
    if (options_.executablePath.empty())
    {
      throw std::invalid_argument("StdioClientOptions.executablePath must not be empty");
    }
  }

  ~SubprocessStdioClientTransport() noexcept override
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

  SubprocessStdioClientTransport(const SubprocessStdioClientTransport &) = delete;
  auto operator=(const SubprocessStdioClientTransport &) -> SubprocessStdioClientTransport & = delete;
  SubprocessStdioClientTransport(SubprocessStdioClientTransport &&) = delete;
  auto operator=(SubprocessStdioClientTransport &&) -> SubprocessStdioClientTransport & = delete;

  auto attach(std::weak_ptr<lifecycle::Session> session) -> void override
  {
    const std::scoped_lock lock(mutex_);
    attachedSession_ = std::move(session);
  }

  auto start() -> void override
  {
    const std::scoped_lock lock(mutex_);
    if (running_.exchange(true))
    {
      // Already running - idempotent start()
      return;
    }
    disconnectedNotified_.store(false);

    transport::StdioSubprocessSpawnOptions spawnOptions;
    spawnOptions.argv.push_back(options_.executablePath);
    spawnOptions.argv.insert(spawnOptions.argv.end(), options_.arguments.begin(), options_.arguments.end());
    spawnOptions.envOverrides = options_.environment;
    spawnOptions.stderrMode = transport::StdioClientStderrMode::kCapture;
    spawnOptions.errorReporter = errorReporter_;

    subprocess_ = transport::StdioTransport::spawnSubprocess(spawnOptions);
    if (!subprocess_.valid())
    {
      running_.store(false);
      throw std::runtime_error("Failed to spawn stdio subprocess transport");
    }

    readerLoop_ = std::make_unique<::mcp::detail::InboundLoop>(
      [this]() noexcept -> void
      {
        try
        {
          readerLoop();
        }
        catch (...)
        {
          reportCurrentException(errorReporter_, "SubprocessStdioClientTransport::readerLoop");
        }
      });
    readerLoop_->start();
  }

  auto stop() noexcept -> void override
  {
    running_.store(false);

    // Never self-join or lock stopMutex_ from inside our own reader thread:
    // close stdin so the subprocess unwinds; the non-reader stop() / destructor
    // performs shutdown() and readerLoop_->join().
    if (isCurrentReaderThread(this))
    {
      try
      {
        const std::scoped_lock writeLock(writeMutex_);
        if (subprocess_.valid())
        {
          subprocess_.closeStdin();
        }
      }
      catch (...)
      {
        suppressException();
      }
      return;
    }

    // Serialize teardown so concurrent stop() calls and unexpected-disconnect
    // races ALWAYS wait until subprocess_.shutdown() and readerLoop_->join()
    // have completely finished before returning.
    const std::scoped_lock stopLock(stopMutex_);

    std::unique_ptr<::mcp::detail::InboundLoop> readerLoop;
    {
      const std::scoped_lock lock(mutex_);
      readerLoop = std::move(readerLoop_);
    }

    try
    {
      if (readerLoop)
      {
        readerLoop->stop();
      }
    }
    catch (...)
    {
      suppressException();
    }

    try
    {
      const std::scoped_lock writeLock(writeMutex_);
      if (subprocess_.valid())
      {
        subprocess_.closeStdin();
      }
    }
    catch (...)
    {
      suppressException();
    }

    try
    {
      if (subprocess_.valid())
      {
        static_cast<void>(subprocess_.shutdown());
      }
    }
    catch (...)
    {
      suppressException();
    }

    try
    {
      if (readerLoop)
      {
        readerLoop->join();
      }
    }
    catch (...)
    {
      suppressException();
    }
  }

  auto isRunning() const noexcept -> bool override { return running_.load(); }

  auto send(jsonrpc::Message message) -> void override
  {
    const std::scoped_lock writeLock(writeMutex_);
    if (!running_.load() || !subprocess_.valid())
    {
      throw std::runtime_error("Stdio subprocess transport must be running before send().");
    }

    jsonrpc::EncodeOptions encodeOptions;
    encodeOptions.disallowEmbeddedNewlines = true;
    subprocess_.writeLine(jsonrpc::serializeMessage(message, encodeOptions));
  }

private:
  struct ReaderThreadFrame
  {
    const SubprocessStdioClientTransport *transport = nullptr;
    ReaderThreadFrame *previous = nullptr;
  };

  static auto currentReaderFrame() noexcept -> ReaderThreadFrame *&
  {
    thread_local ReaderThreadFrame *head = nullptr;
    return head;
  }

  static auto isCurrentReaderThread(const SubprocessStdioClientTransport *transport) noexcept -> bool
  {
    for (const ReaderThreadFrame *frame = currentReaderFrame(); frame != nullptr; frame = frame->previous)
    {
      if (frame->transport == transport)
      {
        return true;
      }
    }
    return false;
  }

  class ReaderThreadGuard
  {
  public:
    explicit ReaderThreadGuard(const SubprocessStdioClientTransport *transport) noexcept
      : frame_ {transport, currentReaderFrame()}
    {
      currentReaderFrame() = &frame_;
    }

    ~ReaderThreadGuard() noexcept { currentReaderFrame() = frame_.previous; }

    ReaderThreadGuard(const ReaderThreadGuard &) = delete;
    auto operator=(const ReaderThreadGuard &) -> ReaderThreadGuard & = delete;
    ReaderThreadGuard(ReaderThreadGuard &&) = delete;
    auto operator=(ReaderThreadGuard &&) -> ReaderThreadGuard & = delete;

  private:
    ReaderThreadFrame frame_;
  };

  auto notifyUnexpectedDisconnect() noexcept -> void
  {
    const bool wasRunning = running_.exchange(false);
    if (!wasRunning || disconnectedNotified_.exchange(true) || !onDisconnected_)
    {
      return;
    }

    try
    {
      onDisconnected_();
    }
    catch (...)
    {
      reportCurrentException(errorReporter_, "SubprocessStdioClientTransport::onDisconnected");
    }
  }

  auto readerLoop() -> void
  {
    const ReaderThreadGuard readerThreadGuard(this);
    while (true)
    {
      std::string line;
      if (!running_.load() || !subprocess_.valid())
      {
        break;
      }

      bool hasLine = false;
      try
      {
        hasLine = subprocess_.readLine(line);
      }
      catch (const std::exception &error)
      {
        reportError(errorReporter_, "SubprocessStdioClientTransport::readLine", error.what());
        notifyUnexpectedDisconnect();
        break;
      }

      if (!hasLine)
      {
        notifyUnexpectedDisconnect();
        break;
      }

      if (line.empty())
      {
        continue;
      }

      if (line.size() > options_.limits.maxMessageSizeBytes)
      {
        continue;
      }

      try
      {
        const jsonrpc::Message inboundMessage = jsonrpc::parseMessage(line);
        if (inboundMessageHandler_)
        {
          inboundMessageHandler_(inboundMessage);
        }
      }
      catch (const std::exception &error)
      {
        reportError(errorReporter_, "SubprocessStdioClientTransport::parseMessage", error.what());
      }
    }
  }

  mutable std::mutex mutex_;
  mutable std::mutex stopMutex_;
  mutable std::mutex writeMutex_;
  std::atomic<bool> running_ {false};
  std::atomic<bool> disconnectedNotified_ {false};
  transport::StdioClientOptions options_;
  std::weak_ptr<lifecycle::Session> attachedSession_;
  transport::StdioSubprocess subprocess_;
  std::unique_ptr<::mcp::detail::InboundLoop> readerLoop_;
  std::function<void(const jsonrpc::Message &)> inboundMessageHandler_;
  ErrorReporter errorReporter_;
  std::function<void()> onDisconnected_;
};

auto Client::Core::connectStdio(const transport::StdioClientOptions &options) -> void
{
  {
    const std::scoped_lock lock(mutex_);
    // The stdio subprocess carries no authorization identity; clear any
    // inherited one so private cache entries cannot cross transports.
    dynamicAuthContext_.reset();
  }

  // The reader thread refers to the core weakly: it runs no code of the application, and it
  // never holds the last reference when it ends.
  auto transport = std::make_shared<SubprocessStdioClientTransport>(
    options,
    [weakSelf = weak_from_this()](const jsonrpc::Message &inboundMessage) -> void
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
    },
    errorReporter_,
    [weakSelf = weak_from_this()]() -> void
    {
      if (const std::shared_ptr<Core> self = weakSelf.lock())
      {
        self->handleTransportDisconnected("Stdio subprocess transport closed");
      }
    });

  attachTransport(std::move(transport));
}
}  // namespace mcp::client

// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
