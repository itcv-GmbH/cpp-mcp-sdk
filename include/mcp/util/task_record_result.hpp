#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include <mcp/util/task.hpp>
#include <mcp/util/task_store_error.hpp>

namespace mcp::util
{

struct TaskRecordResult
{
  TaskStoreError error = TaskStoreError::kNone;
  std::optional<std::string> errorMessage;
  Task task;
  /// Monotonic per-task mutation revision incremented on every store mutation
  /// by stores that track revisions (for example InMemoryTaskStore). Zero when
  /// left unset by custom TaskStore implementations.
  std::uint64_t revision = 0;
};
}  // namespace mcp::util
