#pragma once

#include <mcp/runtime/runtime.hpp>

namespace mcp::runtime
{

/// What the router needs to know about a runtime beyond its public interface.
struct RuntimeIoAccess
{
  [[nodiscard]] static auto isIoStopped(const Runtime &runtime) noexcept -> bool;
  [[nodiscard]] static auto runningInHandlerThread(const Runtime &runtime) noexcept -> bool;
  [[nodiscard]] static auto isHandlerStopped(const Runtime &runtime) noexcept -> bool;
};

}  // namespace mcp::runtime
