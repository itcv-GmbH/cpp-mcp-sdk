#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "mcp/transport/http/sse_stream_channel.hpp"

namespace mcp::transport::http
{

SseStreamChannel::SseStreamChannel(std::size_t maxBufferedBytes, std::size_t maxBufferedWrites)
  : maxBufferedBytes_(maxBufferedBytes)
  , maxBufferedWrites_(maxBufferedWrites)
{
}

auto SseStreamChannel::write(std::string_view bytes) -> bool
{
  PendingCallback pending;
  PendingCallback dropped;
  bool accepted = true;
  {
    const std::scoped_lock lock(mutex_);
    if (finished_ || closed_)
    {
      return false;
    }

    if (bytes.empty())
    {
      return true;
    }

    if (bufferedWrites_ >= maxBufferedWrites_ || bytes.size() > maxBufferedBytes_ - buffer_.size())
    {
      // The reader does not keep up: end the stream instead of growing.
      pending = closeLocked(dropped);
      accepted = false;
    }
    else
    {
      buffer_.append(bytes);
      ++bufferedWrites_;
      pending = scheduleCallbackLocked();
    }
  }

  dropped = {};
  runCallbackLoop(std::move(pending));
  return accepted;
}

auto SseStreamChannel::finish() -> void
{
  PendingCallback pending;
  {
    const std::scoped_lock lock(mutex_);
    if (finished_ || closed_)
    {
      return;
    }

    finished_ = true;
    pending = scheduleCallbackLocked();
  }

  runCallbackLoop(std::move(pending));
}

auto SseStreamChannel::read(std::chrono::milliseconds maxWait) -> std::optional<std::string>
{
  std::unique_lock lock(mutex_);
  available_.wait_for(lock, maxWait, [this]() -> bool { return closed_ || finished_ || !buffer_.empty(); });
  if (closed_)
  {
    return std::nullopt;
  }

  if (!buffer_.empty())
  {
    bufferedWrites_ = 0;
    return std::exchange(buffer_, std::string());
  }

  if (finished_)
  {
    return std::nullopt;
  }

  return std::string();
}

auto SseStreamChannel::setAvailabilityCallback(std::function<void()> callback) -> void
{
  // Replaced or superseded callbacks are destroyed outside mutex_ so their
  // captures never run destructors while the channel lock is held.
  PendingCallback previous;
  PendingCallback unused;
  PendingCallback pending;
  {
    std::unique_lock lock(mutex_);
    const std::thread::id selfId = std::this_thread::get_id();
    const std::uint64_t newGeneration = ++callbackGeneration_;
    previous = std::exchange(callback_, {});
    notifyPending_ = false;

    if (activeRunner_.has_value() && *activeRunner_ == selfId)
    {
      // Re-entrant replacement on the active runner: hand off to the enclosing
      // loop without recursing or deadlocking on ourselves.
      if (callback)
      {
        callback_ = std::move(callback);
        notifyPending_ = closed_ || finished_ || !buffer_.empty();
      }
    }
    else
    {
      callbackDone_.wait(lock, [this, newGeneration]() -> bool { return !activeRunner_.has_value() || activeGeneration_ >= newGeneration; });
      if (callbackGeneration_ == newGeneration && callback)
      {
        if (closed_ || finished_)
        {
          // Ended channels never retain a callback; invoke once immediately.
          pending = std::move(callback);
          activeRunner_ = selfId;
          activeGeneration_ = newGeneration;
          notifyPending_ = false;
        }
        else
        {
          callback_ = std::move(callback);
          if (!buffer_.empty())
          {
            pending = callback_;
            activeRunner_ = selfId;
            activeGeneration_ = newGeneration;
            notifyPending_ = false;
          }
        }
      }
      else
      {
        unused = std::move(callback);
      }
    }
  }

  previous = {};
  unused = {};
  runCallbackLoop(std::move(pending));
}

auto SseStreamChannel::close() -> void
{
  PendingCallback pending;
  PendingCallback dropped;
  {
    const std::scoped_lock lock(mutex_);
    pending = closeLocked(dropped);
  }

  dropped = {};
  runCallbackLoop(std::move(pending));
}

auto SseStreamChannel::closeLocked(PendingCallback &dropped) -> PendingCallback
{
  if (closed_)
  {
    return {};
  }

  closed_ = true;
  buffer_.clear();
  buffer_.shrink_to_fit();
  bufferedWrites_ = 0;
  available_.notify_all();

  if (!callback_)
  {
    return {};
  }

  const std::thread::id selfId = std::this_thread::get_id();
  if (activeRunner_.has_value())
  {
    if (*activeRunner_ == selfId)
    {
      // Re-entrant close() from the active callback: drop the stored callback
      // (destroyed outside mutex_) and suppress extra runs.
      notifyPending_ = false;
      dropped = std::exchange(callback_, {});
      return {};
    }

    // Another thread is currently running the callback: coalesce one final run
    // so it observes closure, after which runCallbackLoop drops callback_.
    notifyPending_ = true;
    return {};
  }

  activeRunner_ = selfId;
  activeGeneration_ = callbackGeneration_;
  notifyPending_ = false;
  return std::exchange(callback_, {});
}

auto SseStreamChannel::isClosed() const -> bool
{
  const std::scoped_lock lock(mutex_);
  return closed_ || finished_;
}

auto SseStreamChannel::bufferedBytes() const -> std::size_t
{
  const std::scoped_lock lock(mutex_);
  return buffer_.size();
}

auto SseStreamChannel::scheduleCallbackLocked() -> PendingCallback
{
  available_.notify_all();
  if (!callback_)
  {
    return {};
  }

  if (activeRunner_.has_value())
  {
    notifyPending_ = true;
    return {};
  }

  activeRunner_ = std::this_thread::get_id();
  activeGeneration_ = callbackGeneration_;
  notifyPending_ = false;
  if (closed_ || finished_)
  {
    return std::exchange(callback_, {});
  }

  return callback_;
}

auto SseStreamChannel::runCallbackLoop(PendingCallback current) -> void
{
  if (!current)
  {
    return;
  }

  struct RunnerGuard
  {
    explicit RunnerGuard(SseStreamChannel *channel) noexcept
      : self(channel)
    {
    }
    RunnerGuard(const RunnerGuard &) = delete;
    RunnerGuard(RunnerGuard &&) = delete;
    auto operator=(const RunnerGuard &) -> RunnerGuard & = delete;
    auto operator=(RunnerGuard &&) -> RunnerGuard & = delete;
    ~RunnerGuard() noexcept
    {
      if (!armed)
      {
        return;
      }

      try
      {
        PendingCallback dropped;
        {
          const std::scoped_lock lock(self->mutex_);
          if (self->closed_ || self->finished_)
          {
            dropped = std::exchange(self->callback_, {});
          }
          self->notifyPending_ = false;
          self->activeRunner_.reset();
          self->callbackDone_.notify_all();
        }
        dropped = {};
      }
      catch (...)
      {
        // Destructors must not throw.
      }
    }

    SseStreamChannel *self;
    bool armed = true;
  };
  RunnerGuard runnerGuard {this};

  struct ResetGuard
  {
    explicit ResetGuard(PendingCallback *target) noexcept
      : fn(target)
    {
    }
    ResetGuard(const ResetGuard &) = delete;
    ResetGuard(ResetGuard &&) = delete;
    auto operator=(const ResetGuard &) -> ResetGuard & = delete;
    auto operator=(ResetGuard &&) -> ResetGuard & = delete;
    ~ResetGuard() noexcept
    {
      try
      {
        *fn = {};
      }
      catch (...)
      {
        // Destructors must not throw.
      }
    }

    PendingCallback *fn;
  };
  const ResetGuard resetGuard {&current};

  while (true)
  {
    current();
    // Destroy the invoked copy outside mutex_ before releasing activeRunner_ so
    // cross-thread setAvailabilityCallback() sees captures already released.
    current = {};

    const std::scoped_lock lock(mutex_);
    if (!notifyPending_ || !callback_)
    {
      notifyPending_ = false;
      activeRunner_.reset();
      callbackDone_.notify_all();
      runnerGuard.armed = false;
      return;
    }

    notifyPending_ = false;
    activeGeneration_ = callbackGeneration_;
    if (closed_ || finished_)
    {
      current = std::exchange(callback_, {});
    }
    else
    {
      current = callback_;
    }
    callbackDone_.notify_all();
  }
}

}  // namespace mcp::transport::http
