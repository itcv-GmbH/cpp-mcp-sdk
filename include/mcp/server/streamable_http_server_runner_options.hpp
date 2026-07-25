#pragma once

#include <chrono>
#include <cstddef>
#include <optional>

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
};

}  // namespace mcp::server
