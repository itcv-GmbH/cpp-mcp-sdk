#pragma once

#include <cstddef>

#include <mcp/sdk/error_reporter.hpp>

namespace mcp::runtime
{

/**
 * @brief Configuration options for constructing a private Runtime instance.
 */
struct RuntimeOptions
{
  static constexpr std::size_t kDefaultIoThreads = 2;
  static constexpr std::size_t kDefaultBlockingThreads = 8;

  /// Worker threads dedicated to protocol strands, timers, and socket I/O.
  /// SDK code never runs user callbacks on these threads.
  std::size_t ioThreads = kDefaultIoThreads;

  /// Worker threads for request handlers, callback strands, and task work.
  /// 0 selects max(4, std::thread::hardware_concurrency()).
  std::size_t handlerThreads = 0;

  /// Upper bound on threads reserved for synchronous user-supplied hooks
  /// (legacy pending futures, synchronous Transport::send(), RequestExecutor,
  /// AccessTokenProvider, synchronous OAuthTokenVerifier, waitBeforeReconnect).
  std::size_t blockingThreads = kDefaultBlockingThreads;
  /// Optional callback invoked when background execution reports an error.
  ErrorReporter errorReporter;
};

}  // namespace mcp::runtime
