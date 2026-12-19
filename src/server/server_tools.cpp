#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/server/server.hpp"

#include "mcp/ext/client_extensions.hpp"
#include "mcp/ext/extension_registry.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/lifecycle/session.hpp"
#include "mcp/mrtr/codec.hpp"
#include "mcp/mrtr/core_types.hpp"
#include "mcp/schema/format_diagnostics.hpp"
#include "mcp/schema/tool_schema_kind.hpp"
#include "mcp/schema/validation_result.hpp"
#include "mcp/schema/validator.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/server/cache_control.hpp"
#include "mcp/server/call_tool_result.hpp"
#include "mcp/server/detail/helpers.hpp"
#include "mcp/server/detail/list_handler_helpers.hpp"
#include "mcp/server/list_endpoint.hpp"
#include "mcp/server/registered_tool.hpp"
#include "mcp/server/server_configuration.hpp"
#include "mcp/server/subscription_registry.hpp"
#include "mcp/server/tool_call_context.hpp"
#include "mcp/server/tool_call_error.hpp"
#include "mcp/server/tool_definition.hpp"
#include "mcp/server/tool_handler.hpp"
#include "mcp/server/tool_task_context.hpp"
#include "mcp/server/tool_task_launch.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/request_header_validation.hpp"
#include "mcp/util/create_task_result.hpp"
#include "mcp/util/task_augmentation_request.hpp"
#include "mcp/util/task_receiver.hpp"
#include "mcp/util/task_status.hpp"
#include "server/server_internal.hpp"

namespace mcp::server
{

auto Server::Core::registerTool(ToolDefinition definition, ToolHandler handler) -> void
{
  if (handler == nullptr)
  {
    throw std::invalid_argument("Tool handler must not be null");
  }

  if (definition.name.empty())
  {
    throw std::invalid_argument("Tool name must not be empty");
  }

  if (!definition.inputSchema.is_object())
  {
    throw std::invalid_argument("Tool input schema must be a JSON object");
  }

  // Registration validates under the modern (2026-07-28) rules, which accept
  // every schema the legacy (2025-11-25) rules accepted plus arbitrary
  // 2020-12 keywords/boolean subschemas. Era-specific strictness (the legacy
  // object-root gate) is enforced per request at tool-call time.
  schema::SchemaValidationOptions schemaOptions;
  schemaOptions.mode = schema::ToolSchemaMode::kModern;

  const schema::ValidationResult inputSchemaValidation = detail::mcpSchemaValidator().validateToolSchema(definition.inputSchema, schema::ToolSchemaKind::kInput, schemaOptions);
  if (!inputSchemaValidation.valid)
  {
    throw std::invalid_argument("Tool input schema is invalid: " + schema::formatDiagnostics(inputSchemaValidation));
  }

  if (definition.outputSchema.has_value())
  {
    const schema::ValidationResult outputSchemaValidation =
      detail::mcpSchemaValidator().validateToolSchema(*definition.outputSchema, schema::ToolSchemaKind::kOutput, schemaOptions);
    if (!outputSchemaValidation.valid)
    {
      throw std::invalid_argument("Tool output schema is invalid: " + schema::formatDiagnostics(outputSchemaValidation));
    }
  }

  {
    const std::scoped_lock lock(toolsMutex_);
    detail::throwIfDuplicateExists(tools_, definition.name, [](const RegisteredTool &registeredTool) -> std::string_view { return registeredTool.definition.name; }, "Tool");
    auto sharedDefinition = std::make_shared<const ToolDefinition>(definition);
    tools_.reserve(tools_.size() + 1);
    if (taskWorkers_)
    {
      taskWorkers_->toolDefinitions.insert_or_assign(sharedDefinition->name, std::move(sharedDefinition));
    }
    tools_.push_back(RegisteredTool {std::move(definition), std::move(handler)});
  }

  try
  {
    static_cast<void>(notifyToolsListChanged());
  }
  catch (...)
  {
    sdk::reportCurrentException(configuration_.sessionOptions.errorReporter, "Server::registerTool(notify)");
  }
}

auto Server::Core::unregisterTool(std::string_view name) -> bool
{
  bool removed = false;
  // Declared before the lock: the handler of the removed tool is destroyed
  // after the lock is released.
  ToolHandler removedHandler;

  {
    const std::scoped_lock lock(toolsMutex_);
    const auto iter = std::find_if(tools_.begin(), tools_.end(), [name](const RegisteredTool &registeredTool) -> bool { return registeredTool.definition.name == name; });

    if (iter != tools_.end())
    {
      if (taskWorkers_)
      {
        if (const auto defIt = taskWorkers_->toolDefinitions.find(iter->definition.name); defIt != taskWorkers_->toolDefinitions.end())
        {
          std::shared_ptr<const ToolDefinition> retired = std::move(defIt->second);
          taskWorkers_->toolDefinitions.erase(defIt);
          try
          {
            while (taskWorkers_->retiredToolDefinitions.size() >= TaskWorkerState::kMaxRetiredToolDefinitions)
            {
              taskWorkers_->retiredToolDefinitions.pop_front();
            }
            taskWorkers_->retiredToolDefinitions.push_back(std::move(retired));
          }
          catch (...)
          {
            // Best-effort retention under OOM; unregisterTool must not fail.
          }
        }
      }
      std::swap(removedHandler, iter->handler);
      tools_.erase(iter);
      removed = true;
    }
  }

  if (removed)
  {
    try
    {
      static_cast<void>(notifyToolsListChanged());
    }
    catch (...)
    {
      sdk::reportCurrentException(configuration_.sessionOptions.errorReporter, "Server::unregisterTool(notify)");
    }
  }

  return removed;
}

static auto toHeaderList(const jsonrpc::RequestContext &context) -> transport::http::HeaderList
{
  transport::http::HeaderList headers;
  headers.reserve(context.transportHeaders.size());
  for (const auto &[name, value] : context.transportHeaders)
  {
    headers.push_back(transport::http::Header {name, value});
  }
  return headers;
}

auto Server::Core::validateToolParameterHeaders(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) const -> std::optional<std::string>
{
  if (request.method != "tools/call" || context.transportHeaders.empty() || !request.params.has_value() || !request.params->is_object())
  {
    return std::nullopt;
  }

  const jsonrpc::JsonValue &params = *request.params;
  if (!params.contains("name") || !params["name"].is_string())
  {
    return std::nullopt;
  }

  const std::string toolName = params["name"].as<std::string>();
  jsonrpc::JsonValue inputSchema;
  {
    const std::scoped_lock lock(toolsMutex_);
    const auto toolIter =
      std::find_if(tools_.begin(), tools_.end(), [&toolName](const RegisteredTool &registeredTool) -> bool { return registeredTool.definition.name == toolName; });
    if (toolIter == tools_.end())
    {
      return std::nullopt;
    }
    inputSchema = toolIter->definition.inputSchema;
  }

  jsonrpc::JsonValue arguments = jsonrpc::JsonValue::object();
  if (params.contains("arguments") && params["arguments"].is_object())
  {
    arguments = params["arguments"];
  }

  const std::vector<std::string> violations = transport::http::validateMcpParamHeadersAgainstBody(toHeaderList(context), inputSchema, arguments);
  if (violations.empty())
  {
    return std::nullopt;
  }
  return violations.front();
}

auto Server::Core::validateRequestHeaders(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) const -> std::optional<std::string>
{
  if (context.transportHeaders.empty())
  {
    return std::nullopt;
  }

  if (std::optional<std::string> violation = validateToolParameterHeaders(context, request); violation.has_value())
  {
    return violation;
  }

  // F1-04: extension methods with a registered Mcp-Name mapping. A method of
  // a disabled extension is left to the -32601 gate.
  const std::optional<std::string> extensionId = extensionRegistry_.extensionForMethod(request.method);
  if (!extensionId.has_value() || !isExtensionEnabled(*extensionId))
  {
    return std::nullopt;
  }

  const std::optional<std::string> paramsField = extensionRegistry_.mcpNameField(request.method);
  if (!paramsField.has_value())
  {
    return std::nullopt;
  }

  // The header mirrors a string member of params. Like an absent
  // `Mcp-Param-*` value (streamable-http.md "Parameter not in arguments:
  // Server MUST NOT expect the header"), a request without that member is
  // not required to carry it: the handler answers the malformed params.
  // A header that is sent must still match.
  const bool bodyHasValue = request.params.has_value() && request.params->is_object() && request.params->contains(*paramsField) && (*request.params)[*paramsField].is_string();
  const transport::http::HeaderList headers = toHeaderList(context);
  if (!bodyHasValue && !transport::http::getHeader(headers, transport::http::kHeaderMcpName).has_value())
  {
    return std::nullopt;
  }

  const std::string bodyValue = bodyHasValue ? (*request.params)[*paramsField].as<std::string>() : std::string();
  return transport::http::validateMcpNameHeader(headers, request.method, bodyValue);
}

auto Server::Core::toolDefinitions() const -> std::vector<ToolDefinition>
{
  const std::scoped_lock lock(toolsMutex_);
  std::vector<ToolDefinition> definitions;
  definitions.reserve(tools_.size());
  for (const auto &registeredTool : tools_)
  {
    definitions.push_back(registeredTool.definition);
  }
  return definitions;
}

auto Server::Core::notifyToolsListChanged(const jsonrpc::RequestContext &context) -> bool
{
  // Subscriptions: deliver to modern subscriptions/listen streams that opted
  // in, independent of the legacy per-session path below.
  if (subscriptionRegistry_)
  {
    static_cast<void>(subscriptionRegistry_->notifyToolsListChanged());
  }

  if (!configuration_.capabilities.tools().has_value() || !configuration_.capabilities.tools()->listChanged)
  {
    return false;
  }

  if (!session_->canSendNotification(detail::kToolsListChangedNotificationMethod))
  {
    return false;
  }

  jsonrpc::Notification notification;
  notification.method = std::string(detail::kToolsListChangedNotificationMethod);
  notification.params = jsonrpc::JsonValue::object();
  sendNotification(context, std::move(notification));
  return true;
}

auto Server::Core::shouldSortToolsByName(const jsonrpc::RequestContext &context) const -> bool
{
  if (configuration_.toolListOrdering.has_value())
  {
    return *configuration_.toolListOrdering == ToolListOrdering::kByName;
  }
  // Deterministic tools/list ordering is the modern default; legacy mode
  // preserves registration order unless explicitly configured.
  return isModernRequestContext(context);
}

auto Server::Core::handleToolsListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  std::optional<jsonrpc::Response> errorResponse;

  const auto cursor = detail::parseCursorFromParams(request, ListEndpoint::kTools, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  std::vector<ToolDefinition> toolDefinitions;
  {
    const std::scoped_lock lock(toolsMutex_);
    toolDefinitions.reserve(tools_.size());
    for (const auto &registeredTool : tools_)
    {
      toolDefinitions.push_back(registeredTool.definition);
    }
  }

  // Deterministic tool ordering must be applied before pagination so pages
  // are stable across requests. Modern mode sorts by name by default;
  // ServerConfiguration::toolListOrdering overrides (either direction).
  if (shouldSortToolsByName(context))
  {
    std::sort(toolDefinitions.begin(), toolDefinitions.end(), [](const ToolDefinition &left, const ToolDefinition &right) -> bool { return left.name < right.name; });
  }

  const auto window = detail::applyPagination(ListEndpoint::kTools, cursor, toolDefinitions.size(), detail::kToolsPageSize, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  // `execution` (2025-11-25 taskSupport) is not part of the 2026-07-28 Tool
  // schema: task creation is server-directed there.
  const bool emitExecution = !isModernRequestContext(context);
  return detail::buildListResponse(
    request.id,
    toolDefinitions,
    window,
    [emitExecution](const ToolDefinition &def) -> jsonrpc::JsonValue
    {
      jsonrpc::JsonValue toolJson = jsonrpc::JsonValue::object();
      toolJson["name"] = def.name;
      if (def.title.has_value())
      {
        toolJson["title"] = *def.title;
      }
      if (def.description.has_value())
      {
        toolJson["description"] = *def.description;
      }
      if (def.icons.has_value())
      {
        toolJson["icons"] = *def.icons;
      }
      toolJson["inputSchema"] = def.inputSchema;
      if (def.outputSchema.has_value())
      {
        toolJson["outputSchema"] = *def.outputSchema;
      }
      if (def.annotations.has_value())
      {
        toolJson["annotations"] = *def.annotations;
      }
      if (emitExecution && def.execution.has_value())
      {
        toolJson["execution"] = *def.execution;
      }
      if (def.metadata.has_value())
      {
        toolJson["_meta"] = *def.metadata;
      }
      return toolJson;
    },
    "tools",
    cacheControlFor(context, configuration_.toolsListCacheControl));
}

/// Runs a tool handler as task work (static `execution.taskSupport` policy).
/// Multi round-trip input the handler asks for is bridged into the task's
/// `inputRequests`. A key is never reused within a task, so keys of later
/// rounds get a `<round>:` prefix, lengthened by `:` until no prefixed key
/// equals one issued before (a handler key may itself contain `:`).
static auto runToolHandlerInTask(const ToolHandler &handler, ToolTaskContext &task) -> CallToolResult
{
  std::optional<mrtr::InputResponses> inputResponses;
  std::optional<mrtr::RequestState> requestState;
  std::set<std::string> issuedKeys;
  for (std::size_t round = 0; round < mrtr::kMrtrMaxRoundTrips; ++round)
  {
    ToolCallContext callContext;
    callContext.requestContext = task.requestContext();
    callContext.toolName = task.toolName();
    callContext.arguments = task.arguments();
    callContext.inputResponses = std::move(inputResponses);
    callContext.requestState = std::move(requestState);
    CallToolResult result = handler(callContext);
    inputResponses.reset();
    requestState.reset();

    if (result.task.has_value())
    {
      // Already inside a task: run the requested work here.
      const ToolTaskLaunch launch = std::move(*result.task);
      return launch.work ? launch.work(task) : CallToolResult::errorText("Tool execution failed: the task has no work");
    }

    if (!result.inputRequired.has_value())
    {
      return result;
    }

    requestState = std::move(result.inputRequired->requestState);
    if (!result.inputRequired->inputRequests.has_value())
    {
      continue;
    }

    std::string keyPrefix = round == 0 ? std::string() : std::to_string(round) + ":";
    const mrtr::InputRequests &roundRequests = *result.inputRequired->inputRequests;
    while (std::any_of(roundRequests.begin(), roundRequests.end(), [&issuedKeys, &keyPrefix](const auto &entry) -> bool { return issuedKeys.count(keyPrefix + entry.first) > 0; }))
    {
      keyPrefix += ':';
    }

    mrtr::InputRequests taskRequests;
    for (auto &[key, value] : *result.inputRequired->inputRequests)
    {
      issuedKeys.insert(keyPrefix + key);
      taskRequests.emplace(keyPrefix + key, std::move(value));
    }

    std::optional<mrtr::InputResponses> answered = task.requestInput(std::move(taskRequests));
    if (!answered.has_value())
    {
      return CallToolResult::errorText("The task ended before the client answered its input requests");
    }

    inputResponses.emplace();
    for (auto &[key, value] : *answered)
    {
      if (key.compare(0, keyPrefix.size(), keyPrefix) == 0)
      {
        inputResponses->emplace(key.substr(keyPrefix.size()), std::move(value));
      }
    }
  }

  throw ToolCallError(jsonrpc::makeInternalError(std::nullopt, "Tool exceeded the multi round-trip limit inside a task"));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto Server::Core::handleToolsCallRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request)
  -> jsonrpc::Response  // NOLINT(readability-function-cognitive-complexity)
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return detail::makeInvalidParamsResponse(request.id, "tools/call requires params object");
  }

  const jsonrpc::JsonValue &params = *request.params;
  if (!params.contains("name") || !params["name"].is_string())
  {
    return detail::makeInvalidParamsResponse(request.id, "tools/call requires string params.name");
  }

  const std::string toolName = params["name"].as<std::string>();
  jsonrpc::JsonValue arguments = jsonrpc::JsonValue::object();
  if (params.contains("arguments"))
  {
    if (!params["arguments"].is_object())
    {
      return detail::makeInvalidParamsResponse(request.id, "tools/call requires params.arguments to be an object when provided");
    }

    arguments = params["arguments"];
  }

  std::shared_ptr<const ToolDefinition> definition;
  ToolHandler handler;
  {
    const std::scoped_lock lock(toolsMutex_);
    const auto toolIter =
      std::find_if(tools_.begin(), tools_.end(), [&toolName](const RegisteredTool &registeredTool) -> bool { return registeredTool.definition.name == toolName; });
    if (toolIter == tools_.end())
    {
      return detail::makeInvalidParamsResponse(request.id, "Unknown tool: " + toolName);
    }

    if (taskWorkers_)
    {
      if (const auto defIt = taskWorkers_->toolDefinitions.find(toolName); defIt != taskWorkers_->toolDefinitions.end())
      {
        definition = defIt->second;
      }
    }
    if (!definition)
    {
      definition = std::make_shared<const ToolDefinition>(toolIter->definition);
    }
    handler = toolIter->handler;
  }

  // Modern (2026-07-28+) multi round-trip retries carry inputResponses /
  // requestState at the top level of params; validate their shape once so
  // malformed retries fail deterministically with -32602.
  std::optional<mcp::mrtr::InputResponses> retryInputResponses;
  std::optional<mcp::mrtr::RequestState> retryRequestState;
  if (detail::isModernRequest(request.params))
  {
    mcp::mrtr::InputResponses parsedResponses;
    std::optional<mcp::mrtr::RequestState> parsedState;
    std::string retryError;
    if (!mcp::mrtr::extractRetryInputs(params, parsedResponses, parsedState, &retryError))
    {
      return detail::makeInvalidParamsResponse(request.id, "tools/call has invalid MRTR retry inputs: " + retryError);
    }
    if (!parsedResponses.empty())
    {
      retryInputResponses = std::move(parsedResponses);
    }
    if (parsedState.has_value())
    {
      retryRequestState = std::move(parsedState);
    }
  }

  if (definition == nullptr || handler == nullptr)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Tool registration is incomplete"), request.id);
  }

  // TasksExtension (2026-07-28): task creation is server-directed and
  // decided per request. A request may be answered with a task when the
  // server enabled io.modelcontextprotocol/tasks and this request's `_meta`
  // declares it; the removed legacy `params.task` opt-in is never consulted.
  if (context.protocolVersion == mcp::sdk::kProtocolVersion20260728)
  {
    const bool tasksEnabled = isExtensionEnabled(mcp::sdk::kExtensionTasksId);
    const bool clientDeclaredExtension = ext::clientDeclaresExtension(context, mcp::sdk::kExtensionTasksId);
    const bool taskCreationAllowed = tasksEnabled && clientDeclaredExtension;
    const detail::ToolTaskSupport taskPolicy = tasksEnabled ? detail::parseToolTaskSupport(*definition) : detail::ToolTaskSupport::kForbidden;
    if (taskPolicy == detail::ToolTaskSupport::kRequired && !clientDeclaredExtension)
    {
      return jsonrpc::makeErrorResponse(util::makeMissingTaskExtensionCapabilityError(), request.id);
    }

    // Static tool policy (`execution.taskSupport`): every declaring request
    // becomes a task and the handler runs inside it. A multi round-trip
    // retry continues its synchronous exchange instead.
    const bool retry = retryInputResponses.has_value() || retryRequestState.has_value();
    if (taskCreationAllowed && !retry && (taskPolicy == detail::ToolTaskSupport::kRequired || taskPolicy == detail::ToolTaskSupport::kOptional))
    {
      // Arguments are validated before the task exists, exactly as on the
      // synchronous path (tools.md "Validate all tool inputs").
      if (std::optional<jsonrpc::Response> invalidArguments = detail::validateToolArguments(context, request.id, toolName, *definition, arguments); invalidArguments.has_value())
      {
        return std::move(*invalidArguments);
      }

      ToolTaskLaunch launch;
      launch.work = [handler](ToolTaskContext &task) -> CallToolResult { return runToolHandlerInTask(handler, task); };
      launch.options.ttlMs = configuration_.defaultTaskTtl;
      return TaskWorkerState::launchModernToolTask(*this, context, request.id, toolName, std::move(definition), std::move(arguments), std::move(launch));
    }

    // Handler-directed: the handler may answer this request with a task
    // (CallToolResult::runAsTask), after resolving any multi round-trip
    // input synchronously.
    std::optional<ToolTaskLaunch> launch;
    jsonrpc::Response response = detail::executeToolCall(
      context, request.id, toolName, *definition, handler, arguments, std::move(retryInputResponses), std::move(retryRequestState), taskCreationAllowed ? &launch : nullptr);
    if (launch.has_value())
    {
      response = jsonrpc::SuccessResponse {};
      return TaskWorkerState::launchModernToolTask(*this, context, request.id, toolName, std::move(definition), std::move(arguments), std::move(*launch));
    }
    return response;
  }

  // Legacy peers keep the 2025-11-25 `tasks.requests.tools.call` gate.
  const bool taskCapabilityEnabled = configuration_.capabilities.tasks().has_value() && configuration_.capabilities.tasks()->toolsCall;
  if (!taskCapabilityEnabled)
  {
    return detail::executeToolCall(context, request.id, toolName, *definition, handler, std::move(arguments), std::move(retryInputResponses), std::move(retryRequestState));
  }

  std::string taskParseError;
  const util::TaskAugmentationRequest taskAugmentation = util::parseTaskAugmentation(request.params, &taskParseError);
  if (!taskParseError.empty())
  {
    return detail::makeInvalidParamsResponse(request.id, taskParseError);
  }

  const detail::ToolTaskSupport toolTaskSupport = detail::parseToolTaskSupport(*definition);
  if (!taskAugmentation.requested && toolTaskSupport == detail::ToolTaskSupport::kRequired)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "Task augmentation required for this tool"), request.id);
  }

  if (taskAugmentation.requested && toolTaskSupport == detail::ToolTaskSupport::kForbidden)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "Task augmentation is not supported for this tool"), request.id);
  }

  if (!taskAugmentation.requested)
  {
    return detail::executeToolCall(context, request.id, toolName, *definition, handler, std::move(arguments), std::move(retryInputResponses), std::move(retryRequestState));
  }

  if (!taskReceiver_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), request.id);
  }

  util::CreateTaskResult createTaskResult;
  try
  {
    createTaskResult = taskReceiver_->createTask(context, taskAugmentation, std::string("The operation is now in progress."));
  }
  catch (const std::exception &error)
  {
    return detail::makeInvalidParamsResponse(request.id, std::string("Task creation rejected: ") + error.what());
  }

  // The task exists from here on: if its worker does not start, the task is
  // ended and its cancellation entry released.
  const std::string &createdTaskId = createTaskResult.task.taskId;
  bool spawned = false;
  try
  {
    taskReceiver_->trackCancellation(createdTaskId);
    ToolHandler handlerCopy = handler;
    jsonrpc::JsonValue argumentsCopy = std::move(arguments);
    jsonrpc::RequestContext backgroundContext = context;
    const std::shared_ptr<util::TaskReceiver> taskReceiver = taskReceiver_;
    const std::shared_ptr<TaskWorkerState> workersState = taskWorkers_;
    spawned = startTaskWorker(
      createdTaskId,
      context,
      [taskId = createdTaskId,
       toolName,
       definition = std::move(definition),
       handlerCopy = std::move(handlerCopy),
       argumentsCopy = std::move(argumentsCopy),
       backgroundContext = std::move(backgroundContext),
       taskReceiver,
       workersState]() mutable -> void
      {
        try
        {
          const jsonrpc::Response toolResponse = detail::executeToolCall(
            backgroundContext, jsonrpc::RequestId {std::string("task-") + taskId}, toolName, *definition, handlerCopy, std::move(argumentsCopy), std::nullopt, std::nullopt);

          if (!workersState->serverDestroyed.load(std::memory_order_acquire))
          {
            util::TaskStatus successStatus = util::TaskStatus::kCompleted;
            if (std::holds_alternative<jsonrpc::SuccessResponse>(toolResponse))
            {
              const auto &success = std::get<jsonrpc::SuccessResponse>(toolResponse);
              if (success.result.contains("isError") && success.result["isError"].is_bool() && success.result["isError"].as<bool>())
              {
                successStatus = util::TaskStatus::kFailed;
              }
            }

            static_cast<void>(taskReceiver->completeTaskWithResponse(backgroundContext, taskId, toolResponse, successStatus));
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
    reportCurrentException(configuration_.sessionOptions.errorReporter, "Server::tools/call(task worker)");
    TaskWorkerState::endUnstartedTask(*taskReceiver_, configuration_.taskStore, context, createdTaskId, TaskWorkerState::UnstartedTask::kWorkerNotStarted);
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string(TaskWorkerState::kWorkerNotStartedMessage)), request.id);
  }
  if (!spawned)
  {
    TaskWorkerState::endUnstartedTask(*taskReceiver_, configuration_.taskStore, context, createdTaskId, TaskWorkerState::UnstartedTask::kServerStopping);
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = util::createTaskResultToJson(createTaskResult);
  return response;
}

}  // namespace mcp::server
