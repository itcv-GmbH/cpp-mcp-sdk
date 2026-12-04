#pragma once

#include <chrono>
#include <functional>
#include <optional>
#include <string>

#include <mcp/export.hpp>

namespace mcp::transport::http
{

/// Live tail of an open `text/event-stream` response: the encoded SSE bytes
/// a stream produces after its response was built (server side) or after
/// its headers and immediately available body arrived (client side).
///
/// Implementations are thread-safe: one consumer reads while producers
/// append from other threads.
class MCP_SDK_EXPORT SseStreamSource
{
public:
  SseStreamSource() = default;
  virtual ~SseStreamSource() = default;

  SseStreamSource(const SseStreamSource &) = delete;
  SseStreamSource(SseStreamSource &&) = delete;
  auto operator=(const SseStreamSource &) -> SseStreamSource & = delete;
  auto operator=(SseStreamSource &&) -> SseStreamSource & = delete;

  /// Blocks up to maxWait for more encoded SSE bytes; returns "" when none
  /// arrived in time, std::nullopt once the stream ended and everything was
  /// read (or the consumer closed it).
  virtual auto read(std::chrono::milliseconds maxWait) -> std::optional<std::string> = 0;

  /// Callback fired (from any thread, possibly under an internal lock: it
  /// must only post/notify) when bytes become available or the stream ends.
  /// Replaces the previous one; an empty function clears it. Once cleared no
  /// further invocation is in progress.
  virtual auto setAvailabilityCallback(std::function<void()> callback) -> void = 0;

  /// Ends the stream from the consumer side (client gave up, connection
  /// lost). Idempotent.
  virtual auto close() -> void = 0;

  /// True once the stream ended, whether its producer finished it or its
  /// consumer closed it.
  [[nodiscard]] virtual auto isClosed() const -> bool = 0;
};

}  // namespace mcp::transport::http
