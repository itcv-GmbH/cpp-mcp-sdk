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
#ifdef _MSC_VER
#  pragma warning(push)
#  pragma warning(disable : 4996)
#elif defined(__clang__)
#  pragma clang diagnostic push
#  pragma clang diagnostic ignored "-Wdeprecated-declarations"
#elif defined(__GNUC__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
  RouterOptions() = default;
  ~RouterOptions() = default;
  RouterOptions(const RouterOptions &) = default;
  auto operator=(const RouterOptions &) -> RouterOptions & = default;
  RouterOptions(RouterOptions &&) noexcept = default;
  auto operator=(RouterOptions &&) noexcept -> RouterOptions & = default;
#ifdef _MSC_VER
#  pragma warning(pop)
#elif defined(__clang__)
#  pragma clang diagnostic pop
#elif defined(__GNUC__)
#  pragma GCC diagnostic pop
#endif

  std::size_t maxConcurrentInFlightRequests = security::kDefaultMaxConcurrentInFlightRequests;
  /// Error reporter callback for background execution context failures.
  /// If not set, errors are silently suppressed.
  ::mcp::ErrorReporter errorReporter;

  /// Execution runtime used by this router. When empty, `runtime::Runtime::shared()` is used.
  std::shared_ptr<runtime::Runtime> runtime;

  /// Deprecated no-op (retained for source compatibility; configure `runtime` instead).
  [[deprecated("Ignored; configure RouterOptions::runtime instead")]]
  std::shared_ptr<boost::asio::thread_pool> completionPool;

  /// Deprecated no-op (retained for source compatibility; configure `runtime` instead).
  [[deprecated("Ignored; configure RouterOptions::runtime instead")]]
  std::shared_ptr<boost::asio::thread_pool> timeoutPool;
};

}  // namespace mcp::jsonrpc
