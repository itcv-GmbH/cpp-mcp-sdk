#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/implementation.hpp>
#include <mcp/mrtr/input_required_result.hpp>
#include <mcp/server/content_factories.hpp>
#include <mcp/server/tool_task_launch.hpp>
#include <mcp/server/tool_task_options.hpp>

namespace mcp::server
{

struct CallToolResult
{
  [[nodiscard]] static auto text(std::string_view text) -> CallToolResult
  {
    CallToolResult toolResult;
    toolResult.content.push_back(textContent(text));
    return toolResult;
  }

  [[nodiscard]] static auto errorText(std::string_view message) -> CallToolResult
  {
    CallToolResult toolResult;
    toolResult.content.push_back(textContent(message));
    toolResult.isError = true;
    return toolResult;
  }

  /**
   * @brief Answers this `tools/call` with a task (io.modelcontextprotocol/
   * tasks, 2026-07-28): the server creates the task durably, responds with
   * `CreateTaskResult` and runs @p work on the handler executor of the server's runtime; the task
   * completes with the result @p work returns.
   *
   * Decide per request: ToolCallContext::taskCreationAllowed tells whether
   * the request may be answered with a task. When it may not (legacy peer,
   * extension not enabled or not declared on this request), @p work runs
   * inline with an inline ToolTaskContext and its result is returned
   * directly. Multi round-trip input needed before the task exists is
   * resolved first by returning `inputRequired` from the handler; the
   * retried request may then return runAsTask.
   */
  [[nodiscard]] static auto runAsTask(ToolTaskWork work, ToolTaskOptions options = {}) -> CallToolResult
  {
    CallToolResult toolResult;
    toolResult.task = ToolTaskLaunch {std::move(work), std::move(options)};
    return toolResult;
  }

  jsonrpc::JsonValue content = jsonrpc::JsonValue::array();
  std::optional<jsonrpc::JsonValue> structuredContent;
  bool isError = false;
  std::optional<jsonrpc::JsonValue> metadata;

  /// Parsed modern resultType ("complete" when absent, i.e. legacy peers).
  std::string resultType {"complete"};

  /// Server identity echoed in result _meta (io.modelcontextprotocol/serverInfo).
  std::optional<lifecycle::session::Implementation> serverInfo;

  /**
   * @brief Modern (2026-07-28+) MRTR escape: when set, the server responds
   * with this `InputRequiredResult` (resultType `input_required`) instead of
   * a complete tool result. Ignored for legacy peers — a handler setting it
   * outside modern mode yields an error tool result instead.
   */
  std::optional<mcp::mrtr::InputRequiredResult> inputRequired;

  /// Set by runAsTask: answer with a task running this work.
  std::optional<ToolTaskLaunch> task;
};

}  // namespace mcp::server
