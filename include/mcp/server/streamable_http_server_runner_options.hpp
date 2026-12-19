#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

#include <boost/asio/thread_pool.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/transport/all.hpp>

namespace mcp::server
{

struct StreamableHttpServerRunnerOptions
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
  StreamableHttpServerRunnerOptions() = default;
  ~StreamableHttpServerRunnerOptions() = default;
  StreamableHttpServerRunnerOptions(const StreamableHttpServerRunnerOptions &) = default;
  auto operator=(const StreamableHttpServerRunnerOptions &) -> StreamableHttpServerRunnerOptions & = default;
  StreamableHttpServerRunnerOptions(StreamableHttpServerRunnerOptions &&) noexcept = default;
  auto operator=(StreamableHttpServerRunnerOptions &&) noexcept -> StreamableHttpServerRunnerOptions & = default;
#ifdef _MSC_VER
#  pragma warning(pop)
#elif defined(__clang__)
#  pragma clang diagnostic pop
#elif defined(__GNUC__)
#  pragma GCC diagnostic pop
#endif

  transport::http::StreamableHttpServerOptions transportOptions;

  /// If set, per-session Server instances are evicted after this
  /// duration of inactivity. Each accepted request resets the idle
  /// timer for that session.
  std::optional<std::chrono::milliseconds> idleSessionTimeout;

  /// If set, caps the concurrent per-session Server instance count.
  /// When exceeded, the least-recently-active session is evicted.
  std::optional<std::size_t> maxSessionCount;

  /// Deprecated no-op (retained for source compatibility): the runner creates
  /// no thread pool and runs its work on its transport's runtime (see
  /// `runtime`).
  [[deprecated("Ignored; configure StreamableHttpServerRunnerOptions::runtime instead")]]
  std::shared_ptr<boost::asio::thread_pool> sharedCompletionPool;

  /// Deprecated no-op (retained for source compatibility): the runner creates
  /// no thread pool and runs its work on its transport's runtime (see
  /// `runtime`).
  [[deprecated("Ignored; configure StreamableHttpServerRunnerOptions::runtime instead")]]
  std::shared_ptr<boost::asio::thread_pool> sharedTimeoutPool;

  /// Extra `GET` routes served next to the MCP endpoint (for example an
  /// extension's discovery document). Paths match with the query string
  /// ignored; `HttpRoute::servedBeforeAuthorization` selects whether a
  /// route bypasses origin and bearer-token checks. `OPTIONS` on a route is
  /// answered automatically; unregistered paths keep answering 404. Invalid
  /// or colliding routes make the runner constructor throw
  /// std::invalid_argument.
  std::vector<transport::http::HttpRoute> routes;

  /// The runtime of the runner's HTTP transport, which also runs the runner's
  /// own work (the activation of a listen stream that buffered
  /// notifications). It is passed down to `transportOptions.http.runtime`
  /// unless the transport already carries one; that runtime then runs both,
  /// and this one is not used. When neither is set,
  /// `transportOptions.http.workerThreadCount` (if set) creates a private
  /// runtime with that many I/O threads and the default handler and blocking
  /// threads of `runtime::RuntimeOptions`; otherwise the process default
  /// (`runtime::Runtime::shared()`) is used. Servers run on the runtime their
  /// own configuration names (`ServerConfiguration::runtime`).
  std::shared_ptr<runtime::Runtime> runtime;
};

}  // namespace mcp::server
