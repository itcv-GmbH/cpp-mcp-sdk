#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "mcp/transport/http/sse_stream_channel.hpp"

#include "mcp/detail/async_scope.hpp"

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
    const std::uint64_t newGeneration = ++callbackGeneration_;
    previous = std::exchange(callback_, {});
    notifyPending_ = false;

    if (callbackScope_.isCurrentThreadActive())
    {
      // Re-entrant replacement from inside the running callback: this thread
      // owns the loop, so hand the replacement to the enclosing loop instead
      // of waiting on ourselves or recursing into another run.
      if (callback)
      {
        callback_ = std::move(callback);
        notifyPending_ = closed_ || finished_ || !buffer_.empty();
      }
    }
    else
    {
      // D19/Q3: a cross-thread replacement or clear waits for the posted
      // call's completion - bounded by the callback's own completion, not by
      // thread identity - before installing.
      while (loopActive_ && loopGeneration_ < newGeneration)
      {
        callbackDone_.wait(lock);
      }
      if (callbackGeneration_ == newGeneration && callback)
      {
        if (closed_ || finished_)
        {
          // Ended channels never retain a callback; invoke once immediately.
          pending = std::move(callback);
          loopActive_ = true;
          loopGeneration_ = newGeneration;
          notifyPending_ = false;
        }
        else
        {
          callback_ = std::move(callback);
          if (!buffer_.empty())
          {
            pending = callback_;
            loopActive_ = true;
            loopGeneration_ = newGeneration;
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

  if (loopActive_)
  {
    if (callbackScope_.isCurrentThreadActive())
    {
      // Re-entrant close() from the running callback: drop the stored callback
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

  loopActive_ = true;
  loopGeneration_ = callbackGeneration_;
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

  if (loopActive_)
  {
    notifyPending_ = true;
    return {};
  }

  loopActive_ = true;
  loopGeneration_ = callbackGeneration_;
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
          self->loopActive_ = false;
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
    {
      // The stack-pinned frame marks this thread as the callback's runner for
      // the duration of the call, so a re-entrant setAvailabilityCallback() or
      // close() on this thread hands off instead of waiting on itself. The
      // channel never closes its scope, so the frame is always taken.
      const std::optional<::mcp::detail::AsyncScope::Invocation> frame = callbackScope_.tryEnter();
      static_cast<void>(frame);
      current();
    }
    // Destroy the invoked copy outside mutex_ before releasing loopActive_ so
    // cross-thread setAvailabilityCallback() sees captures already released.
    current = {};

    const std::scoped_lock lock(mutex_);
    if (!notifyPending_ || !callback_)
    {
      notifyPending_ = false;
      loopActive_ = false;
      callbackDone_.notify_all();
      runnerGuard.armed = false;
      return;
    }

    notifyPending_ = false;
    loopGeneration_ = callbackGeneration_;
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
