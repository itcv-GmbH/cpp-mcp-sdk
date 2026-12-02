#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <mcp/export.hpp>
#include <mcp/transport/http/sse_stream_source.hpp>

namespace mcp::transport::http
{

/// In-memory SseStreamSource: producers append encoded SSE bytes and finish
/// the stream; one consumer reads them. Used by StreamableHttpServer for the
/// live tail of open request-scoped streams, and usable by custom request
/// executors that bridge a stream in process.
///
/// Availability callbacks run under the channel lock. Setting a callback while
/// bytes are pending or after the stream ended invokes it once immediately,
/// so a consumer that installs its callback after an empty read cannot miss a
/// wakeup.
class MCP_SDK_EXPORT SseStreamChannel final : public SseStreamSource
{
public:
  SseStreamChannel() = default;
  ~SseStreamChannel() override = default;

  SseStreamChannel(const SseStreamChannel &) = delete;
  SseStreamChannel(SseStreamChannel &&) = delete;
  auto operator=(const SseStreamChannel &) -> SseStreamChannel & = delete;
  auto operator=(SseStreamChannel &&) -> SseStreamChannel & = delete;

  /// Producer side: appends encoded SSE bytes. Returns false (bytes dropped)
  /// once the stream ended.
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

private:
  auto notifyLocked() -> void;

  mutable std::mutex mutex_;
  std::condition_variable available_;
  std::string buffer_;
  bool finished_ = false;
  bool closed_ = false;
  std::function<void()> callback_;
};

}  // namespace mcp::transport::http
