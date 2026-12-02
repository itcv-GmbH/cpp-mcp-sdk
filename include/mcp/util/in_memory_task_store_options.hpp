#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>

#include <mcp/security/limits.hpp>

namespace mcp::util
{

struct InMemoryTaskStoreOptions
{
  std::int64_t maxTaskTtlMilliseconds = static_cast<std::int64_t>(security::kDefaultMaxTaskTtlMilliseconds);
  std::size_t maxActiveTasksPerAuthContext = security::kDefaultMaxConcurrentTasksPerAuthContext;
  /// Time source for timestamps and TTL expiry; the system clock when empty.
  /// With a custom clock, expiry is evaluated on every store operation
  /// rather than by timed waits.
  std::function<std::chrono::system_clock::time_point()> clock;
};

}  // namespace mcp::util
