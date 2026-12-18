#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include <mcp/export.hpp>
#include <mcp/util/task_create_options.hpp>
#include <mcp/util/task_input_result.hpp>
#include <mcp/util/task_input_update_result.hpp>
#include <mcp/util/task_metadata_update.hpp>
#include <mcp/util/task_record_result.hpp>
#include <mcp/util/task_terminal_result.hpp>
#include <mcp/detail/completion.hpp>

namespace mcp::util
{

class MCP_SDK_EXPORT TaskStore
{
public:
  TaskStore() = default;
  TaskStore(const TaskStore &) = delete;
  TaskStore(TaskStore &&) = delete;
  auto operator=(const TaskStore &) -> TaskStore & = delete;
  auto operator=(TaskStore &&) -> TaskStore & = delete;
  virtual ~TaskStore() = default;

  virtual auto createTask(TaskCreateOptions options) -> TaskRecordResult = 0;
  virtual auto getTask(std::string_view taskId, const std::optional<std::string> &authContext) -> TaskRecordResult = 0;
  virtual auto listTasks(const std::optional<std::string> &authContext) -> std::vector<Task> = 0;

  virtual auto updateTaskStatus(std::string_view taskId, TaskStatus status, std::optional<std::string> statusMessage, const std::optional<std::string> &authContext)
    -> TaskRecordResult = 0;

  virtual auto setTaskResult(std::string_view taskId,
                             TaskStatus terminalStatus,
                             std::optional<std::string> statusMessage,
                             jsonrpc::JsonValue result,
                             const std::optional<std::string> &authContext) -> TaskRecordResult = 0;

  virtual auto setTaskError(std::string_view taskId,
                            TaskStatus terminalStatus,
                            std::optional<std::string> statusMessage,
                            JsonRpcError error,
                            const std::optional<std::string> &authContext) -> TaskRecordResult = 0;

  virtual auto cancelTask(std::string_view taskId, std::optional<std::string> statusMessage, JsonRpcError cancellationError, const std::optional<std::string> &authContext)
    -> TaskRecordResult = 0;

  virtual auto waitForTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext) -> TaskTerminalResult = 0;

  /// Calls @p completion once @p taskId reaches a terminal state, or at once
  /// when the task is already terminal, was not found or access is denied.
  /// The error field of the delivered @link TaskTerminalResult@endlink carries
  /// those outcomes; a @link mcp::detail::Completion@endlink that is destroyed
  /// uninvoked delivers its dropped error instead.
  ///
  /// The default blocks the caller on waitForTaskTerminal() and then calls
  /// @p completion, so a store that does not override it keeps the behaviour
  /// of a blocking wait. A store that overrides it should deliver @p
  /// completion without parking the caller's thread.
  virtual auto onTaskTerminal(std::string_view taskId,
                              const std::optional<std::string> &authContext,
                              ::mcp::detail::Completion<TaskTerminalResult> completion) -> void;

  // Modern (2026-07-28 tasks extension) input-request operations. These are
  // non-pure with default `kUnsupported` results so existing TaskStore
  // implementations remain source-compatible; stores that serve the modern
  // task lifecycle override them.
  virtual auto setTaskInputRequired(std::string_view taskId,
                                    jsonrpc::JsonValue inputRequests,
                                    std::optional<std::string> requestState,
                                    std::optional<std::string> statusMessage,
                                    const std::optional<std::string> &authContext) -> TaskRecordResult;

  virtual auto applyTaskInputResponses(std::string_view taskId, const jsonrpc::JsonValue &inputResponses, const std::optional<std::string> &authContext) -> TaskInputUpdateResult;

  virtual auto waitForTaskInput(std::string_view taskId, const std::optional<std::string> &authContext) -> TaskInputResult;

  /// Changes statusMessage, ttl or pollInterval of a non-terminal task
  /// without a status change. Default: kUnsupported.
  virtual auto updateTaskMetadata(std::string_view taskId, const TaskMetadataUpdate &update, const std::optional<std::string> &authContext) -> TaskRecordResult;
};

}  // namespace mcp::util
