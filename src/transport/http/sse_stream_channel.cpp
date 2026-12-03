#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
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
      pending = closeLocked();
      accepted = false;
    }
    else
    {
      buffer_.append(bytes);
      ++bufferedWrites_;
      pending = takeCallbackLocked();
    }
  }

  invokeCallback(std::move(pending));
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
    pending = takeCallbackLocked();
  }

  invokeCallback(std::move(pending));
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
  // The replaced callback is destroyed outside the lock: its captures must
  // never run their destructors while the channel lock is held.
  std::function<void()> previous;
  PendingCallback pending;
  {
    std::unique_lock lock(mutex_);
    previous = std::exchange(callback_, std::move(callback));
    const std::uint64_t newGeneration = ++callbackGeneration_;
    const std::thread::id selfId = std::this_thread::get_id();
    callbackDone_.wait(lock,
                       [this, selfId, newGeneration]() -> bool
                       {
                         return std::none_of(activeCallbacks_.begin(),
                                             activeCallbacks_.end(),
                                             [selfId, newGeneration](const std::pair<std::thread::id, std::uint64_t> &entry) -> bool
                                             { return entry.first != selfId && entry.second < newGeneration; });
                       });
    if (callbackGeneration_ == newGeneration && callback_ && (closed_ || finished_ || !buffer_.empty()))
    {
      pending = callback_;
      activeCallbacks_.emplace_back(selfId, callbackGeneration_);
    }
  }

  previous = {};
  invokeCallback(std::move(pending));
}

auto SseStreamChannel::close() -> void
{
  PendingCallback pending;
  {
    const std::scoped_lock lock(mutex_);
    pending = closeLocked();
  }

  invokeCallback(std::move(pending));
}

auto SseStreamChannel::closeLocked() -> PendingCallback
{
  if (closed_)
  {
    return {};
  }

  closed_ = true;
  buffer_.clear();
  buffer_.shrink_to_fit();
  bufferedWrites_ = 0;
  return takeCallbackLocked();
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

auto SseStreamChannel::takeCallbackLocked() -> PendingCallback
{
  available_.notify_all();
  if (!callback_)
  {
    return {};
  }

  activeCallbacks_.emplace_back(std::this_thread::get_id(), callbackGeneration_);
  return callback_;
}

auto SseStreamChannel::finishActiveCallbackLocked(std::thread::id threadId) noexcept -> void
{
  for (auto it = activeCallbacks_.rbegin(); it != activeCallbacks_.rend(); ++it)
  {
    if (it->first == threadId)
    {
      activeCallbacks_.erase(std::next(it).base());
      break;
    }
  }

  callbackDone_.notify_all();
}

auto SseStreamChannel::invokeCallback(PendingCallback callback) -> void
{
  if (!callback)
  {
    return;
  }

  struct ActiveGuard
  {
    explicit ActiveGuard(SseStreamChannel *channel) noexcept
      : self(channel)
    {
    }
    ActiveGuard(const ActiveGuard &) = delete;
    ActiveGuard(ActiveGuard &&) = delete;
    auto operator=(const ActiveGuard &) -> ActiveGuard & = delete;
    auto operator=(ActiveGuard &&) -> ActiveGuard & = delete;
    ~ActiveGuard() noexcept
    {
      try
      {
        const std::scoped_lock lock(self->mutex_);
        self->finishActiveCallbackLocked(std::this_thread::get_id());
      }
      catch (...)
      {
        // Destructors must not throw.
      }
    }

    SseStreamChannel *self;
  };
  const ActiveGuard activeGuard {this};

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
  const ResetGuard resetGuard {&callback};

  callback();
}

}  // namespace mcp::transport::http
