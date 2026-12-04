#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <mcp/util/task.hpp>
#include <mcp/util/task_store_error.hpp>

namespace mcp::util
{

// Result of applying an `inputResponses` map to a task awaiting input
// (modern `tasks/update`). Follows the extension's eventually-consistent
// model: the acknowledgement does not reflect the task's observable status.
struct TaskInputUpdateResult
{
  TaskStoreError error = TaskStoreError::kNone;
  std::optional<std::string> errorMessage;
  // The task as observed after applying the responses (may still be
  // kInputRequired when only a partial set of responses was provided).
  Task task;
  // Keys from the received `inputResponses` that were not outstanding for
  // the task (never issued, already satisfied, or superseded). The server
  // ignores these per the extension specification.
  std::vector<std::string> ignoredKeys;
  // True when no outstanding input requests remain after this update.
  bool allOutstandingSatisfied = false;
  /// Monotonic per-task mutation revision (zero when unset by custom stores).
  std::uint64_t revision = 0;
};
}  // namespace mcp::util
