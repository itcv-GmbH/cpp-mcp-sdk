#pragma once

#include <optional>

#include <mcp/client/task_handle.hpp>
#include <mcp/server/call_tool_result.hpp>

namespace mcp::client
{

/**
 * @brief Outcome of a `tools/call` that may be answered with a task
 * (Client::callToolOrTask): exactly one of `result` and `task` is set.
 */
struct ToolCallOutcome
{
  /// The tool result, when the server answered synchronously.
  std::optional<server::CallToolResult> result;
  /// The task handle, when the server answered with `CreateTaskResult`.
  std::optional<TaskHandle> task;

  [[nodiscard]] auto isTask() const noexcept -> bool { return task.has_value(); }
};

}  // namespace mcp::client
