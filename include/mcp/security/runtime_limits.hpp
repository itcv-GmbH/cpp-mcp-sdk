#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace mcp::security
{

inline constexpr std::size_t kDefaultMaxMessageSizeBytes = static_cast<std::size_t>(1024U) * static_cast<std::size_t>(1024U);
inline constexpr std::size_t kDefaultMaxConcurrentInFlightRequests = 1024U;
inline constexpr std::size_t kDefaultMaxConnections = 512U;
inline constexpr std::size_t kDefaultMaxSseBufferedMessages = 1024U;
inline constexpr std::size_t kDefaultMaxSseBufferedBytes = 4U * kDefaultMaxMessageSizeBytes;
inline constexpr std::int64_t kDefaultMaxSseStreamDurationMilliseconds = 30LL * 60LL * 1000LL;
inline constexpr std::uint32_t kDefaultMaxRetryAttempts = 64U;
inline constexpr std::uint32_t kDefaultMaxRetryDelayMilliseconds = 60U * 1000U;
inline constexpr std::int64_t kDefaultMaxTaskTtlMilliseconds = 24LL * 60LL * 60LL * 1000LL;
inline constexpr std::size_t kDefaultMaxConcurrentTasksPerAuthContext = 128U;

struct RuntimeLimits
{
  std::size_t maxMessageSizeBytes = kDefaultMaxMessageSizeBytes;
  std::size_t maxConcurrentInFlightRequests = kDefaultMaxConcurrentInFlightRequests;
  std::size_t maxConnections = kDefaultMaxConnections;
  std::chrono::milliseconds maxSseStreamDuration {kDefaultMaxSseStreamDurationMilliseconds};
  std::size_t maxSseBufferedMessages = kDefaultMaxSseBufferedMessages;
  /// Bytes one live SSE stream may hold for a reader that does not keep up.
  /// The server closes a live response stream (`subscriptions/listen`) whose
  /// buffer would grow past it or past `maxSseBufferedMessages` events; a
  /// client stops reading a streamed response while it holds this much
  /// unread, so TCP flow control slows the server down.
  std::size_t maxSseBufferedBytes = kDefaultMaxSseBufferedBytes;
  std::uint32_t maxRetryAttempts = kDefaultMaxRetryAttempts;
  std::uint32_t maxRetryDelayMilliseconds = kDefaultMaxRetryDelayMilliseconds;
  std::int64_t maxTaskTtlMilliseconds = kDefaultMaxTaskTtlMilliseconds;
  std::size_t maxConcurrentTasksPerAuthContext = kDefaultMaxConcurrentTasksPerAuthContext;
};

}  // namespace mcp::security
