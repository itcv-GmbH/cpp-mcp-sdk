// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

#include "mcp/client/client.hpp"

#include <boost/asio/post.hpp>

#include "client/client_internal.hpp"
#include "mcp/jsonrpc/router.hpp"
#include "mcp/lifecycle/session.hpp"
#include "mcp/lifecycle/session/session_options.hpp"
#include "mcp/sdk/error_reporter.hpp"

namespace mcp::client
{
auto currentOwnedClientFrame() noexcept -> OwnedClientFrame *&
{
  thread_local OwnedClientFrame *head = nullptr;
  return head;
}

auto hasThreadRoleFor(const Client *client, ClientThreadRole role) noexcept -> bool
{
  for (const OwnedClientFrame *frame = currentOwnedClientFrame(); frame != nullptr; frame = frame->previous)
  {
    if (frame->client == client && frame->role == role)
    {
      return true;
    }
  }
  return false;
}

auto isCurrentThreadOwnedBy(const Client *client) noexcept -> bool
{
  for (const OwnedClientFrame *frame = currentOwnedClientFrame(); frame != nullptr; frame = frame->previous)
  {
    if (frame->client == client)
    {
      return true;
    }
  }
  return false;
}

// Deterministic deferred-destruction facility for the rare case where user code
// drops the last shared_ptr<Client> from inside a client-owned thread (which
// cannot join itself). Unlike a static boost::asio::thread_pool, the worker
// exits as soon as the queue drains (no idle background thread) and never
// abandons queued clients at teardown. Callers may also invoke
// Client::waitForDeferredDeletions() to join all deferred destructions before
// main() exits.
class DeferredClientReaper : public std::enable_shared_from_this<DeferredClientReaper>
{
public:
  static auto createStandalone() -> std::shared_ptr<DeferredClientReaper>
  {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) - Private constructor
    return std::shared_ptr<DeferredClientReaper>(new DeferredClientReaper());
  }

  static auto sharedInstance() -> std::shared_ptr<DeferredClientReaper>
  {
    if (exitGuardDestroyed().load(std::memory_order_acquire))
    {
      // Static exit guard already ran; hand back a standalone reaper owned by
      // the caller/deleter instead of touching a destroyed static object.
      return createStandalone();
    }

    struct ReaperHolder
    {
      std::shared_ptr<DeferredClientReaper> reaper = DeferredClientReaper::createStandalone();

      ReaperHolder() = default;
      ReaperHolder(const ReaperHolder &) = delete;
      auto operator=(const ReaperHolder &) -> ReaperHolder & = delete;
      ReaperHolder(ReaperHolder &&) = delete;
      auto operator=(ReaperHolder &&) -> ReaperHolder & = delete;

      ~ReaperHolder() noexcept
      {
        if (reaper)
        {
          try
          {
            reaper->drain();
          }
          catch (...)
          {
            suppressException();
          }
        }
        exitGuardDestroyed().store(true, std::memory_order_release);
        reaper.reset();
      }
    };

    static const ReaperHolder holder;
    return holder.reaper;
  }

  static auto drainGlobalIfAlive() -> void
  {
    if (exitGuardDestroyed().load(std::memory_order_acquire))
    {
      return;
    }
    sharedInstance()->drain();
  }

  auto enqueue(const Client *client) noexcept -> void
  {
    std::thread previousWorker;
    {
      const std::scoped_lock lock(mutex_);
      queue_.push_back(client);
      ++pendingCount_;
      if (!workerActive_)
      {
        previousWorker = std::move(worker_);
        workerActive_ = true;
        try
        {
          // Keep the reaper alive for the lifetime of the worker thread so a
          // static-teardown drop after ReaperHolder has run never destroys the
          // reaper on the client-owned thread that called enqueue().
          std::shared_ptr<DeferredClientReaper> self = shared_from_this();
          worker_ = std::thread([self = std::move(self)]() noexcept -> void { self->run(); });
        }
        catch (...)
        {
          workerActive_ = false;
          suppressException();
        }
      }
    }

    if (previousWorker.joinable())
    {
      try
      {
        previousWorker.join();
      }
      catch (...)
      {
        suppressException();
      }
    }
  }

  auto drain() -> void
  {
    if (isCurrentReaperWorker())
    {
      return;
    }

    const std::scoped_lock drainLock(drainMutex_);
    for (;;)
    {
      std::thread finishedWorker;
      const Client *fallbackClient = nullptr;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        idleCv_.wait(lock, [this]() -> bool { return !workerActive_; });
        finishedWorker = std::move(worker_);
        if (!queue_.empty())
        {
          // Thread spawn previously failed under resource exhaustion: drain
          // the remaining entry on the calling (non-worker) thread.
          fallbackClient = queue_.front();
          queue_.pop_front();
          --pendingCount_;
        }
      }

      if (finishedWorker.joinable())
      {
        finishedWorker.join();
      }

      if (fallbackClient != nullptr)
      {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) - Fallback cleanup when worker spawn failed
        delete fallbackClient;
        continue;
      }

      return;
    }
  }

  ~DeferredClientReaper() noexcept
  {
    if (worker_.joinable() && worker_.get_id() == std::this_thread::get_id())
    {
      // Reachable only when the static exit guard already finished and the
      // final queued Client finished tearing down on this reaper thread; the
      // thread is returning immediately to OS exit and cannot join itself.
      worker_.detach();
      return;
    }

    try
    {
      drain();
    }
    catch (...)
    {
      suppressException();
    }
  }

  DeferredClientReaper(const DeferredClientReaper &) = delete;
  auto operator=(const DeferredClientReaper &) -> DeferredClientReaper & = delete;
  DeferredClientReaper(DeferredClientReaper &&) = delete;
  auto operator=(DeferredClientReaper &&) -> DeferredClientReaper & = delete;

private:
  DeferredClientReaper() = default;

  static auto exitGuardDestroyed() noexcept -> std::atomic<bool> &
  {
    static std::atomic<bool> destroyed {false};
    return destroyed;
  }

  static auto isCurrentReaperWorker() noexcept -> bool &
  {
    thread_local bool inReaperWorker = false;
    return inReaperWorker;
  }

  class ReaperWorkerScope
  {
  public:
    ReaperWorkerScope() noexcept
      : previous_(isCurrentReaperWorker())
    {
      isCurrentReaperWorker() = true;
    }

    ~ReaperWorkerScope() noexcept { isCurrentReaperWorker() = previous_; }

    ReaperWorkerScope(const ReaperWorkerScope &) = delete;
    auto operator=(const ReaperWorkerScope &) -> ReaperWorkerScope & = delete;
    ReaperWorkerScope(ReaperWorkerScope &&) = delete;
    auto operator=(ReaperWorkerScope &&) -> ReaperWorkerScope & = delete;

  private:
    bool previous_ = false;
  };

  auto run() noexcept -> void
  {
    const ReaperWorkerScope workerScope;
    for (;;)
    {
      const Client *client = nullptr;
      {
        const std::scoped_lock lock(mutex_);
        if (queue_.empty())
        {
          workerActive_ = false;
          idleCv_.notify_all();
          return;
        }
        client = queue_.front();
        queue_.pop_front();
      }

      try
      {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) - Intentional deferred destruction off worker thread
        delete client;
      }
      catch (...)
      {
        suppressException();
      }

      {
        const std::scoped_lock lock(mutex_);
        --pendingCount_;
      }
    }
  }

  std::mutex drainMutex_;
  std::mutex mutex_;
  std::condition_variable idleCv_;
  std::deque<const Client *> queue_;
  std::size_t pendingCount_ = 0;
  bool workerActive_ = false;
  std::thread worker_;
};

auto Client::waitForDeferredDeletions() -> void
{
  if (currentOwnedClientFrame() != nullptr || jsonrpc::Router::isCurrentThreadAnyTimeoutWorker())
  {
    throw std::logic_error("Client::waitForDeferredDeletions() cannot be called from a client- or router-owned thread");
  }
  DeferredClientReaper::drainGlobalIfAlive();
}

auto Client::create(lifecycle::session::SessionOptions options) -> std::shared_ptr<Client>
{
  // Capture shared ownership of the process-wide reaper inside each Client's
  // custom deleter so the reaper always outlives every Client regardless of
  // static destruction order, while ReaperHolder deterministically drains at
  // program exit.
  std::shared_ptr<DeferredClientReaper> reaper = DeferredClientReaper::sharedInstance();

  // Extract error reporter before moving options
  sdk::ErrorReporter errorReporter = std::move(options.errorReporter);

  // NOLINTNEXTLINE(modernize-return-braced-init-list)
  return std::shared_ptr<Client>(new Client(std::make_shared<lifecycle::Session>(std::move(options)), std::move(errorReporter)),
                                 [reaper = std::move(reaper)](Client *client) noexcept -> void
                                 {
                                   if (!client)
                                   {
                                     return;
                                   }

                                   // Check thread ownership via thread_local without locking
                                   // client->mutex_ (zero deadlock risk even if called while
                                   // tearing down callbacks, and covers every client-owned
                                   // thread including the stdio reader and router timer).
                                   if (isCurrentThreadOwnedBy(client) || client->router_.isCurrentThreadTimeoutWorker())
                                   {
                                     reaper->enqueue(client);
                                     return;
                                   }

                                   // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) - Intentional deletion in cleanup lambda
                                   delete client;
                                 });
}

Client::~Client() noexcept
{
  try
  {
    stop();
  }
  catch (...)
  {
    suppressException();
  }
}

auto Client::postManagedTask(std::function<void()> task) -> bool
{
  const std::scoped_lock lock(mutex_);
  if (!asyncWorkEnabled_.load() || !asyncWorkPool_)
  {
    return false;
  }

  ErrorReporter reporter = errorReporter_;
  try
  {
    boost::asio::post(*asyncWorkPool_,
                      [this, task = std::move(task), reporter = std::move(reporter)]() mutable noexcept -> void
                      {
                        const ClientOwnedThreadGuard threadGuard(*this, ClientThreadRole::kAsyncWorker);
                        try
                        {
                          if (task)
                          {
                            task();
                          }
                        }
                        catch (const std::exception &error)
                        {
                          reportError(reporter, "Client::asyncWorkPool", error.what());
                        }
                        catch (...)
                        {
                          reportError(reporter, "Client::asyncWorkPool", "Unknown exception");
                        }
                        // Destroy user task captures while ClientOwnedThreadGuard is active.
                        try
                        {
                          task = nullptr;
                        }
                        catch (...)
                        {
                          suppressException();
                        }
                      });
  }
  catch (const std::exception &error)
  {
    reportError(reporter, "Client::asyncWorkPool::post", error.what());
    return false;
  }
  catch (...)
  {
    reportError(reporter, "Client::asyncWorkPool::post", "Unknown exception");
    return false;
  }

  return true;
}

auto Client::postCallbackTask(std::function<void()> task) -> bool
{
  const std::scoped_lock lock(mutex_);
  if (!callbackDispatchEnabled_.load() || !callbackDispatchPool_)
  {
    return false;
  }

  ErrorReporter reporter = errorReporter_;
  try
  {
    boost::asio::post(*callbackDispatchPool_,
                      [this, task = std::move(task), reporter = std::move(reporter)]() mutable noexcept -> void
                      {
                        const ClientOwnedThreadGuard threadGuard(*this, ClientThreadRole::kCallbackWorker);
                        try
                        {
                          if (task)
                          {
                            task();
                          }
                        }
                        catch (const std::exception &error)
                        {
                          reportError(reporter, "Client::callbackDispatchPool", error.what());
                        }
                        catch (...)
                        {
                          reportError(reporter, "Client::callbackDispatchPool", "Unknown exception");
                        }
                        // Destroy user callback captures while ClientOwnedThreadGuard is active.
                        try
                        {
                          task = nullptr;
                        }
                        catch (...)
                        {
                          suppressException();
                        }
                      });
  }
  catch (const std::exception &error)
  {
    reportError(reporter, "Client::callbackDispatchPool::post", error.what());
    return false;
  }
  catch (...)
  {
    reportError(reporter, "Client::callbackDispatchPool::post", "Unknown exception");
    return false;
  }

  return true;
}
}  // namespace mcp::client

// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
