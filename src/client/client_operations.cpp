// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "client/client_core.hpp"
#include "client/client_internal.hpp"
#include "client/client_result_parsing.hpp"
#include "mcp/client/client_subscription.hpp"
#include "mcp/client/detail/cache_eligibility.hpp"
#include "mcp/client/list_prompts_result.hpp"
#include "mcp/client/list_resource_templates_result.hpp"
#include "mcp/client/list_resources_result.hpp"
#include "mcp/client/list_tools_result.hpp"
#include "mcp/client/read_resource_result.hpp"
#include "mcp/client/task_handle.hpp"
#include "mcp/client/task_wait_options.hpp"
#include "mcp/client/tool_call_outcome.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/lifecycle/session/capability_error.hpp"
#include "mcp/lifecycle/session/request_options.hpp"
#include "mcp/mrtr/core_types.hpp"
#include "mcp/mrtr/input_required_result.hpp"
#include "mcp/mrtr/round.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/server/call_tool_result.hpp"
#include "mcp/server/prompt_get_result.hpp"
#include "mcp/server/subscription.hpp"
#include "mcp/util/task.hpp"
#include "mcp/util/task_status.hpp"

namespace mcp::client
{
using detail::applyResultMetadata;
using detail::ensureValidResultSchema;
using detail::ensureValidTaskResultSchema;
using detail::extractModernResultFields;
using detail::filterToolsWithInvalidHeaderAnnotations;
using detail::ModernResultFields;
using detail::parseListPromptsPage;
using detail::parseListResourcesPage;
using detail::parseListResourceTemplatesPage;
using detail::parseListToolsPage;
using detail::parsePromptMessage;
using detail::parseReadResourcePage;
using detail::responseToResultOrThrow;

static auto ensureServerCapabilityAvailable(const std::optional<lifecycle::session::ServerCapabilities> &negotiatedCapabilities,
                                            std::string_view capabilityName,
                                            std::string_view method) -> void
{
  if (!negotiatedCapabilities.has_value())
  {
    return;
  }

  if (negotiatedCapabilities->hasCapability(capabilityName))
  {
    return;
  }

  throw lifecycle::session::CapabilityError("Server capability '" + std::string(capabilityName) + "' is required for method '" + std::string(method) + "'");
}

auto Client::Core::recordToolSchemas(const ListToolsResult &result, ToolSchemaUpdateMode mode) -> void
{
  const std::scoped_lock lock(mutex_);
  if (mode == ToolSchemaUpdateMode::kReplace)
  {
    toolInputSchemas_.clear();
  }
  for (const auto &tool : result.tools)
  {
    toolInputSchemas_[tool.name] = tool.inputSchema;
  }
}

auto Client::Core::initialize(lifecycle::session::RequestOptions options) -> std::future<jsonrpc::Response>
{
  return sendRequest(std::string(kInitializeMethod), jsonrpc::JsonValue::object(), std::move(options));
}

auto Client::Core::listTools(std::optional<std::string> cursor, lifecycle::session::RequestOptions options) -> ListToolsResult  // NOLINT(performance-unnecessary-value-param)
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(negotiatedServerCapabilities(), "tools", kToolsListMethod);

  const bool modern = isStatelessActive();
  const ToolSchemaUpdateMode schemaUpdateMode = cursor.has_value() ? ToolSchemaUpdateMode::kMerge : ToolSchemaUpdateMode::kReplace;

  const std::string authContext = effectiveAuthContext(options);
  const std::string paramsKey = cursor.value_or(std::string());
  if (const auto cachedPage = resultCache_.lookup(kToolsListMethod, paramsKey, authContext))
  {
    ListToolsResult cachedResult = parseListToolsPage(cachedPage->resultJson, kToolsListMethod, modern);
    applyResultMetadata(cachedResult, cachedPage->resultJson, kToolsListMethod, modern);
    filterToolsWithInvalidHeaderAnnotations(cachedResult, modern);
    recordToolSchemas(cachedResult, schemaUpdateMode);
    return cachedResult;
  }

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  if (cursor.has_value())
  {
    params["cursor"] = *cursor;
  }
  const bool carriesMrtrState = detail::requestCarriesMrtrState(params);

  const auto authCapture = std::make_shared<SendAuthContextCapture>();
  const jsonrpc::Response response = sendRequestWithAuthCapture(std::string(kToolsListMethod), std::move(params), options, authCapture).get();
  if (cursor.has_value() && std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    // A failed cursor page indicates the cursor may be invalid: discard all
    // cached pages so the next access re-fetches the list from the beginning.
    resultCache_.invalidateMethod(kToolsListMethod);
  }

  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kToolsListMethod);
  ensureValidResultSchema(result, "ListToolsResult", kToolsListMethod);

  ListToolsResult parsedResult = parseListToolsPage(result, kToolsListMethod, modern);
  applyResultMetadata(parsedResult, result, kToolsListMethod, modern);
  filterToolsWithInvalidHeaderAnnotations(parsedResult, modern);
  recordToolSchemas(parsedResult, schemaUpdateMode);
  if (!carriesMrtrState && !detail::isInputRequiredResult(result) && canStoreResponseInCache(options, authCapture))
  {
    resultCache_.store(kToolsListMethod, paramsKey, resolveStoreAuthContext(options, authCapture), parsedResult.cacheControl, result);
  }

  return parsedResult;
}

auto Client::Core::callTool(const std::string &name, jsonrpc::JsonValue arguments, lifecycle::session::RequestOptions options) -> server::CallToolResult
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(negotiatedServerCapabilities(), "tools", kToolsCallMethod);

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["name"] = name;
  params["arguments"] = std::move(arguments);

  {
    const std::scoped_lock lock(mutex_);
    const auto schema = toolInputSchemas_.find(name);
    if (schema != toolInputSchemas_.end())
    {
      options.inputSchema = schema->second;
    }
  }

  const bool modern = isStatelessActive();
  const jsonrpc::Response response =
    modern ? runModernRound(kToolsCallMethod, std::move(params), options) : sendRequest(std::string(kToolsCallMethod), std::move(params), options).get();
  ToolCallOutcome outcome = parseToolCallResponse(response, modern);
  if (outcome.result.has_value())
  {
    return std::move(*outcome.result);
  }

  // Task-creation handle (io.modelcontextprotocol/tasks): the raw
  // CreateTaskResult is surfaced for callers of the untyped API; use
  // callToolOrTask for a TaskHandle.
  const jsonrpc::JsonValue &result = std::get<jsonrpc::SuccessResponse>(response).result;
  const ModernResultFields fields =
    extractModernResultFields(result, kToolsCallMethod, modern, [this](std::string_view type) -> bool { return isExtensionResultTypeAccepted(kToolsCallMethod, type); });
  server::CallToolResult parsedResult;
  parsedResult.resultType = fields.resultType;
  parsedResult.serverInfo = fields.serverInfo;
  parsedResult.structuredContent = result;
  return parsedResult;
}

/// Base task fields of a CreateTaskResult (validated against the ext-tasks
/// schema beforehand).
static auto taskFromCreateTaskResult(const jsonrpc::JsonValue &result) -> util::Task
{
  util::Task task;
  task.taskId = result["taskId"].as<std::string>();
  task.status = util::taskStatusFromString(result["status"].as<std::string>()).value_or(util::TaskStatus::kWorking);
  if (result.contains("statusMessage") && result["statusMessage"].is_string())
  {
    task.statusMessage = result["statusMessage"].as<std::string>();
  }
  task.createdAt = result["createdAt"].as<std::string>();
  task.lastUpdatedAt = result["lastUpdatedAt"].as<std::string>();
  if (result["ttlMs"].is_int64())
  {
    task.ttl = result["ttlMs"].as<std::int64_t>();
  }
  if (result.contains("pollIntervalMs") && result["pollIntervalMs"].is_int64())
  {
    task.pollInterval = result["pollIntervalMs"].as<std::int64_t>();
  }
  return task;
}

auto Client::Core::parseToolCallResponse(const jsonrpc::Response &response, bool modern) const -> ToolCallOutcome
{
  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kToolsCallMethod);

  const ModernResultFields fields =
    extractModernResultFields(result, kToolsCallMethod, modern, [this](std::string_view type) -> bool { return isExtensionResultTypeAccepted(kToolsCallMethod, type); });

  ToolCallOutcome outcome;
  if (fields.resultType == sdk::kResultTypeTask)
  {
    ensureValidTaskResultSchema(result, "CreateTaskResult", kToolsCallMethod);
    TaskHandle handle;
    handle.method = std::string(kToolsCallMethod);
    handle.task = taskFromCreateTaskResult(result);
    outcome.task = std::move(handle);
    return outcome;
  }

  server::CallToolResult parsedResult;
  parsedResult.resultType = fields.resultType;
  parsedResult.serverInfo = fields.serverInfo;

  if (fields.resultType != sdk::kResultTypeComplete && fields.resultType != sdk::kResultTypeInputRequired)
  {
    // An accepted extension resultType (F1-07): the raw result is surfaced
    // for the extension's parsers; there is no tool content.
    parsedResult.structuredContent = result;
    outcome.result = std::move(parsedResult);
    return outcome;
  }

  ensureValidResultSchema(result, "CallToolResult", kToolsCallMethod);
  if (!result.contains("content") || !result["content"].is_array())
  {
    throw std::runtime_error("Invalid tools/call response: content must be an array");
  }

  parsedResult.content = result["content"];

  if (result.contains("structuredContent"))
  {
    parsedResult.structuredContent = result["structuredContent"];
  }

  if (result.contains("isError") && result["isError"].is_bool())
  {
    parsedResult.isError = result["isError"].as<bool>();
  }

  if (result.contains("_meta"))
  {
    parsedResult.metadata = result["_meta"];
  }

  outcome.result = std::move(parsedResult);
  return outcome;
}

auto Client::Core::callToolOrTask(const std::string &name, jsonrpc::JsonValue arguments, lifecycle::session::RequestOptions options) -> ToolCallOutcome
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(negotiatedServerCapabilities(), "tools", kToolsCallMethod);

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["name"] = name;
  params["arguments"] = std::move(arguments);

  {
    const std::scoped_lock lock(mutex_);
    const auto schema = toolInputSchemas_.find(name);
    if (schema != toolInputSchemas_.end())
    {
      options.inputSchema = schema->second;
    }
  }

  const bool modern = isStatelessActive();
  const jsonrpc::Response response =
    modern ? runModernRound(kToolsCallMethod, std::move(params), options) : sendRequest(std::string(kToolsCallMethod), std::move(params), options).get();
  return parseToolCallResponse(response, modern);
}

// NOLINTNEXTLINE(performance-unnecessary-value-param)
auto Client::Core::listResources(std::optional<std::string> cursor, lifecycle::session::RequestOptions options) -> ListResourcesResult
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(negotiatedServerCapabilities(), "resources", kResourcesListMethod);

  const bool modern = isStatelessActive();

  const std::string authContext = effectiveAuthContext(options);
  const std::string paramsKey = cursor.value_or(std::string());
  if (const auto cachedPage = resultCache_.lookup(kResourcesListMethod, paramsKey, authContext))
  {
    ListResourcesResult cachedResult = parseListResourcesPage(cachedPage->resultJson, kResourcesListMethod, modern);
    applyResultMetadata(cachedResult, cachedPage->resultJson, kResourcesListMethod, modern);
    return cachedResult;
  }

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  if (cursor.has_value())
  {
    params["cursor"] = *cursor;
  }
  const bool carriesMrtrState = detail::requestCarriesMrtrState(params);

  const auto authCapture = std::make_shared<SendAuthContextCapture>();
  const jsonrpc::Response response = sendRequestWithAuthCapture(std::string(kResourcesListMethod), std::move(params), options, authCapture).get();
  if (cursor.has_value() && std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    // A failed cursor page indicates the cursor may be invalid: discard all
    // cached pages so the next access re-fetches the list from the beginning.
    resultCache_.invalidateMethod(kResourcesListMethod);
  }

  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kResourcesListMethod);
  ensureValidResultSchema(result, "ListResourcesResult", kResourcesListMethod);

  ListResourcesResult parsedResult = parseListResourcesPage(result, kResourcesListMethod, modern);
  applyResultMetadata(parsedResult, result, kResourcesListMethod, modern);
  if (!carriesMrtrState && !detail::isInputRequiredResult(result) && canStoreResponseInCache(options, authCapture))
  {
    resultCache_.store(kResourcesListMethod, paramsKey, resolveStoreAuthContext(options, authCapture), parsedResult.cacheControl, result);
  }

  return parsedResult;
}

auto Client::Core::readResource(const std::string &uri, lifecycle::session::RequestOptions options) -> ReadResourceResult  // NOLINT(performance-unnecessary-value-param)
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(negotiatedServerCapabilities(), "resources", kResourcesReadMethod);

  const bool modern = isStatelessActive();

  const std::string authContext = effectiveAuthContext(options);
  if (const auto cachedPage = resultCache_.lookup(kResourcesReadMethod, uri, authContext))
  {
    ReadResourceResult cachedResult = parseReadResourcePage(cachedPage->resultJson, modern);
    applyResultMetadata(cachedResult, cachedPage->resultJson, kResourcesReadMethod, modern);
    return cachedResult;
  }

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["uri"] = uri;
  const bool carriesMrtrState = detail::requestCarriesMrtrState(params);

  bool retried = false;
  const auto authCapture = std::make_shared<SendAuthContextCapture>();
  const jsonrpc::Response response = modern ? runModernRound(kResourcesReadMethod, std::move(params), options, &retried, authCapture)
                                            : sendRequestWithAuthCapture(std::string(kResourcesReadMethod), std::move(params), options, authCapture).get();
  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kResourcesReadMethod);
  ensureValidResultSchema(result, "ReadResourceResult", kResourcesReadMethod);

  ReadResourceResult parsedResult = parseReadResourcePage(result, modern);
  applyResultMetadata(parsedResult, result, kResourcesReadMethod, modern);
  // Results produced by an MRTR retry (attempts > 1, i.e. the wire request
  // carried inputResponses/requestState) MUST NOT be cached.
  if (!retried && !carriesMrtrState && !detail::isInputRequiredResult(result) && canStoreResponseInCache(options, authCapture))
  {
    resultCache_.store(kResourcesReadMethod, uri, resolveStoreAuthContext(options, authCapture), parsedResult.cacheControl, result);
  }

  return parsedResult;
}

// NOLINTNEXTLINE(performance-unnecessary-value-param)
auto Client::Core::listResourceTemplates(std::optional<std::string> cursor, lifecycle::session::RequestOptions options) -> ListResourceTemplatesResult
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(negotiatedServerCapabilities(), "resources", kResourcesTemplatesListMethod);
  const bool modern = isStatelessActive();

  const std::string authContext = effectiveAuthContext(options);
  const std::string paramsKey = cursor.value_or(std::string());
  if (const auto cachedPage = resultCache_.lookup(kResourcesTemplatesListMethod, paramsKey, authContext))
  {
    ListResourceTemplatesResult cachedResult = parseListResourceTemplatesPage(cachedPage->resultJson, kResourcesTemplatesListMethod, modern);
    applyResultMetadata(cachedResult, cachedPage->resultJson, kResourcesTemplatesListMethod, modern);
    return cachedResult;
  }

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  if (cursor.has_value())
  {
    params["cursor"] = *cursor;
  }
  const bool carriesMrtrState = detail::requestCarriesMrtrState(params);

  const auto authCapture = std::make_shared<SendAuthContextCapture>();
  const jsonrpc::Response response = sendRequestWithAuthCapture(std::string(kResourcesTemplatesListMethod), std::move(params), options, authCapture).get();
  if (cursor.has_value() && std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    // A failed cursor page indicates the cursor may be invalid: discard all
    // cached pages so the next access re-fetches the list from the beginning.
    resultCache_.invalidateMethod(kResourcesTemplatesListMethod);
  }

  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kResourcesTemplatesListMethod);
  ensureValidResultSchema(result, "ListResourceTemplatesResult", kResourcesTemplatesListMethod);

  ListResourceTemplatesResult parsedResult = parseListResourceTemplatesPage(result, kResourcesTemplatesListMethod, modern);
  applyResultMetadata(parsedResult, result, kResourcesTemplatesListMethod, modern);
  if (!carriesMrtrState && !detail::isInputRequiredResult(result) && canStoreResponseInCache(options, authCapture))
  {
    resultCache_.store(kResourcesTemplatesListMethod, paramsKey, resolveStoreAuthContext(options, authCapture), parsedResult.cacheControl, result);
  }

  return parsedResult;
}

auto Client::Core::listPrompts(std::optional<std::string> cursor, lifecycle::session::RequestOptions options) -> ListPromptsResult  // NOLINT(performance-unnecessary-value-param)
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(negotiatedServerCapabilities(), "prompts", kPromptsListMethod);

  const bool modern = isStatelessActive();

  const std::string authContext = effectiveAuthContext(options);
  const std::string paramsKey = cursor.value_or(std::string());
  if (const auto cachedPage = resultCache_.lookup(kPromptsListMethod, paramsKey, authContext))
  {
    ListPromptsResult cachedResult = parseListPromptsPage(cachedPage->resultJson, kPromptsListMethod, modern);
    applyResultMetadata(cachedResult, cachedPage->resultJson, kPromptsListMethod, modern);
    return cachedResult;
  }

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  if (cursor.has_value())
  {
    params["cursor"] = *cursor;
  }
  const bool carriesMrtrState = detail::requestCarriesMrtrState(params);

  const auto authCapture = std::make_shared<SendAuthContextCapture>();
  const jsonrpc::Response response = sendRequestWithAuthCapture(std::string(kPromptsListMethod), std::move(params), options, authCapture).get();
  if (cursor.has_value() && std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    // A failed cursor page indicates the cursor may be invalid: discard all
    // cached pages so the next access re-fetches the list from the beginning.
    resultCache_.invalidateMethod(kPromptsListMethod);
  }

  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kPromptsListMethod);
  ensureValidResultSchema(result, "ListPromptsResult", kPromptsListMethod);

  ListPromptsResult parsedResult = parseListPromptsPage(result, kPromptsListMethod, modern);
  applyResultMetadata(parsedResult, result, kPromptsListMethod, modern);
  if (!carriesMrtrState && !detail::isInputRequiredResult(result) && canStoreResponseInCache(options, authCapture))
  {
    resultCache_.store(kPromptsListMethod, paramsKey, resolveStoreAuthContext(options, authCapture), parsedResult.cacheControl, result);
  }

  return parsedResult;
}

// NOLINTNEXTLINE(performance-unnecessary-value-param)
auto Client::Core::getPrompt(const std::string &name, jsonrpc::JsonValue arguments, lifecycle::session::RequestOptions options) -> server::PromptGetResult
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(negotiatedServerCapabilities(), "prompts", kPromptsGetMethod);

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["name"] = name;
  params["arguments"] = std::move(arguments);

  const bool modern = isStatelessActive();
  const jsonrpc::Response response =
    modern ? runModernRound(kPromptsGetMethod, std::move(params), options) : sendRequest(std::string(kPromptsGetMethod), std::move(params), options).get();
  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kPromptsGetMethod);
  ensureValidResultSchema(result, "GetPromptResult", kPromptsGetMethod);

  if (!result.contains("messages") || !result["messages"].is_array())
  {
    throw std::runtime_error("Invalid prompts/get response: messages must be an array");
  }

  server::PromptGetResult parsedResult;
  applyResultMetadata(parsedResult, result, kPromptsGetMethod, modern);

  if (result.contains("description") && result["description"].is_string())
  {
    parsedResult.description = result["description"].as<std::string>();
  }

  parsedResult.messages.reserve(result["messages"].size());
  for (const auto &messageJson : result["messages"].array_range())
  {
    parsedResult.messages.push_back(parsePromptMessage(messageJson));
  }

  if (result.contains("_meta"))
  {
    parsedResult.metadata = result["_meta"];
  }

  return parsedResult;
}

auto Client::Core::getTask(const std::string &taskId, lifecycle::session::RequestOptions options) -> jsonrpc::Response
{
  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["taskId"] = taskId;
  return sendRequest(std::string(kTasksGetMethod), std::move(params), std::move(options)).get();
}

auto Client::Core::updateTask(const std::string &taskId, mrtr::InputResponses inputResponses, lifecycle::session::RequestOptions options) -> jsonrpc::Response
{
  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["taskId"] = taskId;
  jsonrpc::JsonValue responses = jsonrpc::JsonValue::object();
  for (auto &[key, value] : inputResponses)
  {
    responses[key] = std::move(value);
  }

  params["inputResponses"] = std::move(responses);
  return sendRequest(std::string(kTasksUpdateMethod), std::move(params), std::move(options)).get();
}

auto Client::Core::cancelTask(const std::string &taskId, lifecycle::session::RequestOptions options) -> jsonrpc::Response
{
  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["taskId"] = taskId;
  return sendRequest(std::string(kTasksCancelMethod), std::move(params), std::move(options)).get();
}

/// A task method's empty acknowledgement must be a `complete` result.
static auto ensureTaskAcknowledgement(const jsonrpc::Response &response, std::string_view method) -> void
{
  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, method);
  ensureValidTaskResultSchema(result, "UpdateTaskResult", method);
  if (!result[sdk::kResultTypeKey].is_string() || result[sdk::kResultTypeKey].as_string_view() != sdk::kResultTypeComplete)
  {
    throw std::runtime_error("Invalid '" + std::string(method) + "' response: resultType must be \"complete\"");
  }
}

auto Client::Core::fetchTask(const std::string &taskId, lifecycle::session::RequestOptions options) -> util::Task
{
  const jsonrpc::Response response = getTask(taskId, std::move(options));
  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kTasksGetMethod);
  ensureValidTaskResultSchema(result, "GetTaskResult", kTasksGetMethod);
  if (result[sdk::kResultTypeKey].as_string_view() != sdk::kResultTypeComplete)
  {
    throw std::runtime_error("Invalid 'tasks/get' response: resultType must be \"complete\"");
  }

  std::optional<util::Task> task = util::parseDetailedTask(result);
  if (!task.has_value() || task->taskId != taskId)
  {
    throw std::runtime_error("Invalid 'tasks/get' response: not the detailed state of task '" + taskId + "'");
  }
  return std::move(*task);
}

auto Client::Core::provideTaskInput(const std::string &taskId, mrtr::InputResponses inputResponses, lifecycle::session::RequestOptions options) -> void
{
  ensureTaskAcknowledgement(updateTask(taskId, std::move(inputResponses), std::move(options)), kTasksUpdateMethod);
}

auto Client::Core::requestTaskCancellation(const std::string &taskId, lifecycle::session::RequestOptions options) -> void
{
  ensureTaskAcknowledgement(cancelTask(taskId, std::move(options)), kTasksCancelMethod);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - One polling loop with input fulfilment.
auto Client::Core::waitForTask(TaskHandle &handle, TaskWaitOptions options) -> util::Task
{
  ensureProtocolModeResolvedOrThrow();
  const auto now = [&options]() -> std::chrono::steady_clock::time_point { return options.clock ? options.clock() : std::chrono::steady_clock::now(); };
  const auto sleep = [&options](std::chrono::milliseconds interval) -> void
  {
    if (options.sleep)
    {
      options.sleep(interval);
      return;
    }
    std::this_thread::sleep_for(interval);
  };
  // A timeout too large for the clock means no deadline (no overflow).
  std::optional<std::chrono::steady_clock::time_point> deadline;
  if (options.timeout.has_value())
  {
    const std::chrono::steady_clock::time_point start = now();
    if (*options.timeout < std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::time_point::max() - start))
    {
      deadline = start + *options.timeout;
    }
  }
  const mrtr::MrtrRoundTrip::InputFetcher inputFetcher = options.inputFetcher ? options.inputFetcher : defaultMrtrInputFetcher();

  while (true)
  {
    util::Task task = fetchTask(handle.taskId(), options.requestOptions);
    handle.task = task;
    handle.task.inputRequests.reset();
    handle.task.result.reset();
    handle.task.error.reset();
    if (options.onStatus)
    {
      options.onStatus(task);
    }

    if (util::isTerminalTaskStatus(task.status))
    {
      return task;
    }

    if (task.status == util::TaskStatus::kInputRequired && options.fulfilInput && task.inputRequests.has_value() && task.inputRequests->is_object())
    {
      // Keys are unique for the task's lifetime: answer each one once, even
      // when later polls still list it (tasks.md "Task Update Requests").
      mrtr::InputRequiredResult pending;
      pending.inputRequests = mrtr::InputRequests {};
      for (const auto &entry : task.inputRequests->object_range())
      {
        const std::string key(entry.key());
        if (handle.answeredInputKeys.count(key) == 0)
        {
          pending.inputRequests->emplace(key, entry.value());
        }
      }

      if (!pending.inputRequests->empty())
      {
        std::optional<mrtr::InputResponses> responses = inputFetcher ? inputFetcher(pending) : std::nullopt;
        if (!responses.has_value())
        {
          throw std::runtime_error("Task '" + handle.taskId() + "' requires input the client declined to provide");
        }

        std::vector<std::string> answeredKeys;
        for (const auto &[key, value] : *responses)
        {
          static_cast<void>(value);
          if (pending.inputRequests->count(key) != 0)
          {
            answeredKeys.push_back(key);
          }
        }

        provideTaskInput(handle.taskId(), std::move(*responses), options.requestOptions);
        handle.answeredInputKeys.insert(answeredKeys.begin(), answeredKeys.end());
        continue;
      }
    }

    // Respect the server's suggested interval (it MAY change per poll), up to
    // maxPollInterval, and never past the deadline: the last poll happens
    // at the deadline itself.
    const std::int64_t cap = options.maxPollInterval.count() > 0 ? options.maxPollInterval.count() : std::numeric_limits<std::int64_t>::max();
    std::chrono::milliseconds interval = task.pollInterval.has_value() && *task.pollInterval > 0 ? std::chrono::milliseconds(std::min(*task.pollInterval, cap))
                                                                                                 : std::min(options.defaultPollInterval, std::chrono::milliseconds(cap));
    if (deadline.has_value())
    {
      const std::chrono::steady_clock::time_point current = now();
      if (current >= *deadline)
      {
        throw std::runtime_error("Timed out waiting for task '" + handle.taskId() + "' to finish");
      }
      interval = std::min(interval, std::chrono::ceil<std::chrono::milliseconds>(*deadline - current));
    }
    sleep(interval);
  }
}

auto Client::Core::listenTasks(std::vector<std::string> taskIds, std::function<void(const util::Task &)> handler, lifecycle::session::RequestOptions options)
  -> std::shared_ptr<ClientSubscription>
{
  server::SubscriptionFilter filter;
  filter.taskIds = std::move(taskIds);
  return listen(
    filter,
    [handler = std::move(handler)](const jsonrpc::RequestContext &, const jsonrpc::Notification &notification) -> void
    {
      if (notification.method != util::kModernTasksStatusNotificationMethod || !notification.params.has_value() || !handler)
      {
        return;
      }

      const std::optional<util::Task> task = util::parseDetailedTask(*notification.params);
      if (task.has_value())
      {
        handler(*task);
      }
    },
    std::move(options));
}
}  // namespace mcp::client

// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
