#include <atomic>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/server/server.hpp"

#include <boost/asio/post.hpp>

#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/server/call_tool_result.hpp"
#include "mcp/server/detail/helpers.hpp"
#include "mcp/server/tool_call_error.hpp"
#include "mcp/server/tool_definition.hpp"
#include "mcp/server/tool_task_context.hpp"
#include "mcp/server/tool_task_launch.hpp"
#include "mcp/util/create_task_result.hpp"
#include "mcp/util/task_create_options.hpp"
#include "mcp/util/task_receiver.hpp"
#include "mcp/util/task_status.hpp"
#include "server/server_internal.hpp"

namespace mcp::server
{

auto Server::Core::cancelTaskWorkerTargets(const std::vector<std::pair<jsonrpc::RequestContext, std::string>> &targets) -> void
{
  if (!taskReceiver_)
  {
    return;
  }

  for (const auto &[taskContext, taskId] : targets)
  {
    try
    {
      static_cast<void>(taskReceiver_->cancelTask(taskContext, taskId, std::string("Server is shutting down.")));
    }
    catch (...)
    {
      reportCurrentException(configuration_.sessionOptions.errorReporter, "Server::stop(cancelTask)");
    }
    try
    {
      taskReceiver_->raiseCancellation(taskId);
    }
    catch (...)
    {
      reportCurrentException(configuration_.sessionOptions.errorReporter, "Server::stop(raiseCancellation)");
    }
  }
}

/// What the posted task work carries beyond the work itself. Its destructor
/// ends the task when the work was posted but never ran: the runtime was shut
/// down and the queued work was destroyed without being executed.
struct Server::Core::PostedTaskState
{
  std::shared_ptr<util::TaskReceiver> taskReceiver;
  std::shared_ptr<util::TaskStore> taskStore;
  /// The scalar routing fields only, as in the cancel entry: jsoncons
  /// destructors in RequestContext allocate inside noexcept destructions.
  jsonrpc::RequestContext context;
  std::string taskId;
  std::atomic<bool> ran {false};
  PostedTaskState() = default;

  PostedTaskState(const PostedTaskState &) = delete;
  auto operator=(const PostedTaskState &) -> PostedTaskState & = delete;
  PostedTaskState(PostedTaskState &&) = delete;
  auto operator=(PostedTaskState &&) -> PostedTaskState & = delete;

  ~PostedTaskState()
  {
    if (ran.load(std::memory_order_acquire))
    {
      return;
    }
    try
    {
      TaskWorkerState::endUnstartedTask(*taskReceiver, taskStore, context, taskId, TaskWorkerState::UnstartedTask::kWorkerNotStarted);
    }
    catch (...)
    {
      // Contained: queued handlers are destroyed during shutdown.
    }
  }
};

auto Server::Core::startTaskWorker(std::string taskId, const jsonrpc::RequestContext &context, std::function<void()> work) -> bool
{
  const std::shared_ptr<TaskWorkerState> state = taskWorkers_;
  if (!state)
  {
    return false;
  }

  std::optional<::mcp::detail::AsyncScope::Lease> lease;
  {
    const std::scoped_lock lock(state->mutex);
    if (state->stopping)
    {
      return false;
    }
    if (taskEpochs_.empty())
    {
      // The server was never started: the work still has an epoch to be
      // tracked in, and stop() closes and joins it.
      taskEpochs_.push_back(std::make_shared<::mcp::detail::AsyncScope>(tasksScope_.createChild()));
    }
    lease = taskEpochs_.back()->tryAcquire();
    if (!lease.has_value())
    {
      return false;
    }

    const auto entry = std::make_shared<TaskWorkerState::Entry>();
    entry->taskId = taskId;
    // Retain only the scalar routing fields read by cancelTask / status
    // observers; jsoncons::json destructors in RequestContext allocate inside
    // noexcept flatten_and_destroy() when nested objects are present.
    entry->context.protocolVersion = context.protocolVersion;
    entry->context.sessionId = context.sessionId;
    entry->context.authContext = context.authContext;
    entry->context.logLevel = context.logLevel;
    entry->context.streamId = context.streamId;
    state->entries.push_back(entry);
  }

  const auto posted = std::make_shared<PostedTaskState>();
  posted->taskReceiver = taskReceiver_;
  posted->taskStore = configuration_.taskStore;
  posted->taskId = std::move(taskId);
  posted->context.protocolVersion = context.protocolVersion;
  posted->context.sessionId = context.sessionId;
  posted->context.authContext = context.authContext;
  posted->context.logLevel = context.logLevel;
  posted->context.streamId = context.streamId;
  // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks) - the handler frees the function when destroyed, ran or not; asio::post's transfer is opaque to the analyzer.
  auto body = [lease = std::move(lease), state, posted, workSlot = std::optional<std::function<void()>>(std::in_place, std::move(work))]() mutable noexcept -> void
  {
    posted->ran.store(true, std::memory_order_release);
    // The frame marks this thread's work as in scope for join(), so a stop()
    // made inside the work does not wait for itself. adopt() succeeds even
    // after the epoch closed; the lease is never empty here.
    const auto frame = ::mcp::detail::AsyncScope::adopt(std::move(*lease));
    static_cast<void>(frame);
    try
    {
      (*workSlot)();
    }
    catch (...)
    {
      state->reportCurrentException("ServerToolTask");
    }
    // Destroy the captured work state (which may hold the last Server
    // reference) only after the epilogue has finished, and before the entry
    // is removed: removal is what stop() and the cancel path observe.
    try
    {
      workSlot.reset();
    }
    catch (...)
    {
      state->reportCurrentException("ServerToolTask");
    }
    {
      const std::scoped_lock lock(state->mutex);
      state->removeEntryLocked(posted->taskId);
    }
  };

  try
  {
    boost::asio::post(runtime_->handlerExecutor(), std::move(body));
  }
  catch (...)
  {
    // The work never runs and no one else will end the task: hand that
    // responsibility to the caller's unstarted-task path, then report.
    posted->ran.store(true, std::memory_order_release);
    const std::scoped_lock lock(state->mutex);
    state->removeEntryLocked(posted->taskId);
    throw;
  }
  return true;
}

auto Server::Core::TaskWorkerState::launchModernToolTask(Core &core,
                                                         const jsonrpc::RequestContext &context,
                                                         const jsonrpc::RequestId &requestId,
                                                         const std::string &toolName,
                                                         std::shared_ptr<const ToolDefinition> definitionShared,
                                                         jsonrpc::JsonValue arguments,
                                                         ToolTaskLaunch launch) -> jsonrpc::Response
{
  if (!core.taskReceiver_ || !definitionShared)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), requestId);
  }

  util::TaskCreateOptions createOptions;
  createOptions.ttl = launch.options.ttlMs.has_value() ? launch.options.ttlMs : core.configuration_.defaultTaskTtl;
  createOptions.pollInterval = launch.options.pollIntervalMs;
  createOptions.statusMessage = launch.options.statusMessage;
  // The task is durably created before the CreateTaskResult is returned
  // (tasks.md "Task Creation").
  util::CreateTaskResult createTaskResult;
  try
  {
    createTaskResult = core.taskReceiver_->createTask(context, std::move(createOptions));
  }
  catch (const std::exception &error)
  {
    return detail::makeInvalidParamsResponse(requestId, std::string("Task creation rejected: ") + error.what());
  }

  // The task exists from here on: if its worker does not start, the task is
  // ended and its cancellation entry released.
  const std::string &taskId = createTaskResult.task.taskId;
  bool spawned = false;
  try
  {
    core.taskReceiver_->trackCancellation(taskId);

    std::string workerTaskId = taskId;
    std::string workerToolName = toolName;
    jsonrpc::RequestContext backgroundContext = context;
    const std::shared_ptr<util::TaskReceiver> taskReceiver = core.taskReceiver_;
    const std::shared_ptr<TaskWorkerState> workersState = core.taskWorkers_;
    spawned = core.startTaskWorker(
      taskId,
      context,
      [taskId = std::move(workerTaskId),
       toolName = std::move(workerToolName),
       definitionShared = std::move(definitionShared),
       arguments = std::move(arguments),
       backgroundContext = std::move(backgroundContext),
       taskReceiver,
       workersState,
       launch = std::move(launch)]() mutable -> void
      {
        try
        {
          ToolTaskContext taskContext(
            taskId, backgroundContext, toolName, std::move(arguments), taskReceiver, std::shared_ptr<const std::atomic<bool>>(workersState, &workersState->serverDestroyed));
          jsonrpc::Response toolResponse;
          std::optional<std::string> statusMessage;
          try
          {
            CallToolResult result = detail::invokeToolTaskWork(launch.work, taskContext);
            result.task.reset();
            if (result.inputRequired.has_value())
            {
              throw ToolCallError(jsonrpc::makeInternalError(std::nullopt, "Task work returned input_required; use ToolTaskContext::requestInput"));
            }
            toolResponse = detail::makeToolCallResponse(backgroundContext, jsonrpc::RequestId {std::string("task-") + taskId}, toolName, *definitionShared, std::move(result));
            // The inlined result is the 2026-07-28 CallToolResult (tasks.md
            // "CompletedTask": the original request's result structure), whose
            // resultType is required; a direct response gets it on the way out.
            if (auto *success = std::get_if<jsonrpc::SuccessResponse>(&toolResponse); success != nullptr && !success->result.contains(mcp::sdk::kResultTypeKey))
            {
              success->result[mcp::sdk::kResultTypeKey] = std::string(mcp::sdk::kResultTypeComplete);
            }
          }
          catch (const ToolCallError &error)
          {
            // A JSON-RPC error fails the task; failed SHOULD carry a
            // statusMessage (tasks.md "Task Execution Errors").
            statusMessage = error.statusMessage().value_or(error.error().message);
            toolResponse = jsonrpc::makeErrorResponse(error.error(), jsonrpc::RequestId {std::string("task-") + taskId});
          }

          if (std::holds_alternative<jsonrpc::ErrorResponse>(toolResponse) && !statusMessage.has_value())
          {
            statusMessage = std::get<jsonrpc::ErrorResponse>(toolResponse).error.message;
          }

          // `completed` covers every result, `isError: true` included;
          // an ErrorResponse moves the task to `failed`. A task that
          // was cancelled meanwhile stays cancelled. Skip writing after
          // worker self-destruction already ran ~Server().
          if (!workersState->serverDestroyed.load(std::memory_order_acquire))
          {
            static_cast<void>(taskReceiver->completeTaskWithResponse(backgroundContext, taskId, toolResponse, util::TaskStatus::kCompleted, std::move(statusMessage)));
          }
        }
        catch (...)
        {
          workersState->reportCurrentException("ServerToolTask");
        }
        taskReceiver->releaseCancellation(taskId);
      });
  }
  catch (...)
  {
    sdk::reportCurrentException(core.configuration_.sessionOptions.errorReporter, "Server::launchToolTask(task worker)");
    TaskWorkerState::endUnstartedTask(*core.taskReceiver_, core.configuration_.taskStore, context, taskId, TaskWorkerState::UnstartedTask::kWorkerNotStarted);
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string(TaskWorkerState::kWorkerNotStartedMessage)), requestId);
  }
  if (!spawned)
  {
    TaskWorkerState::endUnstartedTask(*core.taskReceiver_, core.configuration_.taskStore, context, taskId, TaskWorkerState::UnstartedTask::kServerStopping);
  }

  jsonrpc::SuccessResponse response;
  response.id = requestId;
  response.result = util::createTaskResultToJsonModern(createTaskResult);
  return response;
}

auto Server::Core::launchToolTask(const jsonrpc::RequestContext &context,
                                  const jsonrpc::RequestId &requestId,
                                  const std::string &toolName,
                                  const ToolDefinition &definition,
                                  jsonrpc::JsonValue arguments,
                                  ToolTaskLaunch launch) -> jsonrpc::Response
{
  return TaskWorkerState::launchModernToolTask(*this, context, requestId, toolName, std::make_shared<const ToolDefinition>(definition), std::move(arguments), std::move(launch));
}

auto Server::Core::handleTasksGetRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!taskReceiver_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), request.id);
  }

  // TasksExtension: 2026-07-28 peers use the extension's detailed task
  // polling response; legacy peers keep the 2025-11-25 wire shape.
  if (context.protocolVersion == mcp::sdk::kProtocolVersion20260728)
  {
    return taskReceiver_->handleTasksGetRequestModern(context, request);
  }

  return taskReceiver_->handleTasksGetRequest(context, request);
}

auto Server::Core::handleTasksResultRequestAsync(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
{
  if (!taskReceiver_)
  {
    static_cast<void>(responder.respond(jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), request.id)));
    return;
  }

  // The completion outlives this call and fires from the task store, so it
  // captures the decoration data it needs instead of `this`: a task store or
  // runtime that outlives the server still answers a pending tasks/result.
  const auto serverInfo = configuration_.serverInfo;
  const auto sharedResponder = std::make_shared<jsonrpc::Responder>(std::move(responder));
  auto completion = ::mcp::detail::Completion<jsonrpc::Response>(
    runtime_->handlerExecutor(),
    [serverInfo, request, sharedResponder](::mcp::detail::Completion<jsonrpc::Response>::Result result) -> void
    {
      if (std::holds_alternative<::mcp::detail::Completion<jsonrpc::Response>::Error>(result))
      {
        static_cast<void>(
          (*sharedResponder).respond(jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "The task result was dropped before it could be delivered"), request.id)));
        return;
      }
      jsonrpc::Response response = std::move(std::get<jsonrpc::Response>(result));
      if (detail::isModernRequest(request.params))
      {
        detail::decorateModernResponse(response, serverInfo);
      }
      static_cast<void>((*sharedResponder).respond(std::move(response)));
    });

  taskReceiver_->handleTasksResultRequestAsync(context, request, std::move(completion));
}

auto Server::Core::handleTasksListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!taskReceiver_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), request.id);
  }

  return taskReceiver_->handleTasksListRequest(context, request);
}

auto Server::Core::handleTasksUpdateRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!taskReceiver_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), request.id);
  }

  // TasksExtension: `tasks/update` exists only in the 2026-07-28 extension.
  // Legacy peers never register this method; guard anyway so a stray legacy
  // caller sees Method Not Found rather than a modern-shaped response.
  if (context.protocolVersion != mcp::sdk::kProtocolVersion20260728)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "tasks/update is not supported by this server"), request.id);
  }

  return taskReceiver_->handleTasksUpdateRequest(context, request);
}

auto Server::Core::handleTasksCancelRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!taskReceiver_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), request.id);
  }

  // TasksExtension: 2026-07-28 peers receive the ack-only cancellation
  // response; legacy peers keep the task-state response.
  if (context.protocolVersion == mcp::sdk::kProtocolVersion20260728)
  {
    return taskReceiver_->handleTasksCancelRequestModern(context, request);
  }

  return taskReceiver_->handleTasksCancelRequest(context, request);
}

}  // namespace mcp::server
