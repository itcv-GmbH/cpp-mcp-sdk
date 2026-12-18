#pragma once

#include <mcp/runtime/runtime.hpp>

namespace mcp::runtime
{

/// What the router and the HTTP server runtime need to know about a runtime
/// beyond its public interface.
struct RuntimeIoAccess
{
  [[nodiscard]] static auto isIoStopped(const Runtime &runtime) noexcept -> bool;
  [[nodiscard]] static auto runningInHandlerThread(const Runtime &runtime) noexcept -> bool;
  /// True when the calling thread is running a handler of the runtime's I/O context -
  /// the executor the accept chains and the session strands hang off. A caller inside
  /// such a handler is the thread a handler queued on that context has to wait for.
  [[nodiscard]] static auto runningInIoThread(const Runtime &runtime) noexcept -> bool;
  [[nodiscard]] static auto isHandlerStopped(const Runtime &runtime) noexcept -> bool;
};

}  // namespace mcp::runtime
