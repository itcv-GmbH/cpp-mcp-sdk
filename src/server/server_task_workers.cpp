#include <atomic>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/server/server.hpp"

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

auto Server::Core::joinTaskWorkersOnStop() -> void
{
  const std::shared_ptr<TaskWorkerState> state = taskWorkers_;
  const std::thread::id currentThreadId = std::this_thread::get_id();

  bool calledFromWorker = false;
  std::vector<std::pair<jsonrpc::RequestContext, std::string>> selfCancelTargets;
  {
    const std::scoped_lock lock(state->mutex);
    state->stopping = true;
    calledFromWorker = state->isWorkerThreadLocked(currentThreadId);
    if (calledFromWorker)
    {
      state->collectCancelTargetsLocked(selfCancelTargets);
    }
  }

  if (calledFromWorker)
  {
    // Never join from inside a task worker (avoids both self-deadlock and
    // mutual deadlock between two workers calling stop() concurrently).
    cancelTaskWorkerTargets(selfCancelTargets);
    return;
  }

  while (true)
  {
    std::vector<std::shared_ptr<TaskWorkerState::Entry>> workersToStop;
    std::vector<std::pair<jsonrpc::RequestContext, std::string>> cancelTargets;
    std::vector<std::thread::id> joinedIds;
    {
      std::unique_lock<std::mutex> lock(state->mutex);
      state->stopping = true;
      state->extractStopBatchLocked(workersToStop, cancelTargets, joinedIds);
      if (workersToStop.empty())
      {
        if (state->joiningThreadIds.empty())
        {
          break;
        }
        state->joinCv.wait(lock, [&state]() -> bool { return state->joiningThreadIds.empty(); });
        continue;
      }
    }

    struct BatchJoinGuard
    {
      TaskWorkerState *state = nullptr;
      std::vector<std::shared_ptr<TaskWorkerState::Entry>> *workersToStop = nullptr;
      std::vector<std::thread::id> *joinedIds = nullptr;
      const ErrorReporter *errorReporter = nullptr;

      BatchJoinGuard(TaskWorkerState *stateIn,
                     std::vector<std::shared_ptr<TaskWorkerState::Entry>> *workersIn,
                     std::vector<std::thread::id> *joinedIdsIn,
                     const ErrorReporter *errorReporterIn) noexcept
        : state(stateIn)
        , workersToStop(workersIn)
        , joinedIds(joinedIdsIn)
        , errorReporter(errorReporterIn)
      {
      }
      BatchJoinGuard(const BatchJoinGuard &) = delete;
      auto operator=(const BatchJoinGuard &) -> BatchJoinGuard & = delete;
      BatchJoinGuard(BatchJoinGuard &&) = delete;
      auto operator=(BatchJoinGuard &&) -> BatchJoinGuard & = delete;

      ~BatchJoinGuard() noexcept
      {
        for (const std::shared_ptr<TaskWorkerState::Entry> &entry : *workersToStop)
        {
          if (entry && entry->thread.joinable())
          {
            try
            {
              entry->thread.join();
            }
            catch (...)
            {
              reportCurrentException(*errorReporter, "Server::stop(join)");
            }
          }
        }
        if (!joinedIds->empty())
        {
          const std::scoped_lock lock(state->mutex);
          state->clearJoinedIdsLocked(*joinedIds);
        }
      }
    };
    const BatchJoinGuard batchGuard(state.get(), &workersToStop, &joinedIds, &configuration_.sessionOptions.errorReporter);

    cancelTaskWorkerTargets(cancelTargets);
  }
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
    spawned = TaskWorkerState::spawn(
      core.taskWorkers_,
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

auto Server::Core::handleTasksResultRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!taskReceiver_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), request.id);
  }

  return taskReceiver_->handleTasksResultRequest(context, request);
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
