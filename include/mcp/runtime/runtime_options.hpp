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

  /// Worker threads for socket I/O, connection strands and timers. Application code runs here
  /// only where its header says so (the completion of HttpClientRuntime::asyncExecute(), the
  /// continuation of a deferred request of a standalone HttpServerRuntime) and must then
  /// return quickly.
  std::size_t ioThreads = kDefaultIoThreads;

  /// Worker threads for request handlers, notification handlers, response and progress
  /// callbacks, and task work. 0 selects max(4, std::thread::hardware_concurrency()).
  std::size_t handlerThreads = 0;

  /// Upper bound on threads for work that may block: the wait for a legacy handler's pending
  /// std::future, the RequestExecutor, AccessTokenProvider, waitBeforeReconnect and
  /// reconnectDelay calls of the HTTP client transport's asyncSend() and listen loop, the
  /// dnsResolver and addressFilter calls of HttpClientRuntime::asyncExecute(), the key
  /// retrievals of JwksCache::resolveAsync(), and stdio writes a child does not take at once.
  std::size_t blockingThreads = kDefaultBlockingThreads;
  /// Optional callback invoked when background execution reports an error.
  ErrorReporter errorReporter;
};

}  // namespace mcp::runtime
