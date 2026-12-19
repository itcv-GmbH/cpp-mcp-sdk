#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/util/task.hpp"

#include "mcp/detail/base64url.hpp"
#include "mcp/ext/extension_errors.hpp"
#include "mcp/ext/extension_settings.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/schema/validator.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/sdk/errors.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/security/crypto_random.hpp"
#include "mcp/util/create_task_result.hpp"
#include "mcp/util/in_memory_task_store.hpp"
#include "mcp/util/in_memory_task_store_options.hpp"
#include "mcp/util/task_augmentation_request.hpp"
#include "mcp/util/task_create_options.hpp"
#include "mcp/util/task_input_result.hpp"
#include "mcp/util/task_input_update_result.hpp"
#include "mcp/util/task_receiver.hpp"
#include "mcp/util/task_record_result.hpp"
#include "mcp/util/task_status.hpp"
#include "mcp/util/task_store.hpp"
#include "mcp/util/task_store_error.hpp"
#include "mcp/util/task_terminal_result.hpp"

namespace mcp::util
{
namespace detail
{

constexpr std::string_view kCursorPrefix = "mcp:v1:tasks:";
constexpr std::string_view kTaskGetMethod = "tasks/get";
constexpr std::string_view kTaskResultMethod = "tasks/result";
constexpr std::string_view kTaskListMethod = "tasks/list";
constexpr std::string_view kTaskCancelMethod = "tasks/cancel";
constexpr std::string_view kTaskUpdateMethod = "tasks/update";
constexpr std::size_t kTaskIdRandomBytes = 24U;

struct PaginationWindow
{
  std::size_t startIndex = 0;
  std::size_t endIndex = 0;
  std::optional<std::string> nextCursor;
};

auto appendLengthPrefixed(std::string &out, std::string_view value) -> void
{
  out += std::to_string(value.size());
  out += ':';
  out += value;
  out += ';';
}

auto buildTaskNotificationFingerprint(const Task &task) -> std::string
{
  std::string out;
  appendLengthPrefixed(out, toString(task.status));
  if (task.statusMessage.has_value())
  {
    out += '1';
    appendLengthPrefixed(out, *task.statusMessage);
  }
  else
  {
    out += "0;";
  }
  appendLengthPrefixed(out, task.lastUpdatedAt);
  if (task.ttl.has_value())
  {
    out += '1';
    appendLengthPrefixed(out, std::to_string(*task.ttl));
  }
  else
  {
    out += "0;";
  }
  if (task.pollInterval.has_value())
  {
    out += '1';
    appendLengthPrefixed(out, std::to_string(*task.pollInterval));
  }
  else
  {
    out += "0;";
  }
  if (task.inputRequests.has_value())
  {
    out += '1';
    appendLengthPrefixed(out, task.inputRequests->to_string());
  }
  else
  {
    out += "0;";
  }
  if (task.result.has_value())
  {
    out += '1';
    appendLengthPrefixed(out, task.result->to_string());
  }
  else
  {
    out += "0;";
  }
  if (task.error.has_value())
  {
    out += '1';
    appendLengthPrefixed(out, std::to_string(task.error->code));
    appendLengthPrefixed(out, task.error->message);
    if (task.error->data.has_value())
    {
      out += '1';
      appendLengthPrefixed(out, task.error->data->to_string());
    }
    else
    {
      out += "0;";
    }
  }
  else
  {
    out += "0;";
  }
  return out;
}

auto makeInvalidParamsResponse(const jsonrpc::RequestId &requestId, std::string message) -> jsonrpc::Response
{
  return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, std::move(message)), requestId);
}

auto makeInternalError(std::string message) -> JsonRpcError
{
  JsonRpcError error;
  error.code = static_cast<std::int32_t>(JsonRpcErrorCode::kInternalError);
  error.message = std::move(message);
  return error;
}

auto toIso8601Utc(std::chrono::system_clock::time_point timestamp) -> std::string
{
  const std::time_t timeValue = std::chrono::system_clock::to_time_t(timestamp);
  std::tm utcTime {};
  // NOLINTNEXTLINE(readability-use-concise-preprocessor-directives) - _WIN32 is a predefined macro
#if defined(_WIN32)
  gmtime_s(&utcTime, &timeValue);
#else
  gmtime_r(&timeValue, &utcTime);
#endif

  std::ostringstream stream;
  stream << std::put_time(&utcTime, "%Y-%m-%dT%H:%M:%SZ");
  return stream.str();
}

auto encodeCursorPayload(std::string_view payload) -> std::string
{
  return ::mcp::detail::encodeBase64UrlNoPad(payload);
}

auto decodeCursorPayload(std::string_view encoded) -> std::optional<std::string>
{
  return ::mcp::detail::decodeBase64UrlNoPad(encoded);
}

auto makePaginationCursor(std::size_t startIndex) -> std::string
{
  const std::string payload = std::string(kCursorPrefix) + std::to_string(startIndex);
  return encodeCursorPayload(payload);
}

auto parsePaginationCursor(std::string_view cursor) -> std::optional<std::size_t>
{
  if (cursor.empty())
  {
    return std::nullopt;
  }

  const auto decoded = decodeCursorPayload(cursor);
  if (!decoded.has_value())
  {
    return std::nullopt;
  }

  if (decoded->rfind(kCursorPrefix, 0) != 0)
  {
    return std::nullopt;
  }

  const std::string indexText = decoded->substr(kCursorPrefix.size());
  if (indexText.empty())
  {
    return std::nullopt;
  }

  std::size_t consumed = 0;
  std::uint64_t parsedIndex = 0;
  try
  {
    parsedIndex = std::stoull(indexText, &consumed);
  }
  catch (const std::exception &)
  {
    return std::nullopt;
  }

  if (consumed != indexText.size() || parsedIndex > std::numeric_limits<std::size_t>::max())
  {
    return std::nullopt;
  }

  return static_cast<std::size_t>(parsedIndex);
}

auto paginate(std::optional<std::string> cursor, std::size_t totalItems, std::size_t pageSize) -> std::optional<PaginationWindow>
{
  if (pageSize == 0)
  {
    return std::nullopt;
  }

  std::size_t startIndex = 0;
  if (cursor.has_value())
  {
    const auto parsedCursor = parsePaginationCursor(*cursor);
    if (!parsedCursor.has_value() || *parsedCursor > totalItems)
    {
      return std::nullopt;
    }

    startIndex = *parsedCursor;
  }

  const std::size_t endIndex = std::min(startIndex + pageSize, totalItems);

  PaginationWindow window;
  window.startIndex = startIndex;
  window.endIndex = endIndex;
  if (endIndex < totalItems)
  {
    window.nextCursor = makePaginationCursor(endIndex);
  }

  return window;
}

auto parseTaskIdFromRequestParams(const jsonrpc::Request &request, std::string *errorMessage = nullptr) -> std::optional<std::string>
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = "Request requires params object with string taskId";
    }
    return std::nullopt;
  }

  const jsonrpc::JsonValue &params = *request.params;
  if (!params.contains("taskId") || !params["taskId"].is_string() || params["taskId"].as<std::string>().empty())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = "Request requires non-empty params.taskId";
    }
    return std::nullopt;
  }

  return params["taskId"].as<std::string>();
}

auto defaultCancellationError(const std::optional<std::string> &statusMessage) -> JsonRpcError
{
  JsonRpcError cancellationError;
  cancellationError.code = static_cast<std::int32_t>(JsonRpcErrorCode::kInvalidRequest);
  cancellationError.message = statusMessage.value_or(std::string("Task cancelled"));
  return cancellationError;
}

auto taskStoreErrorMessage(TaskStoreError error) -> const char *
{
  switch (error)
  {
    case TaskStoreError::kNone:
      return "No task store error";
    case TaskStoreError::kNotFound:
      return "Task not found";
    case TaskStoreError::kAccessDenied:
      return "Task access denied for current auth context";
    case TaskStoreError::kInvalidTransition:
      return "Task status transition is invalid";
    case TaskStoreError::kTerminalImmutable:
      return "Task is already in a terminal status";
    case TaskStoreError::kLimitExceeded:
      return "Task creation rejected by runtime limits";
    case TaskStoreError::kUnsupported:
      return "Task store does not support the requested operation";
    case TaskStoreError::kInputKeyReused:
      return "Input request key was already used for this task";
  }

  return "Unknown task store error";
}

}  // namespace detail

auto toString(TaskStatus status) -> std::string_view
{
  switch (status)
  {
    case TaskStatus::kWorking:
      return "working";
    case TaskStatus::kInputRequired:
      return "input_required";
    case TaskStatus::kCompleted:
      return "completed";
    case TaskStatus::kFailed:
      return "failed";
    case TaskStatus::kCancelled:
      return "cancelled";
  }

  return "working";
}

auto taskStatusFromString(std::string_view status) -> std::optional<TaskStatus>
{
  if (status == "working")
  {
    return TaskStatus::kWorking;
  }
  if (status == "input_required")
  {
    return TaskStatus::kInputRequired;
  }
  if (status == "completed")
  {
    return TaskStatus::kCompleted;
  }
  if (status == "failed")
  {
    return TaskStatus::kFailed;
  }
  if (status == "cancelled")
  {
    return TaskStatus::kCancelled;
  }

  return std::nullopt;
}

auto isTerminalTaskStatus(TaskStatus status) -> bool
{
  return status == TaskStatus::kCompleted || status == TaskStatus::kFailed || status == TaskStatus::kCancelled;
}

auto isValidTaskStatusTransition(TaskStatus from, TaskStatus targetStatus) -> bool
{
  if (isTerminalTaskStatus(from))
  {
    return false;
  }

  if (from == TaskStatus::kWorking)
  {
    return targetStatus == TaskStatus::kInputRequired || targetStatus == TaskStatus::kCompleted || targetStatus == TaskStatus::kFailed || targetStatus == TaskStatus::kCancelled;
  }

  if (from == TaskStatus::kInputRequired)
  {
    return targetStatus == TaskStatus::kWorking || targetStatus == TaskStatus::kCompleted || targetStatus == TaskStatus::kFailed || targetStatus == TaskStatus::kCancelled;
  }

  return false;
}

auto parseTaskAugmentation(const std::optional<jsonrpc::JsonValue> &params, std::string *errorMessage) -> TaskAugmentationRequest
{
  if (!params.has_value())
  {
    return {};
  }

  if (!params->is_object())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = "Request params must be an object";
    }
    return {};
  }

  const jsonrpc::JsonValue &paramsObject = *params;
  if (!paramsObject.contains("task"))
  {
    return {};
  }

  const jsonrpc::JsonValue &taskObject = paramsObject["task"];
  if (!taskObject.is_object())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = "params.task must be an object";
    }
    return {};
  }

  TaskAugmentationRequest augmentation;
  augmentation.requested = true;

  if (!taskObject.contains("ttl"))
  {
    return augmentation;
  }

  augmentation.ttlProvided = true;
  if (taskObject["ttl"].is_null())
  {
    augmentation.ttl = std::nullopt;
    return augmentation;
  }

  std::int64_t ttl = 0;
  if (taskObject["ttl"].is_int64())
  {
    ttl = taskObject["ttl"].as<std::int64_t>();
  }
  else if (taskObject["ttl"].is_uint64())
  {
    const std::uint64_t ttlValue = taskObject["ttl"].as<std::uint64_t>();
    if (ttlValue > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = "params.task.ttl is out of range";
      }
      return {};
    }

    ttl = static_cast<std::int64_t>(ttlValue);
  }
  else
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = "params.task.ttl must be an integer or null";
    }
    return {};
  }

  if (ttl < 0)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = "params.task.ttl must be greater than or equal to zero";
    }
    return {};
  }

  augmentation.ttl = ttl;
  return augmentation;
}

auto taskToJson(const Task &task) -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue taskJson = jsonrpc::JsonValue::object();
  taskJson["taskId"] = task.taskId;
  taskJson["status"] = std::string(toString(task.status));
  if (task.statusMessage.has_value())
  {
    taskJson["statusMessage"] = *task.statusMessage;
  }
  taskJson["createdAt"] = task.createdAt;
  taskJson["lastUpdatedAt"] = task.lastUpdatedAt;
  if (task.ttl.has_value())
  {
    taskJson["ttl"] = *task.ttl;
  }
  else
  {
    taskJson["ttl"] = jsonrpc::JsonValue::null();
  }

  if (task.pollInterval.has_value())
  {
    taskJson["pollInterval"] = *task.pollInterval;
  }

  return taskJson;
}

auto createTaskResultToJson(const CreateTaskResult &result) -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue payload = jsonrpc::JsonValue::object();
  payload["task"] = taskToJson(result.task);
  if (result.metadata.has_value())
  {
    payload["_meta"] = *result.metadata;
  }
  return payload;
}

auto detailedTaskToJson(const Task &task) -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue taskJson = jsonrpc::JsonValue::object();
  taskJson["taskId"] = task.taskId;
  taskJson["status"] = std::string(toString(task.status));
  if (task.statusMessage.has_value())
  {
    taskJson["statusMessage"] = *task.statusMessage;
  }
  taskJson["createdAt"] = task.createdAt;
  taskJson["lastUpdatedAt"] = task.lastUpdatedAt;
  if (task.ttl.has_value())
  {
    taskJson["ttlMs"] = *task.ttl;
  }
  else
  {
    taskJson["ttlMs"] = jsonrpc::JsonValue::null();
  }

  if (task.pollInterval.has_value())
  {
    taskJson["pollIntervalMs"] = *task.pollInterval;
  }

  switch (task.status)
  {
    case TaskStatus::kInputRequired:
      if (task.inputRequests.has_value())
      {
        taskJson["inputRequests"] = *task.inputRequests;
      }
      break;
    case TaskStatus::kCompleted:
      if (task.result.has_value())
      {
        taskJson["result"] = *task.result;
      }
      break;
    case TaskStatus::kFailed:
      if (task.error.has_value())
      {
        taskJson["error"] = jsonrpc::JsonValue::object();
        taskJson["error"]["code"] = task.error->code;
        taskJson["error"]["message"] = task.error->message;
        if (task.error->data.has_value())
        {
          taskJson["error"]["data"] = *task.error->data;
        }
      }
      break;
    case TaskStatus::kWorking:
    case TaskStatus::kCancelled:
      break;
  }

  return taskJson;
}

auto parseDetailedTask(const jsonrpc::JsonValue &value) -> std::optional<Task>  // NOLINT(readability-function-cognitive-complexity)
{
  if (!value.is_object())
  {
    return std::nullopt;
  }

  if (!value.contains("taskId") || !value["taskId"].is_string())
  {
    return std::nullopt;
  }

  if (!value.contains("status") || !value["status"].is_string())
  {
    return std::nullopt;
  }

  const auto status = taskStatusFromString(value["status"].as<std::string_view>());
  if (!status.has_value())
  {
    return std::nullopt;
  }

  if (!value.contains("createdAt") || !value["createdAt"].is_string())
  {
    return std::nullopt;
  }

  if (!value.contains("lastUpdatedAt") || !value["lastUpdatedAt"].is_string())
  {
    return std::nullopt;
  }

  Task task;
  task.taskId = value["taskId"].as<std::string>();
  task.status = *status;
  if (value.contains("statusMessage") && value["statusMessage"].is_string())
  {
    task.statusMessage = value["statusMessage"].as<std::string>();
  }
  task.createdAt = value["createdAt"].as<std::string>();
  task.lastUpdatedAt = value["lastUpdatedAt"].as<std::string>();

  // ttlMs is required (null for unlimited); each status carries its payload
  // (tasks.md "Task Status": DetailedTask variants).
  if (!value.contains("ttlMs"))
  {
    return std::nullopt;
  }

  if (!value["ttlMs"].is_null())
  {
    if (value["ttlMs"].is_int64())
    {
      task.ttl = value["ttlMs"].as<std::int64_t>();
    }
    else if (value["ttlMs"].is_uint64())
    {
      task.ttl = static_cast<std::int64_t>(value["ttlMs"].as<std::uint64_t>());
    }
    else
    {
      return std::nullopt;
    }
  }

  if (value.contains("pollIntervalMs") && !value["pollIntervalMs"].is_null())
  {
    if (value["pollIntervalMs"].is_int64())
    {
      task.pollInterval = value["pollIntervalMs"].as<std::int64_t>();
    }
    else if (value["pollIntervalMs"].is_uint64())
    {
      task.pollInterval = static_cast<std::int64_t>(value["pollIntervalMs"].as<std::uint64_t>());
    }
    else
    {
      return std::nullopt;
    }
  }

  switch (task.status)
  {
    case TaskStatus::kInputRequired:
      if (!value.contains("inputRequests") || !value["inputRequests"].is_object())
      {
        return std::nullopt;
      }
      task.inputRequests = value["inputRequests"];
      break;
    case TaskStatus::kCompleted:
      if (!value.contains("result") || !value["result"].is_object())
      {
        return std::nullopt;
      }
      task.result = value["result"];
      break;
    case TaskStatus::kFailed:
    {
      if (!value.contains("error") || !value["error"].is_object())
      {
        return std::nullopt;
      }

      const jsonrpc::JsonValue &errorValue = value["error"];
      if (!errorValue.contains("code") || !errorValue["code"].is_int64() || !errorValue.contains("message") || !errorValue["message"].is_string())
      {
        return std::nullopt;
      }

      JsonRpcError errorPayload;
      errorPayload.code = static_cast<std::int32_t>(errorValue["code"].as<std::int64_t>());
      errorPayload.message = errorValue["message"].as<std::string>();
      if (errorValue.contains("data"))
      {
        errorPayload.data = errorValue["data"];
      }
      task.error = std::move(errorPayload);
      break;
    }
    case TaskStatus::kWorking:
    case TaskStatus::kCancelled:
      break;
  }

  return task;
}

auto createTaskResultToJsonModern(const CreateTaskResult &result) -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue payload = detailedTaskToJson(result.task);
  payload["resultType"] = std::string(kTaskResultTypeTask);
  if (result.metadata.has_value())
  {
    payload["_meta"] = *result.metadata;
  }
  return payload;
}

auto injectRelatedTaskMetadata(jsonrpc::JsonValue &resultObject, std::string_view taskId) -> void
{
  if (!resultObject.is_object())
  {
    return;
  }

  if (!resultObject.contains("_meta") || !resultObject["_meta"].is_object())
  {
    resultObject["_meta"] = jsonrpc::JsonValue::object();
  }

  resultObject["_meta"][kRelatedTaskMetadataKey] = jsonrpc::JsonValue::object();
  resultObject["_meta"][kRelatedTaskMetadataKey]["taskId"] = std::string(taskId);
}

auto authContextForRequest(const jsonrpc::RequestContext &context) -> std::optional<std::string>
{
  return context.authContext;
}

/// The response `tasks/result` answers a terminal result with: the stored
/// result payload, the stored error payload, or the retrieval failure. The
/// blocking wait and the registered (async) form share it.
auto tasksResultResponse(const jsonrpc::RequestId &requestId, std::string_view taskId, const TaskTerminalResult &terminalResult) -> jsonrpc::Response
{
  if (terminalResult.error != TaskStoreError::kNone)
  {
    return detail::makeInvalidParamsResponse(requestId, "Failed to retrieve task: Task not found");
  }

  if (terminalResult.result.has_value())
  {
    jsonrpc::SuccessResponse response;
    response.id = requestId;
    response.result = *terminalResult.result;
    injectRelatedTaskMetadata(response.result, taskId);
    return response;
  }

  if (terminalResult.errorPayload.has_value())
  {
    return jsonrpc::makeErrorResponse(*terminalResult.errorPayload, requestId);
  }

  return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task terminal result is missing payload"), requestId);
}

auto hasTaskExtensionDeclaration(const jsonrpc::Request &request) -> bool
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return false;
  }

  const jsonrpc::JsonValue &params = *request.params;
  if (!params.contains("_meta") || !params["_meta"].is_object())
  {
    return false;
  }

  const jsonrpc::JsonValue &meta = params["_meta"];
  if (!meta.contains(kClientCapabilitiesMetaKey) || !meta[kClientCapabilitiesMetaKey].is_object())
  {
    return false;
  }

  const jsonrpc::JsonValue &clientCapabilities = meta[kClientCapabilitiesMetaKey];
  if (!clientCapabilities.contains("extensions"))
  {
    return false;
  }

  // The framework's rules (F1-08): a valid identifier with object settings,
  // and a known `revision`. The tasks extension defines none beyond the
  // initial one, which an absent `revision` denotes (SEP-3392).
  const mcp::sdk::ExtensionsMap declared = ::mcp::ext::sanitizeExtensions(clientCapabilities["extensions"]);
  const auto entry = declared.find(kTasksExtensionId);
  return entry != declared.end() && ::mcp::ext::isRevisionKnown(entry->second, {});
}

auto makeMissingTaskExtensionCapabilityError() -> JsonRpcError
{
  return ::mcp::ext::makeMissingExtensionError(kTasksExtensionId);
}

auto makeTasksExtensionSettings() -> mcp::sdk::ExtensionsMap
{
  mcp::sdk::ExtensionsMap settings;
  settings[std::string(kTasksExtensionId)] = jsonrpc::JsonValue::object();
  return settings;
}

auto makeTaskUpdateCancellationAckResponse(const jsonrpc::RequestId &requestId) -> jsonrpc::Response
{
  jsonrpc::SuccessResponse response;
  response.id = requestId;
  response.result = jsonrpc::JsonValue::object();
  response.result["resultType"] = std::string(kTaskResultTypeComplete);
  return jsonrpc::Response {std::move(response)};
}

struct InMemoryTaskStore::Impl
{
  explicit Impl(InMemoryTaskStoreOptions options)
    : options(std::move(options))
  {
  }

  struct StoredTask
  {
    Task task;
    std::optional<std::string> authContext;
    std::chrono::system_clock::time_point createdAtTime;
    std::optional<std::chrono::system_clock::time_point> expiresAt;
    std::optional<jsonrpc::JsonValue> result;
    std::optional<JsonRpcError> errorPayload;
    // Modern input-request state (2026-07-28 tasks extension): outstanding
    // server-to-client requests for a task in `input_required`.
    std::optional<jsonrpc::JsonValue> inputRequests;
    std::optional<jsonrpc::JsonValue> collectedResponses;
    std::optional<std::string> requestState;
    // Every inputRequests key issued over the task's lifetime: a key is never
    // reused for another request (tasks.md "Task Update Requests").
    std::set<std::string> issuedInputKeys;
    std::uint64_t sequence = 0;
    std::uint64_t revision = 1;
  };

  auto nowSystem() const -> std::chrono::system_clock::time_point { return options.clock ? options.clock() : std::chrono::system_clock::now(); }

  static auto checkAccess(const StoredTask &storedTask, const std::optional<std::string> &authContext) -> bool { return storedTask.authContext == authContext; }

  // Projects the stored status-specific payloads (inputRequests, result,
  // errorPayload) into the public Task so modern detailed serializers and
  // status observers can emit them. Legacy serializers ignore these fields.
  static auto toPublicTask(const StoredTask &storedTask) -> Task
  {
    Task task = storedTask.task;
    task.inputRequests = storedTask.inputRequests;
    task.result = storedTask.result;
    task.error = storedTask.errorPayload;
    return task;
  }

  using TerminalWaiter = ::mcp::detail::Completion<TaskTerminalResult>;

  /// The result a registered waiter receives for @p storedTask as it stands.
  static auto terminalResultFor(const StoredTask &storedTask) -> TaskTerminalResult
  {
    TaskTerminalResult terminalResult;
    terminalResult.error = TaskStoreError::kNone;
    terminalResult.task = toPublicTask(storedTask);
    terminalResult.result = storedTask.result;
    terminalResult.errorPayload = storedTask.errorPayload;
    if (!terminalResult.result.has_value() && !terminalResult.errorPayload.has_value())
    {
      terminalResult.errorPayload = detail::makeInternalError("Task reached a terminal state without a stored result payload");
    }
    return terminalResult;
  }

  [[nodiscard]] auto hasTerminalWaitersLocked(std::string_view taskId) const -> bool { return terminalWaiters.find(std::string(taskId)) != terminalWaiters.end(); }

  auto takeTerminalWaitersLocked(std::string_view taskId) -> std::vector<TerminalWaiter>
  {
    const auto it = terminalWaiters.find(std::string(taskId));
    if (it == terminalWaiters.end())
    {
      return {};
    }
    std::vector<TerminalWaiter> waiters = std::move(it->second);
    terminalWaiters.erase(it);
    return waiters;
  }

  /// Fires the waiters registered for @p taskId with the result of @p
  /// storedTask. The caller holds the mutex. A waiter's own handler is
  /// bounded: it builds a response and schedules its delivery on the
  /// caller's executor, so no store lock is held across user code or I/O.
  auto fireTerminalWaitersForLocked(std::string_view taskId, const StoredTask &storedTask) -> void
  {
    if (!hasTerminalWaitersLocked(taskId))
    {
      return;
    }
    const TaskTerminalResult terminalResult = terminalResultFor(storedTask);
    for (auto &waiter : takeTerminalWaitersLocked(taskId))
    {
      waiter.complete(terminalResult);
    }
  }

  auto purgeExpiredLocked() -> void
  {
    const auto now = nowSystem();
    bool purged = false;
    for (auto it = tasks.begin(); it != tasks.end();)
    {
      if (it->second.expiresAt.has_value() && now >= *it->second.expiresAt)
      {
        // A registered tasks/result waiter observes the removal the same
        // way the blocking wait does.
        const std::string purgedId = it->first;
        it = tasks.erase(it);
        purged = true;
        if (hasTerminalWaitersLocked(purgedId))
        {
          TaskTerminalResult gone;
          gone.error = TaskStoreError::kNotFound;
          for (auto &waiter : takeTerminalWaitersLocked(purgedId))
          {
            waiter.complete(gone);
          }
        }
        continue;
      }

      ++it;
    }

    if (purged)
    {
      // Workers waiting on an expired task observe its removal.
      condition.notify_all();
    }
  }

  auto countActiveTasksForAuthContext(const std::optional<std::string> &authContext) const -> std::size_t
  {
    std::size_t activeCount = 0;
    for (const auto &entry : tasks)
    {
      if (entry.second.authContext != authContext)
      {
        continue;
      }

      if (!isTerminalTaskStatus(entry.second.task.status))
      {
        ++activeCount;
      }
    }

    return activeCount;
  }

  static auto generateTaskId() -> std::string
  {
    static constexpr std::string_view hexAlphabet = "0123456789abcdef";
    static constexpr std::uint8_t kHighNibbleMask = 0x0FU;
    static constexpr std::uint8_t kLowNibbleMask = 0x0FU;

    const std::vector<std::uint8_t> randomBytes = security::cryptoRandomBytes(detail::kTaskIdRandomBytes);

    std::string taskId;
    taskId.reserve(detail::kTaskIdRandomBytes * 2U);
    for (const std::uint8_t value : randomBytes)
    {
      const auto byte = static_cast<std::uint32_t>(value);
      taskId.push_back(hexAlphabet[(byte >> 4U) & kHighNibbleMask]);
      taskId.push_back(hexAlphabet[byte & kLowNibbleMask]);
    }

    return taskId;
  }

  std::mutex mutex;
  std::condition_variable condition;
  std::unordered_map<std::string, StoredTask> tasks;
  std::uint64_t nextSequence = 1;
  InMemoryTaskStoreOptions options;
  std::unordered_map<std::string, std::vector<TerminalWaiter>> terminalWaiters;
};

InMemoryTaskStore::InMemoryTaskStore(InMemoryTaskStoreOptions options)
  : impl_(std::make_shared<Impl>(std::move(options)))
{
}

InMemoryTaskStore::~InMemoryTaskStore() = default;

auto InMemoryTaskStore::createTask(TaskCreateOptions options) -> TaskRecordResult
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->purgeExpiredLocked();

  if (options.ttl.has_value())
  {
    if (*options.ttl < 0)
    {
      TaskRecordResult result;
      result.error = TaskStoreError::kLimitExceeded;
      result.errorMessage = std::string("Task ttl must be greater than or equal to zero milliseconds");
      return result;
    }

    if (*options.ttl > impl_->options.maxTaskTtlMilliseconds)
    {
      TaskRecordResult result;
      result.error = TaskStoreError::kLimitExceeded;
      result.errorMessage = std::string("Task ttl exceeds configured maximum of ") + std::to_string(impl_->options.maxTaskTtlMilliseconds) + " milliseconds";
      return result;
    }
  }

  if (impl_->countActiveTasksForAuthContext(options.authContext) >= impl_->options.maxActiveTasksPerAuthContext)
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kLimitExceeded;
    result.errorMessage = std::string("Active task limit reached for auth context (max ") + std::to_string(impl_->options.maxActiveTasksPerAuthContext) + ")";
    return result;
  }

  std::string taskId;
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-do-while) - Required for collision avoidance loop
  do
  {
    taskId = Impl::generateTaskId();
  } while (impl_->tasks.find(taskId) != impl_->tasks.end());

  const auto now = impl_->nowSystem();

  Impl::StoredTask storedTask;
  storedTask.task.taskId = taskId;
  storedTask.task.status = TaskStatus::kWorking;
  storedTask.task.statusMessage = std::move(options.statusMessage);
  storedTask.task.createdAt = detail::toIso8601Utc(now);
  storedTask.task.lastUpdatedAt = storedTask.task.createdAt;
  storedTask.task.ttl = options.ttl;
  storedTask.task.pollInterval = options.pollInterval;
  storedTask.authContext = std::move(options.authContext);
  storedTask.sequence = impl_->nextSequence++;
  storedTask.createdAtTime = now;

  if (options.ttl.has_value())
  {
    storedTask.expiresAt = now + std::chrono::milliseconds(*options.ttl);
  }

  TaskRecordResult result;
  result.task = storedTask.task;
  result.revision = storedTask.revision;
  impl_->tasks.emplace(taskId, std::move(storedTask));
  return result;
}

auto InMemoryTaskStore::getTask(std::string_view taskId, const std::optional<std::string> &authContext) -> TaskRecordResult
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->purgeExpiredLocked();

  const auto taskIter = impl_->tasks.find(std::string(taskId));
  if (taskIter == impl_->tasks.end())
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kNotFound;
    return result;
  }

  if (!Impl::checkAccess(taskIter->second, authContext))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kAccessDenied;
    return result;
  }

  TaskRecordResult result;
  result.error = TaskStoreError::kNone;
  result.task = Impl::toPublicTask(taskIter->second);
  result.revision = taskIter->second.revision;
  return result;
}

auto InMemoryTaskStore::listTasks(const std::optional<std::string> &authContext) -> std::vector<Task>
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->purgeExpiredLocked();

  std::vector<std::pair<std::uint64_t, Task>> orderedTasks;
  orderedTasks.reserve(impl_->tasks.size());
  for (const auto &entry : impl_->tasks)
  {
    if (!Impl::checkAccess(entry.second, authContext))
    {
      continue;
    }

    orderedTasks.emplace_back(entry.second.sequence, entry.second.task);
  }

  std::sort(orderedTasks.begin(), orderedTasks.end(), [](const auto &left, const auto &right) -> bool { return left.first < right.first; });

  std::vector<Task> tasks;
  tasks.reserve(orderedTasks.size());
  for (auto &entry : orderedTasks)
  {
    tasks.push_back(std::move(entry.second));
  }

  return tasks;
}

auto InMemoryTaskStore::updateTaskStatus(std::string_view taskId, TaskStatus status, std::optional<std::string> statusMessage, const std::optional<std::string> &authContext)
  -> TaskRecordResult
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->purgeExpiredLocked();

  const auto taskIter = impl_->tasks.find(std::string(taskId));
  if (taskIter == impl_->tasks.end())
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kNotFound;
    return result;
  }

  if (!Impl::checkAccess(taskIter->second, authContext))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kAccessDenied;
    return result;
  }

  if (isTerminalTaskStatus(taskIter->second.task.status))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kTerminalImmutable;
    result.task = taskIter->second.task;
    return result;
  }

  if (!isValidTaskStatusTransition(taskIter->second.task.status, status))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kInvalidTransition;
    result.task = taskIter->second.task;
    return result;
  }

  taskIter->second.task.status = status;
  taskIter->second.task.statusMessage = std::move(statusMessage);
  taskIter->second.task.lastUpdatedAt = detail::toIso8601Utc(impl_->nowSystem());
  if (status != TaskStatus::kInputRequired)
  {
    taskIter->second.inputRequests.reset();
    taskIter->second.collectedResponses.reset();
    taskIter->second.requestState.reset();
  }

  ++taskIter->second.revision;
  if (isTerminalTaskStatus(status))
  {
    impl_->fireTerminalWaitersForLocked(taskId, taskIter->second);
  }
  TaskRecordResult result;
  result.error = TaskStoreError::kNone;
  result.task = Impl::toPublicTask(taskIter->second);
  result.revision = taskIter->second.revision;
  impl_->condition.notify_all();
  return result;
}

auto InMemoryTaskStore::setTaskResult(std::string_view taskId,
                                      TaskStatus terminalStatus,
                                      std::optional<std::string> statusMessage,
                                      jsonrpc::JsonValue result,
                                      const std::optional<std::string> &authContext) -> TaskRecordResult
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->purgeExpiredLocked();

  const auto taskIter = impl_->tasks.find(std::string(taskId));
  if (taskIter == impl_->tasks.end())
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kNotFound;
    return result;
  }

  if (!Impl::checkAccess(taskIter->second, authContext))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kAccessDenied;
    return result;
  }

  if (isTerminalTaskStatus(taskIter->second.task.status))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kTerminalImmutable;
    result.task = taskIter->second.task;
    return result;
  }

  if (!isTerminalTaskStatus(terminalStatus) || !isValidTaskStatusTransition(taskIter->second.task.status, terminalStatus))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kInvalidTransition;
    result.task = taskIter->second.task;
    return result;
  }

  taskIter->second.task.status = terminalStatus;
  taskIter->second.task.statusMessage = std::move(statusMessage);
  taskIter->second.task.lastUpdatedAt = detail::toIso8601Utc(impl_->nowSystem());
  taskIter->second.result = std::move(result);
  taskIter->second.errorPayload.reset();
  taskIter->second.inputRequests.reset();
  taskIter->second.collectedResponses.reset();
  taskIter->second.requestState.reset();

  ++taskIter->second.revision;
  impl_->fireTerminalWaitersForLocked(taskId, taskIter->second);
  TaskRecordResult mutationResult;
  mutationResult.error = TaskStoreError::kNone;
  mutationResult.task = Impl::toPublicTask(taskIter->second);
  mutationResult.revision = taskIter->second.revision;
  impl_->condition.notify_all();
  return mutationResult;
}

auto InMemoryTaskStore::setTaskError(std::string_view taskId,
                                     TaskStatus terminalStatus,
                                     std::optional<std::string> statusMessage,
                                     JsonRpcError error,
                                     const std::optional<std::string> &authContext) -> TaskRecordResult
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->purgeExpiredLocked();

  auto taskIter = impl_->tasks.end();
  try
  {
    taskIter = impl_->tasks.find(std::string(taskId));
  }
  catch (const std::bad_alloc &)
  {
    for (auto it = impl_->tasks.begin(); it != impl_->tasks.end(); ++it)
    {
      if (it->first == taskId)
      {
        taskIter = it;
        break;
      }
    }
  }
  if (taskIter == impl_->tasks.end())
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kNotFound;
    return result;
  }

  if (!Impl::checkAccess(taskIter->second, authContext))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kAccessDenied;
    return result;
  }

  if (isTerminalTaskStatus(taskIter->second.task.status))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kTerminalImmutable;
    result.task = taskIter->second.task;
    return result;
  }

  if (!isTerminalTaskStatus(terminalStatus) || !isValidTaskStatusTransition(taskIter->second.task.status, terminalStatus))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kInvalidTransition;
    result.task = taskIter->second.task;
    return result;
  }

  taskIter->second.task.status = terminalStatus;
  taskIter->second.task.statusMessage = std::move(statusMessage);
  try
  {
    taskIter->second.task.lastUpdatedAt = detail::toIso8601Utc(impl_->nowSystem());
  }
  catch (const std::bad_alloc &)
  {
    // Keep the existing timestamp when formatting allocates under OOM.
  }
  taskIter->second.errorPayload = std::move(error);
  taskIter->second.result.reset();
  taskIter->second.inputRequests.reset();
  taskIter->second.collectedResponses.reset();
  taskIter->second.requestState.reset();

  ++taskIter->second.revision;
  impl_->fireTerminalWaitersForLocked(taskId, taskIter->second);
  const std::uint64_t updatedRevision = taskIter->second.revision;
  impl_->condition.notify_all();
  TaskRecordResult mutationResult;
  mutationResult.error = TaskStoreError::kNone;
  mutationResult.task = Impl::toPublicTask(taskIter->second);
  mutationResult.revision = updatedRevision;
  return mutationResult;
}

auto InMemoryTaskStore::cancelTask(std::string_view taskId, std::optional<std::string> statusMessage, JsonRpcError cancellationError, const std::optional<std::string> &authContext)
  -> TaskRecordResult
{
  return setTaskError(taskId, TaskStatus::kCancelled, std::move(statusMessage), std::move(cancellationError), authContext);
}

auto InMemoryTaskStore::setTaskInputRequired(std::string_view taskId,
                                             jsonrpc::JsonValue inputRequests,
                                             std::optional<std::string> requestState,
                                             std::optional<std::string> statusMessage,
                                             const std::optional<std::string> &authContext) -> TaskRecordResult
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->purgeExpiredLocked();

  const auto taskIter = impl_->tasks.find(std::string(taskId));
  if (taskIter == impl_->tasks.end())
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kNotFound;
    return result;
  }

  if (!Impl::checkAccess(taskIter->second, authContext))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kAccessDenied;
    return result;
  }

  if (isTerminalTaskStatus(taskIter->second.task.status))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kTerminalImmutable;
    result.task = taskIter->second.task;
    return result;
  }

  if (taskIter->second.task.status != TaskStatus::kWorking)
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kInvalidTransition;
    result.task = taskIter->second.task;
    return result;
  }

  if (!inputRequests.is_object() || inputRequests.empty())
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kInvalidTransition;
    result.errorMessage = "inputRequests must be a non-empty object";
    result.task = taskIter->second.task;
    return result;
  }

  for (const auto &entry : inputRequests.object_range())
  {
    if (taskIter->second.issuedInputKeys.count(std::string(entry.key())) != 0)
    {
      TaskRecordResult result;
      result.error = TaskStoreError::kInputKeyReused;
      result.errorMessage = "inputRequests key '" + std::string(entry.key()) + "' was already used for this task";
      result.task = taskIter->second.task;
      return result;
    }
  }

  for (const auto &entry : inputRequests.object_range())
  {
    taskIter->second.issuedInputKeys.insert(std::string(entry.key()));
  }

  taskIter->second.task.status = TaskStatus::kInputRequired;
  taskIter->second.task.statusMessage = std::move(statusMessage);
  taskIter->second.task.lastUpdatedAt = detail::toIso8601Utc(impl_->nowSystem());
  taskIter->second.inputRequests = std::move(inputRequests);
  taskIter->second.collectedResponses = jsonrpc::JsonValue::object();
  taskIter->second.requestState = std::move(requestState);

  ++taskIter->second.revision;
  TaskRecordResult result;
  result.error = TaskStoreError::kNone;
  result.task = Impl::toPublicTask(taskIter->second);
  result.revision = taskIter->second.revision;
  impl_->condition.notify_all();
  return result;
}

auto InMemoryTaskStore::applyTaskInputResponses(std::string_view taskId, const jsonrpc::JsonValue &inputResponses, const std::optional<std::string> &authContext)
  -> TaskInputUpdateResult
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->purgeExpiredLocked();

  const auto taskIter = impl_->tasks.find(std::string(taskId));
  if (taskIter == impl_->tasks.end())
  {
    TaskInputUpdateResult result;
    result.error = TaskStoreError::kNotFound;
    return result;
  }

  if (!Impl::checkAccess(taskIter->second, authContext))
  {
    TaskInputUpdateResult result;
    result.error = TaskStoreError::kAccessDenied;
    return result;
  }

  TaskInputUpdateResult updateResult;
  updateResult.error = TaskStoreError::kNone;

  if (!taskIter->second.inputRequests.has_value() || taskIter->second.inputRequests->empty())
  {
    // Nothing outstanding: every received key is ignored.
    if (inputResponses.is_object())
    {
      for (const auto &entry : inputResponses.object_range())
      {
        updateResult.ignoredKeys.emplace_back(entry.key());
      }
    }
    updateResult.allOutstandingSatisfied = true;
    updateResult.task = Impl::toPublicTask(taskIter->second);
    updateResult.revision = taskIter->second.revision;
    return updateResult;
  }

  if (!inputResponses.is_object())
  {
    updateResult.error = TaskStoreError::kInvalidTransition;
    updateResult.errorMessage = "inputResponses must be an object";
    updateResult.task = taskIter->second.task;
    return updateResult;
  }

  bool appliedAny = false;
  jsonrpc::JsonValue &outstanding = *taskIter->second.inputRequests;
  for (const auto &entry : inputResponses.object_range())
  {
    const std::string key = std::string(entry.key());
    if (!outstanding.contains(key))
    {
      updateResult.ignoredKeys.push_back(key);
      continue;
    }

    outstanding.erase(key);
    if (!taskIter->second.collectedResponses.has_value())
    {
      taskIter->second.collectedResponses = jsonrpc::JsonValue::object();
    }
    (*taskIter->second.collectedResponses)[key] = entry.value();
    appliedAny = true;
  }

  if (appliedAny)
  {
    ++taskIter->second.revision;
    taskIter->second.task.lastUpdatedAt = detail::toIso8601Utc(impl_->nowSystem());
    if (outstanding.empty())
    {
      updateResult.allOutstandingSatisfied = true;
      impl_->condition.notify_all();
    }
  }

  updateResult.task = Impl::toPublicTask(taskIter->second);
  updateResult.revision = taskIter->second.revision;
  return updateResult;
}

auto InMemoryTaskStore::waitForTaskInput(std::string_view taskId, const std::optional<std::string> &authContext) -> TaskInputResult
{
  std::unique_lock<std::mutex> lock(impl_->mutex);

  while (true)
  {
    impl_->purgeExpiredLocked();

    const auto taskIter = impl_->tasks.find(std::string(taskId));
    if (taskIter == impl_->tasks.end())
    {
      TaskInputResult result;
      result.error = TaskStoreError::kNotFound;
      return result;
    }

    if (!Impl::checkAccess(taskIter->second, authContext))
    {
      TaskInputResult result;
      result.error = TaskStoreError::kAccessDenied;
      return result;
    }

    TaskInputResult result;
    result.error = TaskStoreError::kNone;
    result.task = Impl::toPublicTask(taskIter->second);
    result.requestState = taskIter->second.requestState;
    if (taskIter->second.collectedResponses.has_value() && !taskIter->second.collectedResponses->empty())
    {
      result.inputResponses = *taskIter->second.collectedResponses;
    }

    // Return once the task leaves `input_required` or has no outstanding
    // requests left to satisfy.
    if (taskIter->second.task.status != TaskStatus::kInputRequired || !taskIter->second.inputRequests.has_value() || taskIter->second.inputRequests->empty())
    {
      return result;
    }

    // Waits for a store change; with the system clock until the task expires
    // at the latest. A custom clock cannot drive timed waits, so expiry is then
    // evaluated by the next store operation (which notifies waiters).
    const std::optional<std::chrono::system_clock::time_point> deadline = taskIter->second.expiresAt;
    if (deadline.has_value() && !impl_->options.clock)
    {
      impl_->condition.wait_until(lock, *deadline);
    }
    else
    {
      impl_->condition.wait(lock);
    }
  }
}

auto TaskStore::onTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext, ::mcp::detail::Completion<TaskTerminalResult> completion) -> void
{
  // A store that does not override keeps the blocking behaviour: the caller
  // waits on waitForTaskTerminal() and the completion runs on its thread.
  completion.complete(waitForTaskTerminal(taskId, authContext));
}

auto TaskStore::setTaskInputRequired(std::string_view /*taskId*/,
                                     jsonrpc::JsonValue /*inputRequests*/,  // NOLINT(performance-unnecessary-value-param)
                                     std::optional<std::string> /*requestState*/,  // NOLINT(performance-unnecessary-value-param)
                                     std::optional<std::string> /*statusMessage*/,  // NOLINT(performance-unnecessary-value-param)
                                     const std::optional<std::string> & /*authContext*/) -> TaskRecordResult
{
  TaskRecordResult result;
  result.error = TaskStoreError::kUnsupported;
  result.errorMessage = "Task store does not support the modern tasks extension input flow";
  return result;
}

auto TaskStore::applyTaskInputResponses(std::string_view /*taskId*/, const jsonrpc::JsonValue & /*inputResponses*/, const std::optional<std::string> & /*authContext*/)
  -> TaskInputUpdateResult
{
  TaskInputUpdateResult result;
  result.error = TaskStoreError::kUnsupported;
  result.errorMessage = "Task store does not support the modern tasks extension input flow";
  return result;
}

auto TaskStore::waitForTaskInput(std::string_view /*taskId*/, const std::optional<std::string> & /*authContext*/) -> TaskInputResult
{
  TaskInputResult result;
  result.error = TaskStoreError::kUnsupported;
  result.errorMessage = "Task store does not support the modern tasks extension input flow";
  return result;
}

auto TaskStore::updateTaskMetadata(std::string_view /*taskId*/, const TaskMetadataUpdate & /*update*/, const std::optional<std::string> & /*authContext*/) -> TaskRecordResult
{
  TaskRecordResult result;
  result.error = TaskStoreError::kUnsupported;
  result.errorMessage = "Task store does not support task metadata updates";
  return result;
}

auto InMemoryTaskStore::updateTaskMetadata(std::string_view taskId, const TaskMetadataUpdate &update, const std::optional<std::string> &authContext) -> TaskRecordResult
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->purgeExpiredLocked();

  const auto taskIter = impl_->tasks.find(std::string(taskId));
  if (taskIter == impl_->tasks.end())
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kNotFound;
    return result;
  }

  if (!Impl::checkAccess(taskIter->second, authContext))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kAccessDenied;
    return result;
  }

  Impl::StoredTask &stored = taskIter->second;
  if (isTerminalTaskStatus(stored.task.status))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kTerminalImmutable;
    result.task = stored.task;
    return result;
  }

  if (update.ttl.has_value() && update.ttl->has_value() && (**update.ttl < 0 || **update.ttl > impl_->options.maxTaskTtlMilliseconds))
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kLimitExceeded;
    result.errorMessage = std::string("Task ttl must be between 0 and ") + std::to_string(impl_->options.maxTaskTtlMilliseconds) + " milliseconds";
    result.task = stored.task;
    return result;
  }

  if (update.statusMessage.has_value())
  {
    stored.task.statusMessage = *update.statusMessage;
  }

  if (update.pollInterval.has_value())
  {
    stored.task.pollInterval = *update.pollInterval;
  }

  if (update.ttl.has_value())
  {
    // ttlMs counts from createdAt (tasks.md "Tasks").
    stored.task.ttl = *update.ttl;
    stored.expiresAt.reset();
    if (update.ttl->has_value())
    {
      stored.expiresAt = stored.createdAtTime + std::chrono::milliseconds(**update.ttl);
    }
  }

  stored.task.lastUpdatedAt = detail::toIso8601Utc(impl_->nowSystem());

  ++stored.revision;
  TaskRecordResult result;
  result.error = TaskStoreError::kNone;
  result.task = Impl::toPublicTask(stored);
  result.revision = stored.revision;
  impl_->condition.notify_all();
  return result;
}

auto InMemoryTaskStore::waitForTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext) -> TaskTerminalResult
{
  std::unique_lock<std::mutex> lock(impl_->mutex);

  while (true)
  {
    impl_->purgeExpiredLocked();

    const auto taskIter = impl_->tasks.find(std::string(taskId));
    if (taskIter == impl_->tasks.end())
    {
      TaskTerminalResult result;
      result.error = TaskStoreError::kNotFound;
      return result;
    }

    if (!Impl::checkAccess(taskIter->second, authContext))
    {
      TaskTerminalResult result;
      result.error = TaskStoreError::kAccessDenied;
      return result;
    }

    if (isTerminalTaskStatus(taskIter->second.task.status))
    {
      TaskTerminalResult terminalResult;
      terminalResult.error = TaskStoreError::kNone;
      terminalResult.task = taskIter->second.task;
      terminalResult.result = taskIter->second.result;
      terminalResult.errorPayload = taskIter->second.errorPayload;

      if (!terminalResult.result.has_value() && !terminalResult.errorPayload.has_value())
      {
        terminalResult.errorPayload = detail::makeInternalError("Task reached a terminal state without a stored result payload");
      }

      return terminalResult;
    }

    // Waits for a store change, as in waitForTaskInput.
    const std::optional<std::chrono::system_clock::time_point> deadline = taskIter->second.expiresAt;
    if (deadline.has_value() && !impl_->options.clock)
    {
      impl_->condition.wait_until(lock, *deadline);
    }
    else
    {
      impl_->condition.wait(lock);
    }
  }
}

auto InMemoryTaskStore::onTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext, ::mcp::detail::Completion<TaskTerminalResult> completion) -> void
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->purgeExpiredLocked();

  const auto taskIter = impl_->tasks.find(std::string(taskId));
  if (taskIter == impl_->tasks.end())
  {
    TaskTerminalResult result;
    result.error = TaskStoreError::kNotFound;
    completion.complete(result);
    return;
  }

  if (!Impl::checkAccess(taskIter->second, authContext))
  {
    TaskTerminalResult result;
    result.error = TaskStoreError::kAccessDenied;
    completion.complete(result);
    return;
  }

  if (isTerminalTaskStatus(taskIter->second.task.status))
  {
    completion.complete(Impl::terminalResultFor(taskIter->second));
    return;
  }

  impl_->terminalWaiters[std::string(taskId)].push_back(std::move(completion));
}

TaskReceiver::TaskReceiver(std::shared_ptr<TaskStore> store, std::optional<std::int64_t> defaultPollInterval, std::size_t listPageSize)
  : store_(std::move(store))
  , defaultPollInterval_(defaultPollInterval)
  , listPageSize_(listPageSize)
{
  if (!store_)
  {
    throw std::invalid_argument("TaskReceiver requires a non-null TaskStore");
  }
}

auto TaskReceiver::setStatusObserver(TaskStatusObserver observer) -> void
{
  statusObserver_ = std::move(observer);
}

auto TaskReceiver::setErrorReporter(sdk::ErrorReporter reporter) -> void
{
  sdk::ErrorReporter previous;
  {
    const std::scoped_lock lock(cancellationMutex_);
    previous = std::move(errorReporter_);
    errorReporter_ = std::move(reporter);
  }
}

auto TaskReceiver::createTask(const jsonrpc::RequestContext &context, const TaskAugmentationRequest &augmentation, std::optional<std::string> statusMessage) -> CreateTaskResult
{
  TaskCreateOptions createOptions;
  if (augmentation.ttlProvided)
  {
    createOptions.ttl = augmentation.ttl;
  }
  createOptions.statusMessage = std::move(statusMessage);
  return createTask(context, std::move(createOptions));
}

auto TaskReceiver::createTask(const jsonrpc::RequestContext &context, TaskCreateOptions options) -> CreateTaskResult
{
  if (!options.pollInterval.has_value())
  {
    options.pollInterval = defaultPollInterval_;
  }
  options.authContext = authContextForRequest(context);

  TaskRecordResult createResult = store_->createTask(std::move(options));
  if (createResult.error != TaskStoreError::kNone)
  {
    if (createResult.errorMessage.has_value())
    {
      throw std::runtime_error(*createResult.errorMessage);
    }

    throw std::runtime_error(detail::taskStoreErrorMessage(createResult.error));
  }

  // The store holds the task from here on: nothing below may allocate (and
  // throw), or the caller would see a failure while the task stays working.
  CreateTaskResult response;
  response.task = std::move(createResult.task);
  return response;
}

auto TaskReceiver::updateTaskMetadata(const jsonrpc::RequestContext &context, std::string_view taskId, const TaskMetadataUpdate &update) -> TaskRecordResult
{
  const TaskRecordResult result = store_->updateTaskMetadata(taskId, update, authContextForRequest(context));
  notifyStatusObserver(context, result);
  return result;
}

struct TaskReceiver::CancellationState
{
  mutable std::mutex mutex;
  mutable std::condition_variable condition;
  bool raised = false;
  std::vector<std::function<void()>> callbacks;
};

auto TaskReceiver::cancellationState(std::string_view taskId) const -> std::shared_ptr<CancellationState>
{
  const std::scoped_lock lock(cancellationMutex_);
  const auto entry = cancellations_.find(std::string(taskId));
  return entry == cancellations_.end() ? nullptr : entry->second;
}

auto TaskReceiver::trackCancellation(std::string_view taskId) -> void
{
  const std::scoped_lock lock(cancellationMutex_);
  cancellations_.try_emplace(std::string(taskId), std::make_shared<CancellationState>());
}

auto TaskReceiver::releaseCancellation(std::string_view taskId) -> void
{
  const std::scoped_lock lock(cancellationMutex_);
  try
  {
    cancellations_.erase(std::string(taskId));
  }
  catch (const std::bad_alloc &)
  {
    for (auto it = cancellations_.begin(); it != cancellations_.end(); ++it)
    {
      if (it->first == taskId)
      {
        cancellations_.erase(it);
        break;
      }
    }
  }
}

auto TaskReceiver::isCancellationRequested(std::string_view taskId) const -> bool
{
  const std::shared_ptr<CancellationState> state = cancellationState(taskId);
  if (!state)
  {
    return false;
  }

  const std::scoped_lock lock(state->mutex);
  return state->raised;
}

auto TaskReceiver::waitForCancellation(std::string_view taskId, std::chrono::milliseconds timeout) const -> bool
{
  const std::shared_ptr<CancellationState> state = cancellationState(taskId);
  if (!state)
  {
    return false;
  }

  std::unique_lock<std::mutex> lock(state->mutex);
  return state->condition.wait_for(lock, timeout, [&state]() -> bool { return state->raised; });
}

auto TaskReceiver::onCancellation(std::string_view taskId, std::function<void()> callback) -> bool
{
  const std::shared_ptr<CancellationState> state = cancellationState(taskId);
  if (!state || !callback)
  {
    return false;
  }

  {
    const std::scoped_lock lock(state->mutex);
    if (!state->raised)
    {
      state->callbacks.push_back(std::move(callback));
      return true;
    }
  }

  sdk::ErrorReporter errorReporter;
  {
    const std::scoped_lock lock(cancellationMutex_);
    errorReporter = errorReporter_;
  }
  try
  {
    callback();
  }
  catch (...)
  {
    sdk::reportCurrentException(errorReporter, "TaskReceiver::onCancellation");
  }
  return true;
}

auto TaskReceiver::raiseCancellation(std::string_view taskId) -> void
{
  const std::shared_ptr<CancellationState> state = cancellationState(taskId);
  if (!state)
  {
    return;
  }

  std::vector<std::function<void()>> callbacks;
  {
    const std::scoped_lock lock(state->mutex);
    if (state->raised)
    {
      return;
    }
    state->raised = true;
    callbacks.swap(state->callbacks);
  }
  state->condition.notify_all();

  sdk::ErrorReporter errorReporter;
  {
    const std::scoped_lock lock(cancellationMutex_);
    errorReporter = errorReporter_;
  }

  for (const std::function<void()> &callback : callbacks)
  {
    try
    {
      callback();
    }
    catch (...)
    {
      sdk::reportCurrentException(errorReporter, "TaskReceiver::raiseCancellation");
    }
  }
}

auto TaskReceiver::updateTaskStatus(const jsonrpc::RequestContext &context, std::string_view taskId, TaskStatus status, std::optional<std::string> statusMessage)
  -> TaskRecordResult
{
  const TaskRecordResult result = store_->updateTaskStatus(taskId, status, std::move(statusMessage), authContextForRequest(context));
  notifyStatusObserver(context, result);
  return result;
}

auto TaskReceiver::completeTaskWithResponse(const jsonrpc::RequestContext &context,
                                            std::string_view taskId,
                                            const jsonrpc::Response &response,
                                            TaskStatus successStatus,
                                            std::optional<std::string> statusMessage) -> TaskRecordResult
{
  TaskRecordResult mutationResult;
  if (std::holds_alternative<jsonrpc::SuccessResponse>(response))
  {
    const auto &successResponse = std::get<jsonrpc::SuccessResponse>(response);
    mutationResult = store_->setTaskResult(taskId, successStatus, std::move(statusMessage), successResponse.result, authContextForRequest(context));
  }
  else
  {
    const auto &errorResponse = std::get<jsonrpc::ErrorResponse>(response);
    mutationResult = store_->setTaskError(taskId, TaskStatus::kFailed, std::move(statusMessage), errorResponse.error, authContextForRequest(context));
  }

  notifyStatusObserver(context, mutationResult);
  return mutationResult;
}

auto TaskReceiver::cancelTask(const jsonrpc::RequestContext &context,
                              std::string_view taskId,
                              // NOLINTNEXTLINE(performance-unnecessary-value-param)
                              std::optional<std::string> statusMessage,
                              // NOLINTNEXTLINE(performance-unnecessary-value-param)
                              std::optional<JsonRpcError> cancellationError) -> TaskRecordResult
{
  const JsonRpcError effectiveError = cancellationError.value_or(detail::defaultCancellationError(statusMessage));
  const TaskRecordResult result = store_->cancelTask(taskId, std::move(statusMessage), effectiveError, authContextForRequest(context));
  if (result.error == TaskStoreError::kNone)
  {
    raiseCancellation(taskId);
  }
  notifyStatusObserver(context, result);
  return result;
}

auto TaskReceiver::handleTasksGetRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  std::string parseError;
  const auto taskId = detail::parseTaskIdFromRequestParams(request, &parseError);
  if (!taskId.has_value())
  {
    return detail::makeInvalidParamsResponse(request.id, parseError);
  }

  const TaskRecordResult taskResult = store_->getTask(*taskId, authContextForRequest(context));
  if (taskResult.error != TaskStoreError::kNone)
  {
    return detail::makeInvalidParamsResponse(request.id, "Failed to retrieve task: Task not found");
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = taskToJson(taskResult.task);
  return response;
}

auto TaskReceiver::handleTasksResultRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  std::string parseError;
  const auto taskId = detail::parseTaskIdFromRequestParams(request, &parseError);
  if (!taskId.has_value())
  {
    return detail::makeInvalidParamsResponse(request.id, parseError);
  }

  const TaskTerminalResult terminalResult = store_->waitForTaskTerminal(*taskId, authContextForRequest(context));
  return tasksResultResponse(request.id, *taskId, terminalResult);
}

auto TaskReceiver::handleTasksResultRequestAsync(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, ::mcp::detail::Completion<jsonrpc::Response> completion)
  -> void
{
  std::string parseError;
  const auto taskId = detail::parseTaskIdFromRequestParams(request, &parseError);
  if (!taskId.has_value())
  {
    completion.complete(detail::makeInvalidParamsResponse(request.id, parseError));
    return;
  }

  const jsonrpc::RequestId requestId = request.id;
  const auto sharedCompletion = std::make_shared<::mcp::detail::Completion<jsonrpc::Response>>(std::move(completion));
  store_->onTaskTerminal(*taskId,
                         authContextForRequest(context),
                         ::mcp::detail::Completion<TaskTerminalResult>(
                           [sharedCompletion, requestId, taskId = *taskId](::mcp::detail::Completion<TaskTerminalResult>::Result result) -> void
                           {
                             if (std::holds_alternative<::mcp::detail::Completion<TaskTerminalResult>::Error>(result))
                             {
                               // The store was destroyed while the request waited: the captured
                               // completion is dropped with this handler, and its own drop path
                               // answers the request.
                               return;
                             }
                             (*sharedCompletion).complete(tasksResultResponse(requestId, taskId, std::get<TaskTerminalResult>(result)));
                           }));
}

auto TaskReceiver::handleTasksListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  std::optional<std::string> cursor;
  if (request.params.has_value())
  {
    if (!request.params->is_object())
    {
      return detail::makeInvalidParamsResponse(request.id, "tasks/list requires params to be an object when provided");
    }

    const jsonrpc::JsonValue &params = *request.params;
    if (params.contains("cursor"))
    {
      if (!params["cursor"].is_string())
      {
        return detail::makeInvalidParamsResponse(request.id, "tasks/list requires params.cursor to be a string");
      }

      cursor = params["cursor"].as<std::string>();
    }
  }

  const std::vector<Task> tasks = store_->listTasks(authContextForRequest(context));
  const auto pagination = detail::paginate(cursor, tasks.size(), listPageSize_);
  if (!pagination.has_value())
  {
    return detail::makeInvalidParamsResponse(request.id, "Invalid tasks/list cursor");
  }

  jsonrpc::JsonValue tasksJson = jsonrpc::JsonValue::array();
  for (std::size_t index = pagination->startIndex; index < pagination->endIndex; ++index)
  {
    tasksJson.push_back(taskToJson(tasks[index]));
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();
  response.result["tasks"] = std::move(tasksJson);
  if (pagination->nextCursor.has_value())
  {
    response.result["nextCursor"] = *pagination->nextCursor;
  }

  return response;
}

auto TaskReceiver::handleTasksCancelRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  std::string parseError;
  const auto taskId = detail::parseTaskIdFromRequestParams(request, &parseError);
  if (!taskId.has_value())
  {
    return detail::makeInvalidParamsResponse(request.id, parseError);
  }

  const TaskRecordResult cancellationResult = cancelTask(context, *taskId);
  if (cancellationResult.error == TaskStoreError::kTerminalImmutable)
  {
    return detail::makeInvalidParamsResponse(request.id, "Cannot cancel task: already in terminal status '" + std::string(toString(cancellationResult.task.status)) + "'");
  }

  if (cancellationResult.error != TaskStoreError::kNone)
  {
    return detail::makeInvalidParamsResponse(request.id, "Failed to cancel task: Task not found");
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = taskToJson(cancellationResult.task);
  return response;
}

auto TaskReceiver::rememberNotifiedTaskStateLocked(const std::string &taskId, NotifiedTaskState state) -> void
{
  constexpr std::size_t kRememberedTasks = 4096;
  if (notifiedTaskOrder_.size() >= kRememberedTasks)
  {
    notifiedTaskStates_.erase(notifiedTaskOrder_.front());
    notifiedTaskOrder_.pop_front();
  }
  notifiedTaskOrder_.push_back(taskId);
  notifiedTaskStates_.emplace(taskId, std::move(state));
}

auto TaskReceiver::notifyStatusObserver(const jsonrpc::RequestContext &context, const TaskRecordResult &result) -> void
{
  if (!statusObserver_ || result.error != TaskStoreError::kNone)
  {
    return;
  }

  // A mutation and its notification are not one atomic step: two threads that change the
  // same task (a tasks/update handler and the task's worker) can arrive here in the opposite
  // order. Deliveries are serialized in mutation order, and each one reports the task as the
  // store holds it now, so a subscriber never receives an older state after a newer one.
  bool becomeDrainer = false;
  {
    const std::scoped_lock lock(statusNotifyMutex_);
    const TaskRecordResult current = store_->getTask(result.task.taskId, authContextForRequest(context));
    const bool haveCurrent = current.error == TaskStoreError::kNone;
    const Task &task = haveCurrent ? current.task : result.task;
    const std::uint64_t revision = haveCurrent ? current.revision : result.revision;

    // Track per-task notification progress. Stores that populate a monotonic
    // revision let us detect every sub-second mutation while still dropping stale
    // or already-reported states (even if the task expired before getTask).
    // Custom stores that leave revision == 0 fall back to a full state
    // fingerprint covering status, statusMessage, lastUpdatedAt, ttl,
    // pollInterval, inputRequests, result and error, plus a sticky terminal flag.
    const bool terminal = isTerminalTaskStatus(task.status);
    const auto known = notifiedTaskStates_.find(task.taskId);
    if (revision > 0)
    {
      if (known == notifiedTaskStates_.end())
      {
        rememberNotifiedTaskStateLocked(task.taskId, NotifiedTaskState {revision, {}, terminal});
      }
      else
      {
        if (revision <= known->second.revision)
        {
          return;
        }
        known->second.revision = revision;
        known->second.fingerprint.clear();
        known->second.terminal = known->second.terminal || terminal;
      }
    }
    else
    {
      std::string fingerprint = detail::buildTaskNotificationFingerprint(task);
      if (known == notifiedTaskStates_.end())
      {
        rememberNotifiedTaskStateLocked(task.taskId, NotifiedTaskState {0, std::move(fingerprint), terminal});
      }
      else
      {
        if (known->second.revision > 0 || known->second.terminal || known->second.fingerprint == fingerprint)
        {
          return;
        }
        known->second.fingerprint = std::move(fingerprint);
        known->second.terminal = terminal;
      }
    }

    // Queue the notification instead of calling the sink here. The observer can block
    // (a peer that does not read), and the delivery must not hold this lock: the first
    // thread to queue becomes the drainer and delivers the queue in mutation order.
    statusNotifyQueue_.push_back(PendingStatusNotification {context, task});
    if (!statusNotifyDraining_)
    {
      statusNotifyDraining_ = true;
      becomeDrainer = true;
    }
  }

  if (becomeDrainer)
  {
    drainStatusNotifications();
  }
}

auto TaskReceiver::drainStatusNotifications() -> void
{
  while (true)
  {
    PendingStatusNotification pending;
    {
      const std::scoped_lock lock(statusNotifyMutex_);
      if (statusNotifyQueue_.empty())
      {
        statusNotifyDraining_ = false;
        return;
      }
      pending = std::move(statusNotifyQueue_.front());
      statusNotifyQueue_.pop_front();
    }
    // The sink runs outside statusNotifyMutex_: a blocked peer delays this drainer
    // only, never another task's mutation, a cancel, or Server::stop.
    statusObserver_(pending.context, pending.task);
  }
}

auto TaskReceiver::requestTaskInput(const jsonrpc::RequestContext &context,
                                    std::string_view taskId,
                                    jsonrpc::JsonValue inputRequests,
                                    std::optional<std::string> requestState,
                                    std::optional<std::string> statusMessage) -> TaskRecordResult
{
  const TaskRecordResult result = store_->setTaskInputRequired(taskId, std::move(inputRequests), std::move(requestState), std::move(statusMessage), authContextForRequest(context));
  notifyStatusObserver(context, result);
  return result;
}

auto TaskReceiver::waitForTaskInput(const jsonrpc::RequestContext &context, std::string_view taskId) -> TaskInputResult
{
  return store_->waitForTaskInput(taskId, authContextForRequest(context));
}

auto TaskReceiver::handleTasksGetRequestModern(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!hasTaskExtensionDeclaration(request))
  {
    return jsonrpc::makeErrorResponse(makeMissingTaskExtensionCapabilityError(), request.id);
  }

  std::string parseError;
  const auto taskId = detail::parseTaskIdFromRequestParams(request, &parseError);
  if (!taskId.has_value())
  {
    return detail::makeInvalidParamsResponse(request.id, parseError);
  }

  const TaskRecordResult taskResult = store_->getTask(*taskId, authContextForRequest(context));
  if (taskResult.error != TaskStoreError::kNone)
  {
    return detail::makeInvalidParamsResponse(request.id, "Failed to retrieve task: Task not found");
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = detailedTaskToJson(taskResult.task);
  response.result["resultType"] = std::string(kTaskResultTypeComplete);
  return response;
}

auto TaskReceiver::handleTasksUpdateRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!hasTaskExtensionDeclaration(request))
  {
    return jsonrpc::makeErrorResponse(makeMissingTaskExtensionCapabilityError(), request.id);
  }

  std::string parseError;
  const auto taskId = detail::parseTaskIdFromRequestParams(request, &parseError);
  if (!taskId.has_value())
  {
    return detail::makeInvalidParamsResponse(request.id, parseError);
  }

  if (!request.params.has_value() || !request.params->is_object() || !(*request.params).contains("inputResponses") || !(*request.params)["inputResponses"].is_object())
  {
    return detail::makeInvalidParamsResponse(request.id, "tasks/update requires params.inputResponses to be an object");
  }

  const TaskRecordResult current = store_->getTask(*taskId, authContextForRequest(context));
  if (current.error != TaskStoreError::kNone)
  {
    return detail::makeInvalidParamsResponse(request.id, "Failed to update task: Task not found");
  }

  // tasks.md "Task Update Requests": keys that are not outstanding,
  // "including keys that were never issued", are ignored whatever their
  // value; the value of an outstanding key must be an InputResponse.
  // Never destroyed, like every process-wide validator: while the process exits it validates against a definition
  // compiled before while the bounded compiled-schema cache still holds it. A definition the cache has evicted, like
  // one never compiled, needs a compile, which is refused once the schema library's statics are being destroyed.
  static const schema::Validator *const inputResponseValidator = std::make_unique<const schema::Validator>(schema::Validator::loadTasksExtensionSchema()).release();
  const jsonrpc::JsonValue &received = (*request.params)["inputResponses"];
  const std::optional<jsonrpc::JsonValue> &outstanding = current.task.inputRequests;
  jsonrpc::JsonValue accepted = jsonrpc::JsonValue::object();
  for (const auto &entry : received.object_range())
  {
    if (!outstanding.has_value() || !outstanding->is_object() || !outstanding->contains(entry.key()))
    {
      continue;
    }

    if (!inputResponseValidator->validateInstance(entry.value(), "InputResponse").valid)
    {
      return detail::makeInvalidParamsResponse(request.id, "tasks/update: the response to input request '" + std::string(entry.key()) + "' is not a valid InputResponse");
    }
    accepted[entry.key()] = entry.value();
  }

  const TaskInputUpdateResult updateResult = store_->applyTaskInputResponses(*taskId, accepted, authContextForRequest(context));
  if (updateResult.error != TaskStoreError::kNone)
  {
    return detail::makeInvalidParamsResponse(request.id, "Failed to update task: Task not found");
  }

  // Subscribers hear about a change only: an update that applied no
  // response leaves the task as it was. An update that answered the last
  // outstanding request is not reported either: it would show
  // `input_required` with nothing to answer, and the status change that
  // follows once the task continues is reported anyway.
  if (updateResult.ignoredKeys.size() < accepted.size() && !updateResult.allOutstandingSatisfied)
  {
    TaskRecordResult observerResult;
    observerResult.task = updateResult.task;
    observerResult.revision = updateResult.revision;
    notifyStatusObserver(context, observerResult);
  }

  return makeTaskUpdateCancellationAckResponse(request.id);
}

auto TaskReceiver::handleTasksCancelRequestModern(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!hasTaskExtensionDeclaration(request))
  {
    return jsonrpc::makeErrorResponse(makeMissingTaskExtensionCapabilityError(), request.id);
  }

  std::string parseError;
  const auto taskId = detail::parseTaskIdFromRequestParams(request, &parseError);
  if (!taskId.has_value())
  {
    return detail::makeInvalidParamsResponse(request.id, parseError);
  }

  // tasks/cancel is an idempotent acknowledgement (tasks.md "Task
  // Cancellation"): a task that already reached a terminal status is
  // acknowledged too; only an unknown or foreign task is an error.
  const TaskRecordResult cancellationResult = cancelTask(context, *taskId);
  if (cancellationResult.error != TaskStoreError::kNone && cancellationResult.error != TaskStoreError::kTerminalImmutable)
  {
    return detail::makeInvalidParamsResponse(request.id, "Failed to cancel task: Task not found");
  }

  return makeTaskUpdateCancellationAckResponse(request.id);
}

}  // namespace mcp::util
