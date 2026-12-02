#include <chrono>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "mcp/transport/http/sse_stream_channel.hpp"

namespace mcp::transport::http
{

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

  buffer_.append(bytes);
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
  if (closed_)
  {
    return;
  }

  closed_ = true;
  buffer_.clear();
  buffer_.shrink_to_fit();
  notifyLocked();
}

auto SseStreamChannel::isClosed() const -> bool
{
  const std::scoped_lock lock(mutex_);
  return closed_ || finished_;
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
