#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "mcp/detail/inbound_loop.hpp"

#include "mcp/detail/thread_boundary.hpp"
#include "mcp/sdk/error_reporter.hpp"

namespace mcp::detail
{

class InboundLoop::Impl
{
public:
  explicit Impl(LoopBody body, ErrorReporter errorReporter)
    : body_(std::move(body))
    , errorReporter_(std::move(errorReporter))
    , running_(false)
  {
  }

  void start()
  {
    // A start() while a run is going on is a no-op; it needs no lock.
    if (running_.load())
    {
      return;
    }

    const std::scoped_lock lock(lifecycleMutex_);
    if (running_.load())
    {
      return;
    }

    // The previous run ended (or was stopped) but nobody joined it yet:
    // join it before its thread object is replaced.
    if (thread_.joinable())
    {
      thread_.join();
    }

    running_.store(true);
    try
    {
      // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
      thread_ = std::thread(threadBoundary([this]() -> void { runLoop(); }, errorReporter_, "InboundLoop"));
    }
    catch (...)
    {
      running_.store(false);
      throw;
    }
  }

  void stop() { running_.store(false); }

  void join()
  {
    // Concurrent joins are serialised: the first joins the thread, the
    // others wait here until it has and then find nothing left to join.
    const std::scoped_lock lock(lifecycleMutex_);
    if (thread_.joinable())
    {
      thread_.join();
    }
  }

  [[nodiscard]] auto isRunning() const noexcept -> bool { return running_.load(); }

private:
  void runLoop()
  {
    // NOLINTNEXTLINE(bugprone-exception-escape) - Exception containment is intentional
    try
    {
      if (body_)
      {
        body_();
      }
    }
    catch (...)
    {
      // Exception containment: Prevent exceptions from escaping the thread boundary.
      // Report the exception through the error reporter if configured.
      reportCurrentException(errorReporter_, "InboundLoop");
    }

    running_.store(false);
  }

  LoopBody body_;
  ErrorReporter errorReporter_;
  std::atomic<bool> running_;
  /// Serialises start() and join(), the only code that touches thread_.
  /// The loop thread never takes it: the header forbids join(), the
  /// destructor and a start() after stop() inside the loop body.
  std::mutex lifecycleMutex_;
  std::thread thread_;
};

InboundLoop::InboundLoop(LoopBody body, ErrorReporter errorReporter)
  : impl_(std::make_unique<Impl>(std::move(body), std::move(errorReporter)))
{
}

InboundLoop::~InboundLoop()
{
  stop();
  join();
}

void InboundLoop::start()
{
  impl_->start();
}

void InboundLoop::stop()
{
  impl_->stop();
}

void InboundLoop::join()
{
  impl_->join();
}

auto InboundLoop::isRunning() const noexcept -> bool
{
  return impl_->isRunning();
}

}  // namespace mcp::detail
