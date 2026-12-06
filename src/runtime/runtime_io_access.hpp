#pragma once

#include <mcp/runtime/runtime.hpp>

namespace mcp::runtime
{

struct RuntimeIoAccess
{
  [[nodiscard]] static auto runningInIoThread(const Runtime &runtime) noexcept -> bool;
  [[nodiscard]] static auto pollIoOneOnCurrentThread(Runtime &runtime) noexcept -> bool;
  [[nodiscard]] static auto isIoStopped(const Runtime &runtime) noexcept -> bool;
  [[nodiscard]] static auto runningInHandlerThread(const Runtime &runtime) noexcept -> bool;
  [[nodiscard]] static auto pollHandlerOneOnCurrentThread(Runtime &runtime) noexcept -> bool;
  [[nodiscard]] static auto isHandlerStopped(const Runtime &runtime) noexcept -> bool;
};

}  // namespace mcp::runtime
