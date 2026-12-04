#pragma once

#include <functional>

#include <mcp/server/tool_task_options.hpp>

namespace mcp::server
{

struct CallToolResult;
class ToolTaskContext;

/// The work of a task-backed tool call. It returns the tool result the task
/// completes with (`isError: true` included); a thrown ToolCallError fails
/// the task, any other exception completes it with a tool error result.
using ToolTaskWork = std::function<CallToolResult(ToolTaskContext &)>;

/**
 * @brief A tool handler's request to answer `tools/call` with a task
 * (CallToolResult::runAsTask).
 */
struct ToolTaskLaunch
{
  ToolTaskWork work;
  ToolTaskOptions options;
};

}  // namespace mcp::server
