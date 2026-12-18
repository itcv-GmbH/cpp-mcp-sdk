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
  transport::http::StreamableHttpServerOptions transportOptions;

  /// If set, per-session Server instances are evicted after this
  /// duration of inactivity. Each accepted request resets the idle
  /// timer for that session.
  std::optional<std::chrono::milliseconds> idleSessionTimeout;

  /// If set, caps the concurrent per-session Server instance count.
  /// When exceeded, the least-recently-active session is evicted.
  std::optional<std::size_t> maxSessionCount;

  /// Optional shared completion pool used by all per-session Routers.
  /// When not set, the runner creates a default pool with a fixed count of
  /// 4 worker threads, independent of the machine's core count.
  std::shared_ptr<boost::asio::thread_pool> sharedCompletionPool;

  /// Retained for source compatibility; ignored (per-session Router timers run on the runtime's
  /// protocol strand).
  std::shared_ptr<boost::asio::thread_pool> sharedTimeoutPool;

  /// Extra `GET` routes served next to the MCP endpoint (for example an
  /// extension's discovery document). Paths match with the query string
  /// ignored; `HttpRoute::servedBeforeAuthorization` selects whether a
  /// route bypasses origin and bearer-token checks. `OPTIONS` on a route is
  /// answered automatically; unregistered paths keep answering 404. Invalid
  /// or colliding routes make the runner constructor throw
  /// std::invalid_argument.
  std::vector<transport::http::HttpRoute> routes;

  /// The runtime for the runner's HTTP transport. It is passed down to
  /// `transportOptions.http.runtime` unless the transport already carries one.
  /// When neither is set, `transportOptions.http.workerThreadCount` (if set)
  /// creates a private runtime with that many I/O threads.
  std::shared_ptr<runtime::Runtime> runtime;
};

}  // namespace mcp::server
