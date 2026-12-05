// Coverage-targeted suite: task-store edge/error paths (src/util/tasks.cpp).
// Drives the public TaskStore / InMemoryTaskStore / TaskReceiver APIs through
// the error and edge branches: status parsing, augmentation validation,
// access-denied / not-found / terminal-immutable store branches, the modern
// input-request lifecycle, expiry sweeps, pagination cursor parsing, and the
// base TaskStore `kUnsupported` defaults.
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/util/all.hpp>

namespace
{

using namespace mcp::util;
using mcp::JsonRpcError;
using mcp::JsonRpcErrorCode;
using mcp::jsonrpc::ErrorResponse;
using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Request;
using mcp::jsonrpc::RequestContext;
using mcp::jsonrpc::Response;
using mcp::jsonrpc::SuccessResponse;

auto makeTaskRequest(std::string method, std::int64_t requestId, std::optional<std::string> taskId) -> Request
{
  Request request;
  request.id = requestId;
  request.method = std::move(method);
  request.params = JsonValue::object();
  if (taskId.has_value())
  {
    (*request.params)["taskId"] = std::move(*taskId);
  }
  return request;
}

auto makeInputRequests() -> JsonValue
{
  JsonValue inputRequests = JsonValue::object();
  inputRequests["name"] = JsonValue::object();
  inputRequests["name"]["method"] = "elicitation/create";
  inputRequests["name"]["params"] = JsonValue::object();
  inputRequests["name"]["params"]["message"] = "Please enter your name.";
  return inputRequests;
}

auto makeObject(std::initializer_list<const char *> keys) -> JsonValue
{
  JsonValue object = JsonValue::object();
  for (const char *key : keys)
  {
    object[key] = JsonValue::object();
  }
  return object;
}

auto createWorkingTask(TaskStore &store, std::optional<std::string> authContext = std::nullopt) -> std::string
{
  TaskCreateOptions options;
  options.authContext = std::move(authContext);
  const TaskRecordResult created = store.createTask(std::move(options));
  REQUIRE(created.error == TaskStoreError::kNone);
  return created.task.taskId;
}

auto makeError(std::int32_t code, std::string message) -> JsonRpcError
{
  JsonRpcError error;
  error.code = code;
  error.message = std::move(message);
  return error;
}

auto deadlinePoll(std::chrono::milliseconds budget, const std::function<bool()> &predicate) -> bool
{
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (std::chrono::steady_clock::now() < deadline)
  {
    if (predicate())
    {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }

  return predicate();
}

// Invokes `action`, expecting a std::runtime_error, and returns its what().
template<typename Action>
auto thrownMessage(Action &&action) -> std::string
{
  try
  {
    action();
  }
  catch (const std::runtime_error &error)
  {
    return error.what();
  }

  return "<no exception thrown>";
}

// Minimal TaskStore that implements only the legacy pure virtuals, so the
// modern input-request operations fall through to the base-class
// `kUnsupported` defaults.
class LegacyOnlyTaskStore final : public TaskStore
{
public:
  mutable TaskStoreError createError = TaskStoreError::kNone;
  mutable std::optional<std::string> createErrorMessage;

  auto createTask(TaskCreateOptions options) -> TaskRecordResult override
  {
    TaskRecordResult result;
    result.error = createError;
    result.errorMessage = createErrorMessage;
    if (createError == TaskStoreError::kNone)
    {
      result.task.taskId = "legacy-task";
      result.task.status = TaskStatus::kWorking;
    }
    return result;
  }

  auto getTask(std::string_view, const std::optional<std::string> &) -> TaskRecordResult override
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kNotFound;
    return result;
  }

  auto listTasks(const std::optional<std::string> &) -> std::vector<Task> override { return {}; }

  auto updateTaskStatus(std::string_view, TaskStatus, std::optional<std::string>, const std::optional<std::string> &) -> TaskRecordResult override
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kNotFound;
    return result;
  }

  auto setTaskResult(std::string_view, TaskStatus, std::optional<std::string>, JsonValue, const std::optional<std::string> &) -> TaskRecordResult override
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kNotFound;
    return result;
  }

  auto setTaskError(std::string_view, TaskStatus, std::optional<std::string>, JsonRpcError, const std::optional<std::string> &) -> TaskRecordResult override
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kNotFound;
    return result;
  }

  auto cancelTask(std::string_view, std::optional<std::string>, JsonRpcError, const std::optional<std::string> &) -> TaskRecordResult override
  {
    TaskRecordResult result;
    result.error = TaskStoreError::kNotFound;
    return result;
  }

  auto waitForTaskTerminal(std::string_view, const std::optional<std::string> &) -> TaskTerminalResult override
  {
    TaskTerminalResult result;
    result.error = TaskStoreError::kNotFound;
    return result;
  }
};

auto augmentationWithTtl(const JsonValue &ttl, std::string *errorMessage) -> TaskAugmentationRequest
{
  JsonValue params = JsonValue::object();
  params["task"] = JsonValue::object();
  params["task"]["ttl"] = ttl;
  return parseTaskAugmentation(params, errorMessage);
}

}  // namespace

TEST_CASE("taskStatusFromString accepts every canonical status", "[coverage][tasks][status]")
{
  const auto working = taskStatusFromString("working");
  REQUIRE(working.has_value());
  REQUIRE(*working == TaskStatus::kWorking);

  const auto inputRequired = taskStatusFromString("input_required");
  REQUIRE(inputRequired.has_value());
  REQUIRE(*inputRequired == TaskStatus::kInputRequired);

  const auto completed = taskStatusFromString("completed");
  REQUIRE(completed.has_value());
  REQUIRE(*completed == TaskStatus::kCompleted);

  const auto failed = taskStatusFromString("failed");
  REQUIRE(failed.has_value());
  REQUIRE(*failed == TaskStatus::kFailed);

  const auto cancelled = taskStatusFromString("cancelled");
  REQUIRE(cancelled.has_value());
  REQUIRE(*cancelled == TaskStatus::kCancelled);
}

TEST_CASE("taskStatusFromString rejects invalid status strings", "[coverage][tasks][status]")
{
  REQUIRE_FALSE(taskStatusFromString("").has_value());
  REQUIRE_FALSE(taskStatusFromString("Working").has_value());
  REQUIRE_FALSE(taskStatusFromString("input-required").has_value());
  REQUIRE_FALSE(taskStatusFromString("inputrequired").has_value());
  REQUIRE_FALSE(taskStatusFromString("complete").has_value());
  REQUIRE_FALSE(taskStatusFromString("cancel").has_value());
  REQUIRE_FALSE(taskStatusFromString("expired").has_value());
  REQUIRE_FALSE(taskStatusFromString(" working").has_value());
  REQUIRE_FALSE(taskStatusFromString("WORKING").has_value());

  // toString round-trips only for the accepted vocabulary.
  for (const TaskStatus status : {TaskStatus::kWorking, TaskStatus::kInputRequired, TaskStatus::kCompleted, TaskStatus::kFailed, TaskStatus::kCancelled})
  {
    const auto parsed = taskStatusFromString(toString(status));
    REQUIRE(parsed.has_value());
    REQUIRE(*parsed == status);
  }
}

TEST_CASE("parseDetailedTask rejects malformed task objects", "[coverage][tasks][status][parse]")
{
  REQUIRE_FALSE(parseDetailedTask(JsonValue(42)).has_value());

  JsonValue missingTaskId = JsonValue::object();
  missingTaskId["status"] = "working";
  missingTaskId["createdAt"] = "2026-07-28T00:00:00Z";
  missingTaskId["lastUpdatedAt"] = "2026-07-28T00:00:00Z";
  REQUIRE_FALSE(parseDetailedTask(missingTaskId).has_value());

  JsonValue missingStatus = JsonValue::object();
  missingStatus["taskId"] = "t1";
  missingStatus["createdAt"] = "2026-07-28T00:00:00Z";
  missingStatus["lastUpdatedAt"] = "2026-07-28T00:00:00Z";
  REQUIRE_FALSE(parseDetailedTask(missingStatus).has_value());

  JsonValue unknownStatus = JsonValue::object();
  unknownStatus["taskId"] = "t1";
  unknownStatus["status"] = "exploded";
  unknownStatus["createdAt"] = "2026-07-28T00:00:00Z";
  unknownStatus["lastUpdatedAt"] = "2026-07-28T00:00:00Z";
  REQUIRE_FALSE(parseDetailedTask(unknownStatus).has_value());

  JsonValue missingCreatedAt = JsonValue::object();
  missingCreatedAt["taskId"] = "t1";
  missingCreatedAt["status"] = "working";
  missingCreatedAt["lastUpdatedAt"] = "2026-07-28T00:00:00Z";
  REQUIRE_FALSE(parseDetailedTask(missingCreatedAt).has_value());

  JsonValue missingUpdatedAt = JsonValue::object();
  missingUpdatedAt["taskId"] = "t1";
  missingUpdatedAt["status"] = "working";
  missingUpdatedAt["createdAt"] = "2026-07-28T00:00:00Z";
  REQUIRE_FALSE(parseDetailedTask(missingUpdatedAt).has_value());
}

TEST_CASE("parseDetailedTask restores the failed-task error payload", "[coverage][tasks][parse]")
{
  InMemoryTaskStore store;
  const std::string taskId = createWorkingTask(store);

  JsonRpcError failure = makeError(-32000, "boom");
  failure.data = JsonValue::object();
  (*failure.data)["retryable"] = true;
  const TaskRecordResult failed = store.setTaskError(taskId, TaskStatus::kFailed, std::string("worker died"), std::move(failure), std::nullopt);
  REQUIRE(failed.error == TaskStoreError::kNone);

  const JsonValue encoded = detailedTaskToJson(failed.task);
  REQUIRE(encoded["status"].as<std::string_view>() == "failed");
  REQUIRE(encoded.contains("error"));

  const std::optional<Task> decoded = parseDetailedTask(encoded);
  REQUIRE(decoded.has_value());
  REQUIRE(decoded->status == TaskStatus::kFailed);
  REQUIRE(decoded->statusMessage.has_value());
  REQUIRE(*decoded->statusMessage == "worker died");
  REQUIRE(decoded->error.has_value());
  REQUIRE(decoded->error->code == -32000);
  REQUIRE(decoded->error->message == "boom");
  REQUIRE(decoded->error->data.has_value());
  REQUIRE((*decoded->error->data)["retryable"].as<bool>() == true);
}

TEST_CASE("parseDetailedTask requires a well-formed error object on failed tasks", "[coverage][tasks][parse]")
{
  JsonValue task = JsonValue::object();
  task["taskId"] = "t-err";
  task["status"] = "failed";
  task["createdAt"] = "2026-07-28T00:00:00Z";
  task["lastUpdatedAt"] = "2026-07-28T00:00:00Z";
  task["ttlMs"] = JsonValue::null();
  task["error"] = JsonValue::object();

  // A FailedTask carries a JSON-RPC error with integer code and string
  // message (ext-tasks FailedTask): an empty or wrong-typed one is refused.
  REQUIRE_FALSE(parseDetailedTask(task).has_value());
  task["error"]["code"] = "not-a-number";
  task["error"]["message"] = 7;
  REQUIRE_FALSE(parseDetailedTask(task).has_value());

  // Integer code and message restored, `data` carried.
  task["error"]["code"] = 1234;
  task["error"]["message"] = "detail";
  task["error"]["data"] = JsonValue::object();
  task["error"]["data"]["k"] = "v";
  const std::optional<Task> decoded = parseDetailedTask(task);
  REQUIRE(decoded.has_value());
  REQUIRE(decoded->error->code == 1234);
  REQUIRE(decoded->error->message == "detail");
  REQUIRE((*decoded->error->data)["k"].as<std::string_view>() == "v");
}

TEST_CASE("parseDetailedTask accepts unsigned encodings for ttlMs and pollIntervalMs", "[coverage][tasks][parse]")
{
  JsonValue task = JsonValue::object();
  task["taskId"] = "t-uint";
  task["status"] = "working";
  task["createdAt"] = "2026-07-28T00:00:00Z";
  task["lastUpdatedAt"] = "2026-07-28T00:00:00Z";
  task["ttlMs"] = std::uint64_t {4200};
  task["pollIntervalMs"] = std::uint64_t {75};

  const std::optional<Task> decoded = parseDetailedTask(task);
  REQUIRE(decoded.has_value());
  REQUIRE(decoded->ttl.has_value());
  REQUIRE(*decoded->ttl == 4200);
  REQUIRE(decoded->pollInterval.has_value());
  REQUIRE(*decoded->pollInterval == 75);

  // Signed encodings are preserved as-is.
  task["ttlMs"] = std::int64_t {1500};
  task["pollIntervalMs"] = std::int64_t {10};
  const std::optional<Task> signedDecoded = parseDetailedTask(task);
  REQUIRE(signedDecoded.has_value());
  REQUIRE(*signedDecoded->ttl == 1500);
  REQUIRE(*signedDecoded->pollInterval == 10);

  // Null encodings mean "unset", not a parse failure.
  task["ttlMs"] = JsonValue::null();
  task["pollIntervalMs"] = JsonValue::null();
  const std::optional<Task> nullDecoded = parseDetailedTask(task);
  REQUIRE(nullDecoded.has_value());
  REQUIRE_FALSE(nullDecoded->ttl.has_value());
  REQUIRE_FALSE(nullDecoded->pollInterval.has_value());
}

TEST_CASE("parseDetailedTask rejects non-numeric ttlMs and pollIntervalMs", "[coverage][tasks][parse]")
{
  JsonValue task = JsonValue::object();
  task["taskId"] = "t-bad";
  task["status"] = "working";
  task["createdAt"] = "2026-07-28T00:00:00Z";
  task["lastUpdatedAt"] = "2026-07-28T00:00:00Z";

  task["ttlMs"] = "500";
  REQUIRE_FALSE(parseDetailedTask(task).has_value());
  task.erase("ttlMs");

  task["pollIntervalMs"] = 1.5;
  REQUIRE_FALSE(parseDetailedTask(task).has_value());
}

TEST_CASE("parseTaskAugmentation rejects non-object params and task members", "[coverage][tasks][augmentation]")
{
  std::string errorMessage;

  // Absent params is not an error: no augmentation requested.
  const TaskAugmentationRequest absent = parseTaskAugmentation(std::nullopt, &errorMessage);
  REQUIRE_FALSE(absent.requested);
  REQUIRE(errorMessage.empty());

  const JsonValue arrayParams = JsonValue::array();
  errorMessage.clear();
  const TaskAugmentationRequest arrayResult = parseTaskAugmentation(arrayParams, &errorMessage);
  REQUIRE_FALSE(arrayResult.requested);
  REQUIRE(errorMessage == "Request params must be an object");

  errorMessage.clear();
  const TaskAugmentationRequest nullResult = parseTaskAugmentation(JsonValue::null(), &errorMessage);
  REQUIRE_FALSE(nullResult.requested);
  REQUIRE(errorMessage == "Request params must be an object");

  JsonValue stringTask = JsonValue::object();
  stringTask["task"] = "not-an-object";
  errorMessage.clear();
  const TaskAugmentationRequest stringTaskResult = parseTaskAugmentation(stringTask, &errorMessage);
  REQUIRE_FALSE(stringTaskResult.requested);
  REQUIRE(errorMessage == "params.task must be an object");

  // A `task` key that is absent is simply "no augmentation".
  errorMessage.clear();
  const TaskAugmentationRequest noTask = parseTaskAugmentation(JsonValue::object(), &errorMessage);
  REQUIRE_FALSE(noTask.requested);
  REQUIRE(errorMessage.empty());
}

TEST_CASE("parseTaskAugmentation rejects out-of-range uint64 ttl", "[coverage][tasks][augmentation]")
{
  JsonValue params = JsonValue::object();
  params["task"] = JsonValue::object();
  params["task"]["ttl"] = std::uint64_t {9223372036854775808ULL};  // int64 max + 1

  std::string errorMessage;
  const TaskAugmentationRequest augmentation = parseTaskAugmentation(params, &errorMessage);
  REQUIRE_FALSE(augmentation.requested);
  REQUIRE(errorMessage == "params.task.ttl is out of range");

  // The largest representable value is accepted.
  params["task"]["ttl"] = std::uint64_t {9223372036854775807ULL};
  errorMessage.clear();
  const TaskAugmentationRequest accepted = parseTaskAugmentation(params, &errorMessage);
  REQUIRE(accepted.requested);
  REQUIRE(accepted.ttlProvided);
  REQUIRE(accepted.ttl.has_value());
  REQUIRE(*accepted.ttl == std::numeric_limits<std::int64_t>::max());
  REQUIRE(errorMessage.empty());
}

TEST_CASE("parseTaskAugmentation rejects non-integer and negative ttl", "[coverage][tasks][augmentation]")
{
  std::string errorMessage;

  errorMessage.clear();
  const TaskAugmentationRequest stringTtl = augmentationWithTtl(JsonValue("forever"), &errorMessage);
  REQUIRE_FALSE(stringTtl.requested);
  REQUIRE(errorMessage == "params.task.ttl must be an integer or null");

  errorMessage.clear();
  const TaskAugmentationRequest boolTtl = augmentationWithTtl(JsonValue(true), &errorMessage);
  REQUIRE_FALSE(boolTtl.requested);
  REQUIRE(errorMessage == "params.task.ttl must be an integer or null");

  errorMessage.clear();
  const TaskAugmentationRequest floatTtl = augmentationWithTtl(JsonValue(1.5), &errorMessage);
  REQUIRE_FALSE(floatTtl.requested);
  REQUIRE(errorMessage == "params.task.ttl must be an integer or null");

  errorMessage.clear();
  const TaskAugmentationRequest negative = augmentationWithTtl(std::int64_t {-1}, &errorMessage);
  REQUIRE_FALSE(negative.requested);
  REQUIRE(errorMessage == "params.task.ttl must be greater than or equal to zero");

  errorMessage.clear();
  const TaskAugmentationRequest zero = augmentationWithTtl(std::int64_t {0}, &errorMessage);
  REQUIRE(zero.requested);
  REQUIRE(zero.ttlProvided);
  REQUIRE(zero.ttl.has_value());
  REQUIRE(*zero.ttl == 0);
  REQUIRE(errorMessage.empty());
}

TEST_CASE("parseTaskAugmentation tolerates a null errorMessage slot", "[coverage][tasks][augmentation]")
{
  const JsonValue arrayParams = JsonValue::array();
  const TaskAugmentationRequest rejected = parseTaskAugmentation(arrayParams, nullptr);
  REQUIRE_FALSE(rejected.requested);

  JsonValue stringTask = JsonValue::object();
  stringTask["task"] = 5;
  REQUIRE_FALSE(parseTaskAugmentation(stringTask, nullptr).requested);

  JsonValue overflow = JsonValue::object();
  overflow["task"] = JsonValue::object();
  overflow["task"]["ttl"] = std::uint64_t {18446744073709551615ULL};
  REQUIRE_FALSE(parseTaskAugmentation(overflow, nullptr).requested);

  JsonValue negative = JsonValue::object();
  negative["task"] = JsonValue::object();
  negative["task"]["ttl"] = std::int64_t {-5};
  REQUIRE_FALSE(parseTaskAugmentation(negative, nullptr).requested);
}

TEST_CASE("createTask rejects a negative ttl", "[coverage][tasks][limits]")
{
  InMemoryTaskStore store;

  TaskCreateOptions options;
  options.ttl = -1;
  const TaskRecordResult rejected = store.createTask(std::move(options));
  REQUIRE(rejected.error == TaskStoreError::kLimitExceeded);
  REQUIRE(rejected.errorMessage.has_value());
  REQUIRE(*rejected.errorMessage == "Task ttl must be greater than or equal to zero milliseconds");
  REQUIRE(rejected.task.taskId.empty());

  TaskCreateOptions zeroTtl;
  zeroTtl.ttl = 0;
  const TaskRecordResult accepted = store.createTask(std::move(zeroTtl));
  REQUIRE(accepted.error == TaskStoreError::kNone);
  REQUIRE(accepted.task.ttl.has_value());
  REQUIRE(*accepted.task.ttl == 0);
}

TEST_CASE("createTask enforces the per-auth-context active task limit", "[coverage][tasks][limits]")
{
  InMemoryTaskStoreOptions options;
  options.maxActiveTasksPerAuthContext = 2;
  InMemoryTaskStore store(options);

  const std::string first = createWorkingTask(store, "tenant-a");
  const std::string second = createWorkingTask(store, "tenant-a");

  TaskCreateOptions third;
  third.authContext = "tenant-a";
  const TaskRecordResult rejected = store.createTask(std::move(third));
  REQUIRE(rejected.error == TaskStoreError::kLimitExceeded);
  REQUIRE(rejected.errorMessage.has_value());
  REQUIRE(*rejected.errorMessage == "Active task limit reached for auth context (max 2)");

  // A different auth context has its own budget.
  const std::string otherTenant = createWorkingTask(store, "tenant-b");
  REQUIRE_FALSE(otherTenant.empty());
  REQUIRE(otherTenant != first);
  REQUIRE(otherTenant != second);

  // Terminal tasks free budget for the saturated context.
  JsonValue result = JsonValue::object();
  result["ok"] = true;
  const TaskRecordResult completed = store.setTaskResult(first, TaskStatus::kCompleted, std::nullopt, std::move(result), "tenant-a");
  REQUIRE(completed.error == TaskStoreError::kNone);

  TaskCreateOptions afterRelease;
  afterRelease.authContext = "tenant-a";
  const TaskRecordResult admitted = store.createTask(std::move(afterRelease));
  REQUIRE(admitted.error == TaskStoreError::kNone);
}

TEST_CASE("expiry sweep purges tasks past their ttl from every read path", "[coverage][tasks][expiry]")
{
  InMemoryTaskStore store;

  // Long enough that the task is still there when it is first read, even when this thread
  // is descheduled in between (with 5 ms it had already expired once on a CI runner).
  static constexpr std::int64_t kTtlMilliseconds = 500;
  TaskCreateOptions options;
  options.ttl = kTtlMilliseconds;
  const TaskRecordResult created = store.createTask(std::move(options));
  REQUIRE(created.error == TaskStoreError::kNone);
  const std::string taskId = created.task.taskId;

  REQUIRE(store.getTask(taskId, std::nullopt).error == TaskStoreError::kNone);

  const bool purged = deadlinePoll(std::chrono::seconds(10), [&store, taskId]() -> bool { return store.listTasks(std::nullopt).empty(); });
  REQUIRE(purged);

  REQUIRE(store.getTask(taskId, std::nullopt).error == TaskStoreError::kNotFound);
  REQUIRE(store.updateTaskStatus(taskId, TaskStatus::kCompleted, std::nullopt, std::nullopt).error == TaskStoreError::kNotFound);
  REQUIRE(store.cancelTask(taskId, std::nullopt, makeError(-32600, "x"), std::nullopt).error == TaskStoreError::kNotFound);

  // createTask itself sweeps, so the expired task is gone for good.
  REQUIRE(store.listTasks(std::nullopt).empty());
}

TEST_CASE("updateTaskStatus reports not-found and access-denied", "[coverage][tasks][access]")
{
  InMemoryTaskStore store;
  const std::string taskId = createWorkingTask(store, "owner");

  const TaskRecordResult missing = store.updateTaskStatus("nope", TaskStatus::kCompleted, std::nullopt, std::nullopt);
  REQUIRE(missing.error == TaskStoreError::kNotFound);
  REQUIRE(missing.task.taskId.empty());

  const TaskRecordResult denied = store.updateTaskStatus(taskId, TaskStatus::kCompleted, std::nullopt, "other");
  REQUIRE(denied.error == TaskStoreError::kAccessDenied);

  const TaskRecordResult unboundRead = store.updateTaskStatus(taskId, TaskStatus::kCompleted, std::nullopt, std::nullopt);
  REQUIRE(unboundRead.error == TaskStoreError::kAccessDenied);

  REQUIRE(store.updateTaskStatus(taskId, TaskStatus::kCompleted, std::nullopt, "owner").error == TaskStoreError::kNone);
}

TEST_CASE("setTaskResult reports not-found, access-denied and terminal immutability", "[coverage][tasks][access]")
{
  InMemoryTaskStore store;
  const std::string taskId = createWorkingTask(store, "owner");

  JsonValue payload = JsonValue::object();
  payload["ok"] = true;
  const TaskRecordResult missing = store.setTaskResult("nope", TaskStatus::kCompleted, std::nullopt, payload, std::nullopt);
  REQUIRE(missing.error == TaskStoreError::kNotFound);

  const TaskRecordResult denied = store.setTaskResult(taskId, TaskStatus::kCompleted, std::nullopt, payload, "intruder");
  REQUIRE(denied.error == TaskStoreError::kAccessDenied);

  const TaskRecordResult done = store.setTaskResult(taskId, TaskStatus::kCompleted, std::string("all done"), payload, "owner");
  REQUIRE(done.error == TaskStoreError::kNone);

  const TaskRecordResult late = store.setTaskResult(taskId, TaskStatus::kCompleted, std::nullopt, payload, "owner");
  REQUIRE(late.error == TaskStoreError::kTerminalImmutable);
  REQUIRE(late.task.status == TaskStatus::kCompleted);
}

TEST_CASE("setTaskError reports not-found, access-denied, immutability and bad transitions", "[coverage][tasks][access]")
{
  InMemoryTaskStore store;
  const std::string taskId = createWorkingTask(store, "owner");

  const TaskRecordResult missing = store.setTaskError("nope", TaskStatus::kFailed, std::nullopt, makeError(-32603, "boom"), std::nullopt);
  REQUIRE(missing.error == TaskStoreError::kNotFound);

  const TaskRecordResult denied = store.setTaskError(taskId, TaskStatus::kFailed, std::nullopt, makeError(-32603, "boom"), "intruder");
  REQUIRE(denied.error == TaskStoreError::kAccessDenied);

  // A non-terminal target status is rejected and leaves the task working.
  const TaskRecordResult badTarget = store.setTaskError(taskId, TaskStatus::kWorking, std::nullopt, makeError(-32603, "boom"), "owner");
  REQUIRE(badTarget.error == TaskStoreError::kInvalidTransition);
  REQUIRE(badTarget.task.status == TaskStatus::kWorking);

  const TaskRecordResult failed = store.setTaskError(taskId, TaskStatus::kFailed, std::string("sad"), makeError(-32603, "boom"), "owner");
  REQUIRE(failed.error == TaskStoreError::kNone);
  REQUIRE(failed.task.status == TaskStatus::kFailed);

  const TaskRecordResult late = store.setTaskError(taskId, TaskStatus::kFailed, std::nullopt, makeError(-32603, "later"), "owner");
  REQUIRE(late.error == TaskStoreError::kTerminalImmutable);

  // Cancelling a terminal task hits the same immutable branch.
  const TaskRecordResult lateCancel = store.cancelTask(taskId, std::nullopt, makeError(-32600, "too late"), "owner");
  REQUIRE(lateCancel.error == TaskStoreError::kTerminalImmutable);
}

TEST_CASE("cancelTask propagates not-found and access-denied through setTaskError", "[coverage][tasks][access]")
{
  InMemoryTaskStore store;
  const std::string taskId = createWorkingTask(store, "owner");

  REQUIRE(store.cancelTask("nope", std::nullopt, makeError(-32600, "gone"), std::nullopt).error == TaskStoreError::kNotFound);
  REQUIRE(store.cancelTask(taskId, std::nullopt, makeError(-32600, "nope"), "intruder").error == TaskStoreError::kAccessDenied);

  const TaskRecordResult cancelled = store.cancelTask(taskId, std::string("stop"), makeError(-32600, "stopped"), "owner");
  REQUIRE(cancelled.error == TaskStoreError::kNone);
  REQUIRE(cancelled.task.status == TaskStatus::kCancelled);
  REQUIRE(cancelled.task.statusMessage.has_value());
  REQUIRE(*cancelled.task.statusMessage == "stop");
}

TEST_CASE("setTaskInputRequired rejects wrong-state tasks", "[coverage][tasks][input]")
{
  InMemoryTaskStore store;
  const std::string missingTask = "nope";

  REQUIRE(store.setTaskInputRequired(missingTask, makeInputRequests(), std::nullopt, std::nullopt, std::nullopt).error == TaskStoreError::kNotFound);

  const std::string taskId = createWorkingTask(store, "owner");
  REQUIRE(store.setTaskInputRequired(taskId, makeInputRequests(), std::nullopt, std::nullopt, "intruder").error == TaskStoreError::kAccessDenied);

  // Not an object / empty object.
  TaskRecordResult nonObject = store.setTaskInputRequired(taskId, JsonValue(std::int64_t {5}), std::nullopt, std::nullopt, "owner");
  REQUIRE(nonObject.error == TaskStoreError::kInvalidTransition);
  REQUIRE(nonObject.errorMessage.has_value());
  REQUIRE(*nonObject.errorMessage == "inputRequests must be a non-empty object");

  TaskRecordResult emptyRequests = store.setTaskInputRequired(taskId, JsonValue::object(), std::nullopt, std::nullopt, "owner");
  REQUIRE(emptyRequests.error == TaskStoreError::kInvalidTransition);
  REQUIRE(*emptyRequests.errorMessage == "inputRequests must be a non-empty object");
  REQUIRE(emptyRequests.task.status == TaskStatus::kWorking);

  // Valid transition into input_required.
  const TaskRecordResult awaiting = store.setTaskInputRequired(taskId, makeInputRequests(), std::string("state-1"), std::string("need it"), "owner");
  REQUIRE(awaiting.error == TaskStoreError::kNone);
  REQUIRE(awaiting.task.status == TaskStatus::kInputRequired);
  REQUIRE(awaiting.task.inputRequests.has_value());

  // A second request while already input_required is an invalid transition.
  const TaskRecordResult again = store.setTaskInputRequired(taskId, makeInputRequests(), std::nullopt, std::nullopt, "owner");
  REQUIRE(again.error == TaskStoreError::kInvalidTransition);
  REQUIRE(again.task.status == TaskStatus::kInputRequired);

  // Terminal tasks are immutable for this operation too.
  JsonValue result = JsonValue::object();
  result["ok"] = true;
  REQUIRE(store.setTaskResult(taskId, TaskStatus::kCompleted, std::nullopt, std::move(result), "owner").error == TaskStoreError::kNone);
  const TaskRecordResult terminal = store.setTaskInputRequired(taskId, makeInputRequests(), std::nullopt, std::nullopt, "owner");
  REQUIRE(terminal.error == TaskStoreError::kTerminalImmutable);
  REQUIRE(terminal.task.status == TaskStatus::kCompleted);
}

TEST_CASE("applyTaskInputResponses handles unknown tasks, access denial and stray keys", "[coverage][tasks][input]")
{
  InMemoryTaskStore store;

  const TaskInputUpdateResult missing = store.applyTaskInputResponses("nope", makeObject({"a"}), std::nullopt);
  REQUIRE(missing.error == TaskStoreError::kNotFound);
  REQUIRE(missing.ignoredKeys.empty());
  REQUIRE_FALSE(missing.allOutstandingSatisfied);

  const std::string taskId = createWorkingTask(store, "owner");
  const TaskInputUpdateResult denied = store.applyTaskInputResponses(taskId, makeObject({"a"}), "intruder");
  REQUIRE(denied.error == TaskStoreError::kAccessDenied);

  // Nothing outstanding: every key is ignored and the update trivially satisfies.
  const TaskInputUpdateResult stray = store.applyTaskInputResponses(taskId, makeObject({"ghost", "phantom"}), "owner");
  REQUIRE(stray.error == TaskStoreError::kNone);
  REQUIRE(stray.ignoredKeys.size() == 2);
  REQUIRE(stray.ignoredKeys[0] == "ghost");
  REQUIRE(stray.ignoredKeys[1] == "phantom");
  REQUIRE(stray.allOutstandingSatisfied);
  REQUIRE(stray.task.status == TaskStatus::kWorking);

  // Nothing outstanding and a non-object payload: still trivially satisfied.
  const TaskInputUpdateResult nonObjectStray = store.applyTaskInputResponses(taskId, JsonValue(std::int64_t {3}), "owner");
  REQUIRE(nonObjectStray.error == TaskStoreError::kNone);
  REQUIRE(nonObjectStray.ignoredKeys.empty());
  REQUIRE(nonObjectStray.allOutstandingSatisfied);
}

TEST_CASE("applyTaskInputResponses rejects non-object responses and tracks partials", "[coverage][tasks][input]")
{
  InMemoryTaskStore store;
  const std::string taskId = createWorkingTask(store, "owner");

  JsonValue outstanding = makeInputRequests();
  outstanding["second"] = JsonValue::object();
  outstanding["second"]["method"] = "elicitation/create";
  REQUIRE(store.setTaskInputRequired(taskId, outstanding, std::string("state"), std::nullopt, "owner").error == TaskStoreError::kNone);

  const TaskInputUpdateResult rejected = store.applyTaskInputResponses(taskId, JsonValue(std::string("nope")), "owner");
  REQUIRE(rejected.error == TaskStoreError::kInvalidTransition);
  REQUIRE(rejected.errorMessage.has_value());
  REQUIRE(*rejected.errorMessage == "inputResponses must be an object");
  REQUIRE(rejected.task.status == TaskStatus::kInputRequired);

  // Partial: unknown key ignored, known key consumed, still outstanding.
  JsonValue partial = JsonValue::object();
  partial["ghost"] = JsonValue::object();
  partial["name"] = JsonValue::object();
  partial["name"]["action"] = "accept";
  const TaskInputUpdateResult partialResult = store.applyTaskInputResponses(taskId, partial, "owner");
  REQUIRE(partialResult.error == TaskStoreError::kNone);
  REQUIRE(partialResult.ignoredKeys == std::vector<std::string> {"ghost"});
  REQUIRE_FALSE(partialResult.allOutstandingSatisfied);
  REQUIRE(partialResult.task.inputRequests.has_value());
  REQUIRE_FALSE(partialResult.task.inputRequests->contains("name"));
  REQUIRE(partialResult.task.inputRequests->contains("second"));

  // Re-sending an already-consumed key now counts as ignored.
  const TaskInputUpdateResult repeat = store.applyTaskInputResponses(taskId, partial, "owner");
  REQUIRE(repeat.error == TaskStoreError::kNone);
  REQUIRE(repeat.ignoredKeys == std::vector<std::string> {"ghost", "name"});
  REQUIRE_FALSE(repeat.allOutstandingSatisfied);

  // Empty object response changes nothing.
  const TaskInputUpdateResult noop = store.applyTaskInputResponses(taskId, JsonValue::object(), "owner");
  REQUIRE(noop.error == TaskStoreError::kNone);
  REQUIRE(noop.ignoredKeys.empty());
  REQUIRE_FALSE(noop.allOutstandingSatisfied);

  // Answering the last key satisfies the task.
  const TaskInputUpdateResult final = store.applyTaskInputResponses(taskId, makeObject({"second"}), "owner");
  REQUIRE(final.error == TaskStoreError::kNone);
  REQUIRE(final.allOutstandingSatisfied);
  REQUIRE(final.task.inputRequests.has_value());
  REQUIRE(final.task.inputRequests->empty());
}

TEST_CASE("waitForTaskInput returns collected responses and request state", "[coverage][tasks][input]")
{
  InMemoryTaskStore store;
  const std::string taskId = createWorkingTask(store, "owner");

  REQUIRE(store.waitForTaskInput(taskId, "owner").error == TaskStoreError::kNone);

  REQUIRE(store.setTaskInputRequired(taskId, makeInputRequests(), std::string("blob"), std::nullopt, "owner").error == TaskStoreError::kNone);

  // Not-found / access-denied short-circuits.
  REQUIRE(store.waitForTaskInput("nope", std::nullopt).error == TaskStoreError::kNotFound);
  REQUIRE(store.waitForTaskInput(taskId, "intruder").error == TaskStoreError::kAccessDenied);

  // A worker thread blocks until the responses arrive.
  auto waiter = std::async(std::launch::async, [&store, taskId]() -> TaskInputResult { return store.waitForTaskInput(taskId, "owner"); });
  REQUIRE(waiter.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);

  JsonValue responses = JsonValue::object();
  responses["name"] = JsonValue::object();
  responses["name"]["action"] = "accept";
  REQUIRE(store.applyTaskInputResponses(taskId, responses, "owner").allOutstandingSatisfied);

  const TaskInputResult resolved = waiter.get();
  REQUIRE(resolved.error == TaskStoreError::kNone);
  REQUIRE(resolved.requestState.has_value());
  REQUIRE(*resolved.requestState == "blob");
  REQUIRE(resolved.inputResponses.has_value());
  REQUIRE(resolved.inputResponses->contains("name"));

  // A task that left input_required returns immediately with no responses.
  const std::string plain = createWorkingTask(store, "owner");
  const TaskInputResult plainResult = store.waitForTaskInput(plain, "owner");
  REQUIRE(plainResult.error == TaskStoreError::kNone);
  REQUIRE_FALSE(plainResult.inputResponses.has_value());
  REQUIRE_FALSE(plainResult.requestState.has_value());
}

TEST_CASE("waitForTaskInput unblocks with not-found when the task expires", "[coverage][tasks][input][expiry]")
{
  InMemoryTaskStore store;

  TaskCreateOptions options;
  options.ttl = 500;  // ms; long enough for the next call to find the task on a loaded machine
  options.authContext = "owner";
  const TaskRecordResult created = store.createTask(std::move(options));
  REQUIRE(created.error == TaskStoreError::kNone);

  REQUIRE(store.setTaskInputRequired(created.task.taskId, makeInputRequests(), std::nullopt, std::nullopt, "owner").error == TaskStoreError::kNone);

  // The wait_until deadline is the task expiry: the sweep then drops it.
  const TaskInputResult expired = store.waitForTaskInput(created.task.taskId, "owner");
  REQUIRE(expired.error == TaskStoreError::kNotFound);
}

TEST_CASE("waitForTaskTerminal synthesises an internal error for payload-less terminals", "[coverage][tasks][terminal]")
{
  InMemoryTaskStore store;
  const std::string taskId = createWorkingTask(store, "owner");

  REQUIRE(store.waitForTaskTerminal("nope", std::nullopt).error == TaskStoreError::kNotFound);
  REQUIRE(store.waitForTaskTerminal(taskId, "intruder").error == TaskStoreError::kAccessDenied);

  // A terminal status reached without a result/error payload gets a synthetic error.
  const TaskRecordResult completed = store.updateTaskStatus(taskId, TaskStatus::kCompleted, std::nullopt, "owner");
  REQUIRE(completed.error == TaskStoreError::kNone);

  const TaskTerminalResult terminal = store.waitForTaskTerminal(taskId, "owner");
  REQUIRE(terminal.error == TaskStoreError::kNone);
  REQUIRE(terminal.task.status == TaskStatus::kCompleted);
  REQUIRE_FALSE(terminal.result.has_value());
  REQUIRE(terminal.errorPayload.has_value());
  REQUIRE(terminal.errorPayload->code == static_cast<std::int32_t>(JsonRpcErrorCode::kInternalError));
  REQUIRE(terminal.errorPayload->message == "Task reached a terminal state without a stored result payload");

  // tasks/result surfaces the same synthesised error to the caller.
  auto shared = std::make_shared<InMemoryTaskStore>();
  TaskReceiver receiver(shared);
  RequestContext context;
  const std::string receiverTask = createWorkingTask(*shared);
  REQUIRE(shared->updateTaskStatus(receiverTask, TaskStatus::kCancelled, std::nullopt, std::nullopt).error == TaskStoreError::kNone);

  const Response response = receiver.handleTasksResultRequest(context, makeTaskRequest("tasks/result", 5, receiverTask));
  REQUIRE(std::holds_alternative<ErrorResponse>(response));
  const auto &error = std::get<ErrorResponse>(response).error;
  REQUIRE(error.code == static_cast<std::int32_t>(JsonRpcErrorCode::kInternalError));
  REQUIRE(error.message == "Task reached a terminal state without a stored result payload");
}

TEST_CASE("waitForTaskTerminal unblocks when a task is completed or failed", "[coverage][tasks][terminal]")
{
  auto store = std::make_shared<InMemoryTaskStore>();

  const std::string taskId = createWorkingTask(*store);
  auto waiter = std::async(std::launch::async, [store, taskId]() -> TaskTerminalResult { return store->waitForTaskTerminal(taskId, std::nullopt); });
  REQUIRE(waiter.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);

  JsonValue payload = JsonValue::object();
  payload["value"] = 42;
  REQUIRE(store->setTaskResult(taskId, TaskStatus::kCompleted, std::nullopt, payload, std::nullopt).error == TaskStoreError::kNone);

  const TaskTerminalResult terminal = waiter.get();
  REQUIRE(terminal.error == TaskStoreError::kNone);
  REQUIRE(terminal.result.has_value());
  REQUIRE((*terminal.result)["value"].as<std::int64_t>() == 42);
  REQUIRE_FALSE(terminal.errorPayload.has_value());

  const std::string failing = createWorkingTask(*store);
  REQUIRE(store->setTaskError(failing, TaskStatus::kFailed, std::nullopt, makeError(-32001, "nope"), std::nullopt).error == TaskStoreError::kNone);
  const TaskTerminalResult failedTerminal = store->waitForTaskTerminal(failing, std::nullopt);
  REQUIRE(failedTerminal.errorPayload.has_value());
  REQUIRE(failedTerminal.errorPayload->message == "nope");
}

TEST_CASE("TaskReceiver cancellation synthesises the default cancellation error", "[coverage][tasks][cancel]")
{
  auto store = std::make_shared<InMemoryTaskStore>();
  TaskReceiver receiver(store);
  RequestContext context;

  // Cancellation without an explicit error uses the default error built from
  // the status message.
  const std::string withMessage = createWorkingTask(*store);
  const TaskRecordResult cancelledWithMessage = receiver.cancelTask(context, withMessage, std::string("user stopped it"));
  REQUIRE(cancelledWithMessage.error == TaskStoreError::kNone);
  REQUIRE(cancelledWithMessage.task.status == TaskStatus::kCancelled);

  const TaskTerminalResult withMessageTerminal = store->waitForTaskTerminal(withMessage, std::nullopt);
  REQUIRE(withMessageTerminal.errorPayload.has_value());
  REQUIRE(withMessageTerminal.errorPayload->code == static_cast<std::int32_t>(JsonRpcErrorCode::kInvalidRequest));
  REQUIRE(withMessageTerminal.errorPayload->message == "user stopped it");

  // No status message at all falls back to the built-in "Task cancelled".
  const std::string withoutMessage = createWorkingTask(*store);
  REQUIRE(receiver.cancelTask(context, withoutMessage, std::nullopt).error == TaskStoreError::kNone);
  const TaskTerminalResult fallback = store->waitForTaskTerminal(withoutMessage, std::nullopt);
  REQUIRE(fallback.errorPayload.has_value());
  REQUIRE(fallback.errorPayload->code == static_cast<std::int32_t>(JsonRpcErrorCode::kInvalidRequest));
  REQUIRE(fallback.errorPayload->message == "Task cancelled");

  // An explicit error wins over the default.
  const std::string explicitError = createWorkingTask(*store);
  REQUIRE(receiver.cancelTask(context, explicitError, std::string("ignored"), makeError(-32002, "explicit reason")).error == TaskStoreError::kNone);
  const TaskTerminalResult carried = store->waitForTaskTerminal(explicitError, std::nullopt);
  REQUIRE(carried.errorPayload.has_value());
  REQUIRE(carried.errorPayload->code == -32002);
  REQUIRE(carried.errorPayload->message == "explicit reason");
}

TEST_CASE("TaskReceiver maps store errors to runtime_error messages", "[coverage][tasks][receiver]")
{
  auto store = std::make_shared<LegacyOnlyTaskStore>();
  TaskReceiver receiver(store);
  RequestContext context;

  // An error message from the store is carried verbatim.
  store->createError = TaskStoreError::kLimitExceeded;
  store->createErrorMessage = "custom limit message";
  const TaskAugmentationRequest augmentation;
  REQUIRE(thrownMessage([&receiver, &context, &augmentation]() { static_cast<void>(receiver.createTask(context, augmentation)); }) == "custom limit message");

  // Without a message the generic error table is used.
  store->createErrorMessage = std::nullopt;
  for (const auto &[error, expected] : std::vector<std::pair<TaskStoreError, std::string>> {{TaskStoreError::kNotFound, "Task not found"},
                                                                                            {TaskStoreError::kAccessDenied, "Task access denied for current auth context"},
                                                                                            {TaskStoreError::kInvalidTransition, "Task status transition is invalid"},
                                                                                            {TaskStoreError::kTerminalImmutable, "Task is already in a terminal status"},
                                                                                            {TaskStoreError::kLimitExceeded, "Task creation rejected by runtime limits"},
                                                                                            {TaskStoreError::kUnsupported, "Task store does not support the requested operation"}})
  {
    store->createError = error;
    REQUIRE(thrownMessage([&receiver, &context, &augmentation]() { static_cast<void>(receiver.createTask(context, augmentation)); }) == expected);
  }

  // kNone does not throw and yields the record the store produced.
  store->createError = TaskStoreError::kNone;
  store->createErrorMessage = std::nullopt;
  REQUIRE_NOTHROW(receiver.createTask(context, augmentation));
}

TEST_CASE("Base TaskStore input-request operations report kUnsupported", "[coverage][tasks][store][unsupported]")
{
  LegacyOnlyTaskStore store;

  const TaskRecordResult inputRequired = store.setTaskInputRequired("t", makeInputRequests(), std::string("state"), std::string("msg"), std::nullopt);
  REQUIRE(inputRequired.error == TaskStoreError::kUnsupported);
  REQUIRE(inputRequired.errorMessage.has_value());
  REQUIRE(*inputRequired.errorMessage == "Task store does not support the modern tasks extension input flow");

  const TaskInputUpdateResult applied = store.applyTaskInputResponses("t", makeObject({"name"}), std::nullopt);
  REQUIRE(applied.error == TaskStoreError::kUnsupported);
  REQUIRE(applied.errorMessage.has_value());
  REQUIRE(*applied.errorMessage == "Task store does not support the modern tasks extension input flow");
  REQUIRE_FALSE(applied.allOutstandingSatisfied);
  REQUIRE(applied.ignoredKeys.empty());

  const TaskInputResult waiting = store.waitForTaskInput("t", std::nullopt);
  REQUIRE(waiting.error == TaskStoreError::kUnsupported);
  REQUIRE(waiting.errorMessage.has_value());
  REQUIRE(*waiting.errorMessage == "Task store does not support the modern tasks extension input flow");
  REQUIRE_FALSE(waiting.inputResponses.has_value());
}

TEST_CASE("TaskReceiver forwards input-request calls to an unsupported store", "[coverage][tasks][store][unsupported]")
{
  auto store = std::make_shared<LegacyOnlyTaskStore>();
  TaskReceiver receiver(store);
  RequestContext context;

  const TaskRecordResult requested = receiver.requestTaskInput(context, "t", makeInputRequests(), std::nullopt, std::nullopt);
  REQUIRE(requested.error == TaskStoreError::kUnsupported);

  const TaskInputResult waiting = receiver.waitForTaskInput(context, "t");
  REQUIRE(waiting.error == TaskStoreError::kUnsupported);
}

TEST_CASE("Task handlers reject requests without a usable taskId", "[coverage][tasks][validation]")
{
  auto store = std::make_shared<InMemoryTaskStore>();
  TaskReceiver receiver(store);
  RequestContext context;

  Request noParams;
  noParams.id = std::int64_t {1};
  noParams.method = "tasks/get";
  const Response missingParams = receiver.handleTasksGetRequest(context, noParams);
  REQUIRE(std::holds_alternative<ErrorResponse>(missingParams));
  REQUIRE(std::get<ErrorResponse>(missingParams).error.message == "Request requires params object with string taskId");

  Request nonObjectParams;
  nonObjectParams.id = std::int64_t {2};
  nonObjectParams.method = "tasks/get";
  nonObjectParams.params = JsonValue(std::int64_t {7});
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksGetRequest(context, nonObjectParams)).error.message == "Request requires params object with string taskId");

  Request noTaskId;
  noTaskId.id = std::int64_t {3};
  noTaskId.method = "tasks/result";
  noTaskId.params = JsonValue::object();
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksResultRequest(context, noTaskId)).error.message == "Request requires non-empty params.taskId");

  Request emptyTaskId = noTaskId;
  emptyTaskId.id = std::int64_t {4};
  (*emptyTaskId.params)["taskId"] = "";
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksResultRequest(context, emptyTaskId)).error.message == "Request requires non-empty params.taskId");

  Request numericTaskId = noTaskId;
  numericTaskId.id = std::int64_t {5};
  (*numericTaskId.params)["taskId"] = std::int64_t {10};
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksResultRequest(context, numericTaskId)).error.message == "Request requires non-empty params.taskId");

  Request cancelWithoutId;
  cancelWithoutId.id = std::int64_t {6};
  cancelWithoutId.method = "tasks/cancel";
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksCancelRequest(context, cancelWithoutId)).error.message == "Request requires params object with string taskId");

  // Same validation on the modern handlers (with the extension declared).
  Request modernUpdate = makeTaskRequest("tasks/update", 7, std::nullopt);
  (*modernUpdate.params)["_meta"] = JsonValue::object();
  (*modernUpdate.params)["_meta"][std::string(kClientCapabilitiesMetaKey)] = JsonValue::object();
  (*modernUpdate.params)["_meta"][std::string(kClientCapabilitiesMetaKey)]["extensions"] = JsonValue::object();
  (*modernUpdate.params)["_meta"][std::string(kClientCapabilitiesMetaKey)]["extensions"][std::string(kTasksExtensionId)] = JsonValue::object();
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksUpdateRequest(context, modernUpdate)).error.message == "Request requires non-empty params.taskId");

  Request modernGet = modernUpdate;
  modernGet.id = std::int64_t {8};
  modernGet.method = "tasks/get";
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksGetRequestModern(context, modernGet)).error.message == "Request requires non-empty params.taskId");

  Request modernCancel = modernUpdate;
  modernCancel.id = std::int64_t {9};
  modernCancel.method = "tasks/cancel";
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksCancelRequestModern(context, modernCancel)).error.message == "Request requires non-empty params.taskId");
}

TEST_CASE("tasks/list rejects malformed pagination cursors", "[coverage][tasks][pagination]")
{
  auto store = std::make_shared<InMemoryTaskStore>();
  TaskReceiver receiver(store);
  RequestContext context;

  // base64url("mcp:v1:tasks:zz") -> non-numeric index (stoull throws).
  // base64url("mcp:v1:tasks:") -> empty index.
  // base64url("mcp:v1:tasks:99999999999999999999999999") -> out of range (stoull throws).
  // base64url("bogus:prefix:5") -> wrong prefix.
  for (const char *cursor : {"bWNwOnYxOnRhc2tzOnp6", "bWNwOnYxOnRhc2tzOg", "bWNwOnYxOnRhc2tzOjk5OTk5OTk5OTk5OTk5OTk5OTk5OTk5OTk5", "Ym9ndXM6cHJlZml4OjU", "@@@"})
  {
    Request listRequest;
    listRequest.id = std::int64_t {1};
    listRequest.method = "tasks/list";
    listRequest.params = JsonValue::object();
    (*listRequest.params)["cursor"] = cursor;

    const Response response = receiver.handleTasksListRequest(context, listRequest);
    REQUIRE(std::holds_alternative<ErrorResponse>(response));
    REQUIRE(std::get<ErrorResponse>(response).error.code == static_cast<std::int32_t>(JsonRpcErrorCode::kInvalidParams));
    REQUIRE(std::get<ErrorResponse>(response).error.message == "Invalid tasks/list cursor");
  }

  // A cursor past the end of the collection is rejected as well.
  Request pastEnd;
  pastEnd.id = std::int64_t {2};
  pastEnd.method = "tasks/list";
  pastEnd.params = JsonValue::object();
  (*pastEnd.params)["cursor"] = "bWNwOnYxOnRhc2tzOjEwMA";  // base64url("mcp:v1:tasks:100")
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksListRequest(context, pastEnd)).error.message == "Invalid tasks/list cursor");

  // Non-object and non-string cursor params are rejected with their own text.
  Request arrayParams;
  arrayParams.id = std::int64_t {3};
  arrayParams.method = "tasks/list";
  arrayParams.params = JsonValue::array();
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksListRequest(context, arrayParams)).error.message == "tasks/list requires params to be an object when provided");

  Request numericCursor;
  numericCursor.id = std::int64_t {4};
  numericCursor.method = "tasks/list";
  numericCursor.params = JsonValue::object();
  (*numericCursor.params)["cursor"] = std::int64_t {2};
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksListRequest(context, numericCursor)).error.message == "tasks/list requires params.cursor to be a string");
}

TEST_CASE("tasks/list paginates with the configured page size", "[coverage][tasks][pagination]")
{
  auto store = std::make_shared<InMemoryTaskStore>();
  TaskReceiver receiver(store, std::nullopt, 2);
  RequestContext context;

  for (int index = 0; index < 5; ++index)
  {
    static_cast<void>(createWorkingTask(*store));
  }

  Request firstPage;
  firstPage.id = std::int64_t {1};
  firstPage.method = "tasks/list";
  firstPage.params = JsonValue::object();
  const Response firstResponse = receiver.handleTasksListRequest(context, firstPage);
  REQUIRE(std::holds_alternative<SuccessResponse>(firstResponse));
  const auto &firstResult = std::get<SuccessResponse>(firstResponse).result;
  REQUIRE(firstResult["tasks"].size() == 2);
  REQUIRE(firstResult.contains("nextCursor"));

  Request secondPage = firstPage;
  secondPage.id = std::int64_t {2};
  (*secondPage.params)["cursor"] = firstResult["nextCursor"].as<std::string>();
  const Response secondResponse = receiver.handleTasksListRequest(context, secondPage);
  REQUIRE(std::holds_alternative<SuccessResponse>(secondResponse));
  const auto &secondResult = std::get<SuccessResponse>(secondResponse).result;
  REQUIRE(secondResult["tasks"].size() == 2);
  REQUIRE(secondResult.contains("nextCursor"));

  Request thirdPage = firstPage;
  thirdPage.id = std::int64_t {3};
  (*thirdPage.params)["cursor"] = secondResult["nextCursor"].as<std::string>();
  const Response thirdResponse = receiver.handleTasksListRequest(context, thirdPage);
  REQUIRE(std::holds_alternative<SuccessResponse>(thirdResponse));
  const auto &thirdResult = std::get<SuccessResponse>(thirdResponse).result;
  REQUIRE(thirdResult["tasks"].size() == 1);
  REQUIRE_FALSE(thirdResult.contains("nextCursor"));

  // The pages must not overlap.
  const std::string lastId = thirdResult["tasks"][0]["taskId"].as<std::string>();
  REQUIRE(firstResult["tasks"][0]["taskId"].as<std::string>() != lastId);
}

TEST_CASE("tasks/list rejects a zero page size", "[coverage][tasks][pagination]")
{
  auto store = std::make_shared<InMemoryTaskStore>();
  TaskReceiver receiver(store, std::nullopt, 0);
  RequestContext context;
  static_cast<void>(createWorkingTask(*store));

  Request listRequest;
  listRequest.id = std::int64_t {1};
  listRequest.method = "tasks/list";
  listRequest.params = JsonValue::object();
  const Response response = receiver.handleTasksListRequest(context, listRequest);
  REQUIRE(std::get<ErrorResponse>(response).error.message == "Invalid tasks/list cursor");
}

TEST_CASE("tasks/result reports not-found for unknown and access-denied tasks", "[coverage][tasks][terminal]")
{
  auto store = std::make_shared<InMemoryTaskStore>();
  TaskReceiver receiver(store);

  RequestContext owner;
  owner.authContext = "owner";
  const std::string taskId = createWorkingTask(*store, "owner");

  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksResultRequest(owner, makeTaskRequest("tasks/result", 1, "nope"))).error.message == "Failed to retrieve task: Task not found");

  RequestContext intruder;
  intruder.authContext = "intruder";
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksResultRequest(intruder, makeTaskRequest("tasks/result", 2, taskId))).error.message
          == "Failed to retrieve task: Task not found");

  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksGetRequest(owner, makeTaskRequest("tasks/get", 3, "nope"))).error.message == "Failed to retrieve task: Task not found");
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksCancelRequest(intruder, makeTaskRequest("tasks/cancel", 4, taskId))).error.message
          == "Failed to cancel task: Task not found");
}

TEST_CASE("legacy tasks/cancel reports the terminal status name", "[coverage][tasks][cancel]")
{
  auto store = std::make_shared<InMemoryTaskStore>();
  TaskReceiver receiver(store);
  RequestContext context;

  const std::string taskId = createWorkingTask(*store);
  REQUIRE(receiver.cancelTask(context, taskId, std::nullopt).error == TaskStoreError::kNone);

  const Response lateCancel = receiver.handleTasksCancelRequest(context, makeTaskRequest("tasks/cancel", 2, taskId));
  REQUIRE(std::holds_alternative<ErrorResponse>(lateCancel));
  REQUIRE(std::get<ErrorResponse>(lateCancel).error.message == "Cannot cancel task: already in terminal status 'cancelled'");

  const std::string completedTask = createWorkingTask(*store);
  JsonValue payload = JsonValue::object();
  payload["ok"] = true;
  static_cast<void>(store->setTaskResult(completedTask, TaskStatus::kCompleted, std::nullopt, std::move(payload), std::nullopt));
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksCancelRequest(context, makeTaskRequest("tasks/cancel", 3, completedTask))).error.message
          == "Cannot cancel task: already in terminal status 'completed'");

  // 2026-07-28 tasks/cancel is an idempotent acknowledgement: cancelling a
  // task that is already terminal is acknowledged (TSK-16).
  Request modernCancel = makeTaskRequest("tasks/cancel", 4, taskId);
  (*modernCancel.params)["_meta"] = JsonValue::object();
  (*modernCancel.params)["_meta"][std::string(kClientCapabilitiesMetaKey)] = JsonValue::object();
  (*modernCancel.params)["_meta"][std::string(kClientCapabilitiesMetaKey)]["extensions"] = JsonValue::object();
  (*modernCancel.params)["_meta"][std::string(kClientCapabilitiesMetaKey)]["extensions"][std::string(kTasksExtensionId)] = JsonValue::object();
  const Response modernAck = receiver.handleTasksCancelRequestModern(context, modernCancel);
  REQUIRE(std::holds_alternative<SuccessResponse>(modernAck));
  REQUIRE(std::get<SuccessResponse>(modernAck).result["resultType"].as<std::string>() == "complete");
}

TEST_CASE("tasks/update maps store failures to the generic update error", "[coverage][tasks][input]")
{
  auto store = std::make_shared<InMemoryTaskStore>();
  TaskReceiver receiver(store);
  RequestContext context;

  Request update = makeTaskRequest("tasks/update", 1, "missing");
  (*update.params)["_meta"] = JsonValue::object();
  (*update.params)["_meta"][std::string(kClientCapabilitiesMetaKey)] = JsonValue::object();
  (*update.params)["_meta"][std::string(kClientCapabilitiesMetaKey)]["extensions"] = JsonValue::object();
  (*update.params)["_meta"][std::string(kClientCapabilitiesMetaKey)]["extensions"][std::string(kTasksExtensionId)] = JsonValue::object();
  (*update.params)["inputResponses"] = JsonValue::object();
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksUpdateRequest(context, update)).error.message == "Failed to update task: Task not found");

  const std::string taskId = createWorkingTask(*store);
  Request missingResponses = makeTaskRequest("tasks/update", 2, taskId);
  (*missingResponses.params)["_meta"] = JsonValue::object();
  (*missingResponses.params)["_meta"][std::string(kClientCapabilitiesMetaKey)] = JsonValue::object();
  (*missingResponses.params)["_meta"][std::string(kClientCapabilitiesMetaKey)]["extensions"] = JsonValue::object();
  (*missingResponses.params)["_meta"][std::string(kClientCapabilitiesMetaKey)]["extensions"][std::string(kTasksExtensionId)] = JsonValue::object();
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksUpdateRequest(context, missingResponses)).error.message == "tasks/update requires params.inputResponses to be an object");

  (*missingResponses.params)["inputResponses"] = JsonValue(std::int64_t {5});
  REQUIRE(std::get<ErrorResponse>(receiver.handleTasksUpdateRequest(context, missingResponses)).error.message == "tasks/update requires params.inputResponses to be an object");
}

TEST_CASE("status observers fire for mutations and stay silent for failures", "[coverage][tasks][receiver]")
{
  auto store = std::make_shared<InMemoryTaskStore>();
  TaskReceiver receiver(store);
  RequestContext context;

  std::vector<std::string> observedStatuses;
  receiver.setStatusObserver([&observedStatuses](const RequestContext &, const Task &task) -> void { observedStatuses.emplace_back(std::string(toString(task.status))); });

  const std::string taskId = createWorkingTask(*store);
  REQUIRE(receiver.updateTaskStatus(context, taskId, TaskStatus::kInputRequired, std::nullopt).error == TaskStoreError::kNone);
  REQUIRE(receiver.updateTaskStatus(context, taskId, TaskStatus::kInputRequired, std::nullopt).error == TaskStoreError::kInvalidTransition);
  REQUIRE(receiver.cancelTask(context, taskId, std::nullopt).error == TaskStoreError::kNone);

  REQUIRE(observedStatuses == std::vector<std::string> {"input_required", "cancelled"});
}

TEST_CASE("updateTaskStatus clears stale input state on non-input statuses", "[coverage][tasks][input]")
{
  InMemoryTaskStore store;
  const std::string taskId = createWorkingTask(store, "owner");

  REQUIRE(store.setTaskInputRequired(taskId, makeInputRequests(), std::string("state"), std::nullopt, "owner").error == TaskStoreError::kNone);
  REQUIRE(store.getTask(taskId, "owner").task.inputRequests.has_value());

  const TaskRecordResult resumed = store.updateTaskStatus(taskId, TaskStatus::kWorking, std::nullopt, "owner");
  REQUIRE(resumed.error == TaskStoreError::kNone);
  REQUIRE_FALSE(resumed.task.inputRequests.has_value());
  REQUIRE_FALSE(resumed.task.statusMessage.has_value());

  // Re-entering input_required works with keys new to the task; a key is
  // never reused within a task (TSK-13).
  JsonValue fresh = JsonValue::object();
  const JsonValue issued = makeInputRequests();
  for (const auto &entry : issued.object_range())
  {
    fresh[std::string(entry.key()) + "-2"] = entry.value();
  }
  const TaskRecordResult again = store.setTaskInputRequired(taskId, fresh, std::nullopt, std::nullopt, "owner");
  REQUIRE(again.error == TaskStoreError::kNone);
  REQUIRE(again.task.inputRequests.has_value());
  REQUIRE(store.updateTaskStatus(taskId, TaskStatus::kWorking, std::nullopt, "owner").error == TaskStoreError::kNone);
  REQUIRE(store.setTaskInputRequired(taskId, makeInputRequests(), std::nullopt, std::nullopt, "owner").error == TaskStoreError::kInputKeyReused);
}

TEST_CASE("setTaskResult and setTaskError clear each other's payloads", "[coverage][tasks][terminal]")
{
  InMemoryTaskStore store;

  const std::string first = createWorkingTask(store);
  const TaskRecordResult failed = store.setTaskError(first, TaskStatus::kFailed, std::nullopt, makeError(-32000, "first"), std::nullopt);
  REQUIRE(failed.error == TaskStoreError::kNone);
  REQUIRE(failed.task.error.has_value());
  REQUIRE_FALSE(failed.task.result.has_value());

  // Re-running the failure through cancelTask overwrites the payload and keeps
  // the cancellation status.
  const std::string second = createWorkingTask(store);
  REQUIRE(store.setTaskInputRequired(second, makeInputRequests(), std::nullopt, std::nullopt, std::nullopt).error == TaskStoreError::kNone);
  const TaskRecordResult cancelled = store.cancelTask(second, std::string("bye"), makeError(-32600, "bye"), std::nullopt);
  REQUIRE(cancelled.error == TaskStoreError::kNone);
  REQUIRE(cancelled.task.status == TaskStatus::kCancelled);
  REQUIRE_FALSE(cancelled.task.inputRequests.has_value());
  REQUIRE_FALSE(cancelled.task.result.has_value());
  REQUIRE(cancelled.task.error.has_value());

  const TaskTerminalResult terminal = store.waitForTaskTerminal(second, std::nullopt);
  REQUIRE(terminal.errorPayload.has_value());
  REQUIRE(terminal.errorPayload->message == "bye");

  const std::string third = createWorkingTask(store);
  REQUIRE(store.setTaskInputRequired(third, makeInputRequests(), std::nullopt, std::nullopt, std::nullopt).error == TaskStoreError::kNone);
  JsonValue payload = JsonValue::object();
  payload["done"] = true;
  const TaskRecordResult completed = store.setTaskResult(third, TaskStatus::kCompleted, std::string("ok"), std::move(payload), std::nullopt);
  REQUIRE(completed.error == TaskStoreError::kNone);
  REQUIRE(completed.task.result.has_value());
  REQUIRE_FALSE(completed.task.inputRequests.has_value());
  REQUIRE_FALSE(completed.task.error.has_value());
}

TEST_CASE("listTasks filters and orders by auth context", "[coverage][tasks][access]")
{
  InMemoryTaskStore store;
  const std::string firstA = createWorkingTask(store, "a");
  const std::string unbound = createWorkingTask(store, std::nullopt);
  const std::string secondA = createWorkingTask(store, "a");

  // Unbound tasks are visible only to anonymous callers, never to authenticated principals.
  const std::vector<Task> forA = store.listTasks("a");
  REQUIRE(forA.size() == 2);
  REQUIRE(forA[0].taskId == firstA);
  REQUIRE(forA[1].taskId == secondA);

  const std::vector<Task> forB = store.listTasks("b");
  REQUIRE(forB.empty());

  const std::vector<Task> forAnonymous = store.listTasks(std::nullopt);
  REQUIRE(forAnonymous.size() == 1);
  REQUIRE(forAnonymous[0].taskId == unbound);

  // Terminal tasks still appear in the listing until they expire.
  JsonValue payload = JsonValue::object();
  payload["ok"] = true;
  static_cast<void>(store.setTaskResult(firstA, TaskStatus::kCompleted, std::nullopt, std::move(payload), "a"));
  REQUIRE(store.listTasks("a").size() == 2);
}

TEST_CASE("createTask applies ttl and pollInterval to the stored record", "[coverage][tasks][store]")
{
  InMemoryTaskStore store;

  TaskCreateOptions options;
  options.ttl = 60000;
  options.pollInterval = 250;
  options.statusMessage = "hello";
  const TaskRecordResult created = store.createTask(std::move(options));
  REQUIRE(created.error == TaskStoreError::kNone);
  REQUIRE(created.task.status == TaskStatus::kWorking);
  REQUIRE(*created.task.ttl == 60000);
  REQUIRE(*created.task.pollInterval == 250);
  REQUIRE(*created.task.statusMessage == "hello");
  REQUIRE(created.task.taskId.size() == 48);
  REQUIRE_FALSE(created.task.taskId.empty());
  REQUIRE(created.task.createdAt == created.task.lastUpdatedAt);

  // Ids are unique across calls.
  REQUIRE(createWorkingTask(store) != created.task.taskId);
}
