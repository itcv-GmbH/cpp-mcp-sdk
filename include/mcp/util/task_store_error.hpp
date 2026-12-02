#pragma once

#include <cstdint>

namespace mcp::util
{

enum class TaskStoreError : std::uint8_t
{
  kNone,
  kNotFound,
  kAccessDenied,
  kInvalidTransition,
  kTerminalImmutable,
  kLimitExceeded,
  kUnsupported,
  /// An `inputRequests` key was already issued earlier in the task's
  /// lifetime (keys are unique per task).
  kInputKeyReused,
};

}  // namespace mcp::util
