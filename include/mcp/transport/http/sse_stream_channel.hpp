#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <mcp/detail/async_scope.hpp>
#include <mcp/export.hpp>
#include <mcp/transport/http/sse_stream_source.hpp>

namespace mcp::transport::http
{

/// In-memory SseStreamSource: producers append encoded SSE bytes and finish
/// the stream; one consumer reads them. Used by StreamableHttpServer for the
/// live tail of open request-scoped streams, and usable by custom request
/// executors that bridge a stream in process.
///
/// Availability callbacks run outside the channel lock, serialized to at most
/// one invocation at a time (concurrent wake-ups coalesce into one more run),
/// so a callback may safely re-enter the channel (for example, close(), read(),
/// or setAvailabilityCallback()). Setting a callback while bytes are pending or
/// after the stream ended invokes it once immediately, so a consumer that
/// installs its callback after an empty read cannot miss a wakeup. Clearing or
/// replacing the callback waits for any in-flight invocation of the previous
/// callback on other threads to complete before returning; the replaced
/// callback is never invoked afterwards. Once the channel is closed or finished
/// and its final wakeup has been delivered, it drops its stored callback.
///
/// A channel built with limits never holds more than @p maxBufferedBytes
/// unread bytes or @p maxBufferedWrites unread writes: a write that would
/// exceed either closes the channel (as close() does) and returns false, so a
/// reader that does not keep up costs bounded memory.
class MCP_SDK_EXPORT SseStreamChannel final : public SseStreamSource
{
public:
  /// Unbounded channel.
  SseStreamChannel() = default;
  SseStreamChannel(std::size_t maxBufferedBytes, std::size_t maxBufferedWrites);
  ~SseStreamChannel() override = default;
  SseStreamChannel(const SseStreamChannel &) = delete;
  SseStreamChannel(SseStreamChannel &&) = delete;
  auto operator=(const SseStreamChannel &) -> SseStreamChannel & = delete;
  auto operator=(SseStreamChannel &&) -> SseStreamChannel & = delete;

  /// Producer side: appends encoded SSE bytes. Returns false (bytes dropped)
  /// once the stream ended, or when the bytes would exceed the channel's
  /// limits; the channel is closed then.
  auto write(std::string_view bytes) -> bool;

  /// Producer side: ends the stream. The consumer still reads what is
  /// buffered, then sees the end. Idempotent.
  auto finish() -> void;

  auto read(std::chrono::milliseconds maxWait) -> std::optional<std::string> override;
  auto setAvailabilityCallback(std::function<void()> callback) -> void override;
  /// Consumer side: ends the stream and discards buffered bytes; later
  /// writes return false. Idempotent.
  auto close() -> void override;
  [[nodiscard]] auto isClosed() const -> bool override;

  /// Unread bytes currently held.
  [[nodiscard]] auto bufferedBytes() const -> std::size_t;

private:
  using PendingCallback = std::function<void()>;

  auto scheduleCallbackLocked() -> PendingCallback;
  auto closeLocked(PendingCallback &dropped) -> PendingCallback;
  auto runCallbackLoop(PendingCallback current) -> void;

  mutable std::mutex mutex_;
  std::condition_variable available_;
  std::condition_variable callbackDone_;
  std::string buffer_;
  std::size_t maxBufferedBytes_ = std::numeric_limits<std::size_t>::max();
  std::size_t maxBufferedWrites_ = std::numeric_limits<std::size_t>::max();
  std::size_t bufferedWrites_ = 0;
  bool finished_ = false;
  bool closed_ = false;
  std::function<void()> callback_;
  std::uint64_t callbackGeneration_ = 0;
  /// True while one thread owns the callback loop (from claiming a wakeup
  /// until it releases it); loopGeneration_ is the callback generation the
  /// owner last claimed or observed. Re-entrancy is decided by the callback
  /// frame (AsyncScope::isCurrentThreadActive()), not by thread identity.
  bool loopActive_ = false;
  std::uint64_t loopGeneration_ = 0;
  bool notifyPending_ = false;
  ::mcp::detail::AsyncScope callbackScope_;
};

}  // namespace mcp::transport::http
