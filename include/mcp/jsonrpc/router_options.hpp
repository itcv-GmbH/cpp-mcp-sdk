#pragma once

#include <cstddef>
#include <memory>

#include <boost/asio/thread_pool.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/security/limits.hpp>

namespace mcp::jsonrpc
{

/**
 * @brief Configuration options for the Router.
 */
struct RouterOptions
{
  std::size_t maxConcurrentInFlightRequests = security::kDefaultMaxConcurrentInFlightRequests;
  /// Error reporter callback for background execution context failures.
  /// If not set, errors are silently suppressed.
  ::mcp::ErrorReporter errorReporter;

  /// Execution runtime used by this router. When empty, `runtime::Runtime::shared()` is used.
  std::shared_ptr<runtime::Runtime> runtime;

  /// Optional shared completion thread pool for inbound request handler futures.
  /// When provided, every Router using these options shares this pool instead of
  /// creating a dedicated 4-thread pool, eliminating per-session thread growth.
  /// The caller owns the lifetime of the pool; it must outlive all Routers using it.
  std::shared_ptr<boost::asio::thread_pool> completionPool;

  /// Optional shared timeout thread pool for outbound request timers.
  /// Shares the same lifetime and ownership semantics as completionPool.
  std::shared_ptr<boost::asio::thread_pool> timeoutPool;
};

}  // namespace mcp::jsonrpc
