#include <chrono>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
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
    closeLocked();
    return false;
  }

  buffer_.append(bytes);
  ++bufferedWrites_;
  notifyLocked();
  return true;
}

auto SseStreamChannel::finish() -> void
{
  const std::scoped_lock lock(mutex_);
  if (finished_ || closed_)
  {
    return;
  }

  finished_ = true;
  notifyLocked();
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
  {
    const std::scoped_lock lock(mutex_);
    previous = std::exchange(callback_, std::move(callback));
    if (callback_ && (closed_ || finished_ || !buffer_.empty()))
    {
      callback_();
    }
  }
}

auto SseStreamChannel::close() -> void
{
  const std::scoped_lock lock(mutex_);
  closeLocked();
}

auto SseStreamChannel::closeLocked() -> void
{
  if (closed_)
  {
    return;
  }

  closed_ = true;
  buffer_.clear();
  buffer_.shrink_to_fit();
  bufferedWrites_ = 0;
  notifyLocked();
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

auto SseStreamChannel::notifyLocked() -> void
{
  available_.notify_all();
  if (callback_)
  {
    callback_();
  }
}

}  // namespace mcp::transport::http
