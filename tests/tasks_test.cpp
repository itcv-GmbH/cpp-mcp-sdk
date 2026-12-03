#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/util/all.hpp>

namespace
{

auto makeTaskRequest(std::string method, std::int64_t requestId, std::string taskId) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = requestId;
  request.method = std::move(method);
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["taskId"] = std::move(taskId);
  return request;
}

// Modern (2026-07-28) requests declare the tasks extension in the
// per-request `_meta` capabilities, per the extension specification.
auto makeModernTaskRequest(std::string method, std::int64_t requestId, std::string taskId) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request = makeTaskRequest(std::move(method), requestId, std::move(taskId));
  (*request.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"][std::string(mcp::util::kClientCapabilitiesMetaKey)] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"][std::string(mcp::util::kClientCapabilitiesMetaKey)]["extensions"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"][std::string(mcp::util::kClientCapabilitiesMetaKey)]["extensions"][std::string(mcp::util::kTasksExtensionId)] = mcp::jsonrpc::JsonValue::object();
  return request;
}

auto assertMissingTaskExtensionCapability(const mcp::jsonrpc::Response &response) -> void
{
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response));
  const auto &error = std::get<mcp::jsonrpc::ErrorResponse>(response);
  REQUIRE(error.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability));
  REQUIRE(error.error.data.has_value());
  REQUIRE((*error.error.data).contains("requiredCapabilities"));
  REQUIRE((*error.error.data)["requiredCapabilities"].contains("extensions"));
  REQUIRE((*error.error.data)["requiredCapabilities"]["extensions"].contains(std::string(mcp::util::kTasksExtensionId)));
}

auto makeElicitationInputRequests() -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue inputRequests = mcp::jsonrpc::JsonValue::object();
  inputRequests["name"] = mcp::jsonrpc::JsonValue::object();
  inputRequests["name"]["method"] = "elicitation/create";
  inputRequests["name"]["params"] = mcp::jsonrpc::JsonValue::object();
  inputRequests["name"]["params"]["mode"] = "form";
  inputRequests["name"]["params"]["message"] = "Please enter your name.";
  return inputRequests;
}

auto assertInvalidParams(const mcp::jsonrpc::Response &response) -> void
{
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response));
  const auto &error = std::get<mcp::jsonrpc::ErrorResponse>(response);
  REQUIRE(error.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidParams));
}

}  // namespace

TEST_CASE("InMemoryTaskStore enforces valid transitions and terminal immutability", "[tasks][store][transitions]")
{
  mcp::util::InMemoryTaskStore store;

  mcp::util::TaskCreateOptions createOptions;
  createOptions.pollInterval = 25;
  const mcp::util::TaskRecordResult created = store.createTask(std::move(createOptions));
  REQUIRE(created.error == mcp::util::TaskStoreError::kNone);
  REQUIRE(created.task.status == mcp::util::TaskStatus::kWorking);

  const mcp::util::TaskRecordResult workingToWorking = store.updateTaskStatus(created.task.taskId, mcp::util::TaskStatus::kWorking, std::nullopt, std::nullopt);
  REQUIRE(workingToWorking.error == mcp::util::TaskStoreError::kInvalidTransition);

  const mcp::util::TaskRecordResult inputRequired = store.updateTaskStatus(created.task.taskId, mcp::util::TaskStatus::kInputRequired, std::string("Need input"), std::nullopt);
  REQUIRE(inputRequired.error == mcp::util::TaskStoreError::kNone);
  REQUIRE(inputRequired.task.status == mcp::util::TaskStatus::kInputRequired);

  const mcp::util::TaskRecordResult inputRequiredToInputRequired = store.updateTaskStatus(created.task.taskId, mcp::util::TaskStatus::kInputRequired, std::nullopt, std::nullopt);
  REQUIRE(inputRequiredToInputRequired.error == mcp::util::TaskStoreError::kInvalidTransition);

  const mcp::util::TaskRecordResult backToWorking = store.updateTaskStatus(created.task.taskId, mcp::util::TaskStatus::kWorking, std::nullopt, std::nullopt);
  REQUIRE(backToWorking.error == mcp::util::TaskStoreError::kNone);
  REQUIRE(backToWorking.task.status == mcp::util::TaskStatus::kWorking);

  mcp::jsonrpc::JsonValue invalidResultPayload = mcp::jsonrpc::JsonValue::object();
  invalidResultPayload["ok"] = true;
  const mcp::util::TaskRecordResult invalidTerminalStatus =
    store.setTaskResult(created.task.taskId, mcp::util::TaskStatus::kWorking, std::nullopt, std::move(invalidResultPayload), std::nullopt);
  REQUIRE(invalidTerminalStatus.error == mcp::util::TaskStoreError::kInvalidTransition);

  mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
  result["ok"] = true;
  const mcp::util::TaskRecordResult completed = store.setTaskResult(created.task.taskId, mcp::util::TaskStatus::kCompleted, std::nullopt, std::move(result), std::nullopt);
  REQUIRE(completed.error == mcp::util::TaskStoreError::kNone);
  REQUIRE(completed.task.status == mcp::util::TaskStatus::kCompleted);

  const mcp::util::TaskRecordResult immutable = store.updateTaskStatus(created.task.taskId, mcp::util::TaskStatus::kWorking, std::nullopt, std::nullopt);
  REQUIRE(immutable.error == mcp::util::TaskStoreError::kTerminalImmutable);

  mcp::JsonRpcError cancellationError;
  cancellationError.code = static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidRequest);
  cancellationError.message = "cancel should fail";
  const mcp::util::TaskRecordResult terminalCancel = store.cancelTask(created.task.taskId, std::string("late cancel"), std::move(cancellationError), std::nullopt);
  REQUIRE(terminalCancel.error == mcp::util::TaskStoreError::kTerminalImmutable);

  mcp::JsonRpcError failure;
  failure.code = static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInternalError);
  failure.message = "late error";
  const mcp::util::TaskRecordResult lateError =
    store.setTaskError(created.task.taskId, mcp::util::TaskStatus::kFailed, std::string("should fail"), std::move(failure), std::nullopt);
  REQUIRE(lateError.error == mcp::util::TaskStoreError::kTerminalImmutable);
}

TEST_CASE("TaskReceiver cancellation handles running and terminal tasks", "[tasks][cancel]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store);

  mcp::jsonrpc::RequestContext context;
  context.authContext = "auth-a";

  mcp::util::TaskAugmentationRequest augmentation;
  augmentation.requested = true;
  const mcp::util::CreateTaskResult runningTask = receiver.createTask(context, augmentation);

  mcp::jsonrpc::Request cancelRunningRequest = makeTaskRequest("tasks/cancel", 1, runningTask.task.taskId);
  const mcp::jsonrpc::Response firstCancel = receiver.handleTasksCancelRequest(context, cancelRunningRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(firstCancel));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(firstCancel).result["status"].as<std::string>() == "cancelled");

  const mcp::jsonrpc::Response cancelledResult = receiver.handleTasksResultRequest(context, makeTaskRequest("tasks/result", 2, runningTask.task.taskId));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(cancelledResult));
  const auto &cancelledResultError = std::get<mcp::jsonrpc::ErrorResponse>(cancelledResult);
  REQUIRE(cancelledResultError.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidRequest));
  REQUIRE(cancelledResultError.error.message == "The task was cancelled by request.");

  const mcp::jsonrpc::Response secondCancel = receiver.handleTasksCancelRequest(context, cancelRunningRequest);
  assertInvalidParams(secondCancel);

  const mcp::util::CreateTaskResult terminalTask = receiver.createTask(context, augmentation);

  mcp::jsonrpc::SuccessResponse success;
  success.id = std::int64_t {0};
  success.result = mcp::jsonrpc::JsonValue::object();
  success.result["content"] = mcp::jsonrpc::JsonValue::array();
  success.result["isError"] = false;
  static_cast<void>(receiver.completeTaskWithResponse(context, terminalTask.task.taskId, mcp::jsonrpc::Response {std::move(success)}));

  const mcp::jsonrpc::Response cancelCompleted = receiver.handleTasksCancelRequest(context, makeTaskRequest("tasks/cancel", 3, terminalTask.task.taskId));
  assertInvalidParams(cancelCompleted);
}

TEST_CASE("TaskReceiver tasks/result blocks until terminal and then unblocks", "[tasks][result][blocking]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store);

  mcp::jsonrpc::RequestContext context;
  context.authContext = "auth-a";

  mcp::util::TaskAugmentationRequest augmentation;
  augmentation.requested = true;
  const mcp::util::CreateTaskResult createdTask = receiver.createTask(context, augmentation);

  mcp::jsonrpc::Request resultRequest = makeTaskRequest("tasks/result", 22, createdTask.task.taskId);
  auto resultFuture =
    std::async(std::launch::async, [&receiver, &context, resultRequest]() -> mcp::jsonrpc::Response { return receiver.handleTasksResultRequest(context, resultRequest); });

  REQUIRE(resultFuture.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);

  mcp::jsonrpc::SuccessResponse success;
  success.id = std::int64_t {0};
  success.result = mcp::jsonrpc::JsonValue::object();
  success.result["content"] = mcp::jsonrpc::JsonValue::array();
  success.result["isError"] = false;
  success.result["_meta"] = mcp::jsonrpc::JsonValue::object();
  success.result["_meta"]["upstream"] = "worker";
  static_cast<void>(receiver.completeTaskWithResponse(context, createdTask.task.taskId, mcp::jsonrpc::Response {std::move(success)}));

  const mcp::jsonrpc::Response resultResponse = resultFuture.get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(resultResponse));
  const auto &successResult = std::get<mcp::jsonrpc::SuccessResponse>(resultResponse);
  REQUIRE(successResult.result.contains("_meta"));
  REQUIRE(successResult.result["_meta"]["upstream"].as<std::string>() == "worker");
  REQUIRE(successResult.result["_meta"].contains(std::string(mcp::util::kRelatedTaskMetadataKey)));
  REQUIRE(successResult.result["_meta"][std::string(mcp::util::kRelatedTaskMetadataKey)]["taskId"].as<std::string>() == createdTask.task.taskId);
}

TEST_CASE("TaskReceiver returns -32602 for invalid ids and cursors", "[tasks][validation]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store);

  mcp::jsonrpc::RequestContext context;

  const mcp::jsonrpc::Response missingTaskGet = receiver.handleTasksGetRequest(context, makeTaskRequest("tasks/get", 1, "missing"));
  assertInvalidParams(missingTaskGet);

  const mcp::jsonrpc::Response missingTaskResult = receiver.handleTasksResultRequest(context, makeTaskRequest("tasks/result", 2, "missing"));
  assertInvalidParams(missingTaskResult);

  const mcp::jsonrpc::Response missingTaskCancel = receiver.handleTasksCancelRequest(context, makeTaskRequest("tasks/cancel", 3, "missing"));
  assertInvalidParams(missingTaskCancel);

  mcp::jsonrpc::Request listRequest;
  listRequest.id = std::int64_t {4};
  listRequest.method = "tasks/list";
  listRequest.params = mcp::jsonrpc::JsonValue::object();
  (*listRequest.params)["cursor"] = "not-a-valid-cursor";

  const mcp::jsonrpc::Response invalidCursor = receiver.handleTasksListRequest(context, listRequest);
  assertInvalidParams(invalidCursor);
}

TEST_CASE("TaskReceiver does not inject related-task metadata into tasks/get/list/cancel", "[tasks][metadata]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store);

  mcp::jsonrpc::RequestContext context;
  context.authContext = "auth-a";

  mcp::util::TaskAugmentationRequest augmentation;
  augmentation.requested = true;
  const mcp::util::CreateTaskResult createdTask = receiver.createTask(context, augmentation);

  const mcp::jsonrpc::Response getResponse = receiver.handleTasksGetRequest(context, makeTaskRequest("tasks/get", 11, createdTask.task.taskId));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(getResponse));
  const auto &getSuccess = std::get<mcp::jsonrpc::SuccessResponse>(getResponse);
  REQUIRE_FALSE(getSuccess.result.contains("_meta"));

  const mcp::jsonrpc::Response cancelResponse = receiver.handleTasksCancelRequest(context, makeTaskRequest("tasks/cancel", 12, createdTask.task.taskId));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(cancelResponse));
  const auto &cancelSuccess = std::get<mcp::jsonrpc::SuccessResponse>(cancelResponse);
  REQUIRE_FALSE(cancelSuccess.result.contains("_meta"));

  mcp::jsonrpc::Request listRequest;
  listRequest.id = std::int64_t {13};
  listRequest.method = "tasks/list";
  listRequest.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response listResponse = receiver.handleTasksListRequest(context, listRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(listResponse));
  const auto &listSuccess = std::get<mcp::jsonrpc::SuccessResponse>(listResponse);
  REQUIRE(listSuccess.result.contains("tasks"));
  REQUIRE_FALSE(listSuccess.result.contains("_meta"));
}

TEST_CASE("TaskReceiver enforces auth-context binding", "[tasks][auth]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store);

  mcp::jsonrpc::RequestContext authA;
  authA.authContext = "auth-a";
  mcp::jsonrpc::RequestContext authB;
  authB.authContext = "auth-b";

  mcp::util::TaskAugmentationRequest augmentation;
  augmentation.requested = true;
  const mcp::util::CreateTaskResult createdTask = receiver.createTask(authA, augmentation);

  const mcp::jsonrpc::Response allowedGet = receiver.handleTasksGetRequest(authA, makeTaskRequest("tasks/get", 20, createdTask.task.taskId));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(allowedGet));

  const mcp::jsonrpc::Response deniedGet = receiver.handleTasksGetRequest(authB, makeTaskRequest("tasks/get", 21, createdTask.task.taskId));
  assertInvalidParams(deniedGet);

  const mcp::jsonrpc::Response deniedResult = receiver.handleTasksResultRequest(authB, makeTaskRequest("tasks/result", 22, createdTask.task.taskId));
  assertInvalidParams(deniedResult);

  const mcp::jsonrpc::Response deniedCancel = receiver.handleTasksCancelRequest(authB, makeTaskRequest("tasks/cancel", 23, createdTask.task.taskId));
  assertInvalidParams(deniedCancel);

  mcp::jsonrpc::Request listA;
  listA.id = std::int64_t {24};
  listA.method = "tasks/list";
  listA.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response listForA = receiver.handleTasksListRequest(authA, listA);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(listForA));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(listForA).result["tasks"].size() == 1);

  mcp::jsonrpc::Request listB = listA;
  listB.id = std::int64_t {25};
  const mcp::jsonrpc::Response listForB = receiver.handleTasksListRequest(authB, listB);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(listForB));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(listForB).result["tasks"].size() == 0);
}

TEST_CASE("TaskReceiver isolates unbound tasks from authenticated callers while allowing anonymous access", "[tasks][auth]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store);

  mcp::jsonrpc::RequestContext noAuth;
  mcp::jsonrpc::RequestContext authA;
  authA.authContext = "auth-a";
  mcp::jsonrpc::RequestContext authB;
  authB.authContext = "auth-b";

  mcp::util::TaskAugmentationRequest augmentation;
  augmentation.requested = true;
  const mcp::util::CreateTaskResult unboundTask = receiver.createTask(noAuth, augmentation);

  // Anonymous caller (e.g. stdio) can access its own unbound task.
  const mcp::jsonrpc::Response getFromNoAuth = receiver.handleTasksGetRequest(noAuth, makeTaskRequest("tasks/get", 24, unboundTask.task.taskId));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(getFromNoAuth));

  // Authenticated principals must NOT read, wait on, list, or cancel an unbound task.
  assertInvalidParams(receiver.handleTasksGetRequest(authA, makeTaskRequest("tasks/get", 25, unboundTask.task.taskId)));
  assertInvalidParams(receiver.handleTasksResultRequest(authA, makeTaskRequest("tasks/result", 26, unboundTask.task.taskId)));
  assertInvalidParams(receiver.handleTasksCancelRequest(authA, makeTaskRequest("tasks/cancel", 27, unboundTask.task.taskId)));
  assertInvalidParams(receiver.handleTasksGetRequest(authB, makeTaskRequest("tasks/get", 28, unboundTask.task.taskId)));

  // Anonymous caller must NOT reach an authenticated principal's task.
  const mcp::util::CreateTaskResult authATask = receiver.createTask(authA, augmentation);
  assertInvalidParams(receiver.handleTasksGetRequest(noAuth, makeTaskRequest("tasks/get", 29, authATask.task.taskId)));
  assertInvalidParams(receiver.handleTasksCancelRequest(noAuth, makeTaskRequest("tasks/cancel", 30, authATask.task.taskId)));
}

TEST_CASE("TaskReceiver supports ttl:null and store enforces ttl upper bound", "[tasks][ttl]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store);

  mcp::jsonrpc::RequestContext context;

  mcp::jsonrpc::JsonValue nullTtlParams = mcp::jsonrpc::JsonValue::object();
  nullTtlParams["task"] = mcp::jsonrpc::JsonValue::object();
  nullTtlParams["task"]["ttl"] = mcp::jsonrpc::JsonValue::null();
  std::string parseError;
  const mcp::util::TaskAugmentationRequest nullTtlAugmentation = mcp::util::parseTaskAugmentation(nullTtlParams, &parseError);
  REQUIRE(parseError.empty());
  const mcp::util::CreateTaskResult nullTtlTask = receiver.createTask(context, nullTtlAugmentation);
  REQUIRE_FALSE(nullTtlTask.task.ttl.has_value());

  mcp::jsonrpc::JsonValue finiteTtlParams = mcp::jsonrpc::JsonValue::object();
  finiteTtlParams["task"] = mcp::jsonrpc::JsonValue::object();
  finiteTtlParams["task"]["ttl"] = 10;
  const mcp::util::TaskAugmentationRequest finiteTtlAugmentation = mcp::util::parseTaskAugmentation(finiteTtlParams, &parseError);
  REQUIRE(parseError.empty());
  const mcp::util::CreateTaskResult finiteTtlTask = receiver.createTask(context, finiteTtlAugmentation);
  REQUIRE(finiteTtlTask.task.ttl.has_value());
  REQUIRE(*finiteTtlTask.task.ttl == 10);

  mcp::util::InMemoryTaskStoreOptions constrainedOptions;
  constrainedOptions.maxTaskTtlMilliseconds = 15;
  mcp::util::InMemoryTaskStore constrainedStore(constrainedOptions);

  mcp::util::TaskCreateOptions atLimit;
  atLimit.ttl = 15;
  const mcp::util::TaskRecordResult atLimitTask = constrainedStore.createTask(std::move(atLimit));
  REQUIRE(atLimitTask.error == mcp::util::TaskStoreError::kNone);
  REQUIRE(atLimitTask.task.ttl.has_value());
  REQUIRE(*atLimitTask.task.ttl == 15);

  mcp::util::TaskCreateOptions aboveLimit;
  aboveLimit.ttl = 16;
  const mcp::util::TaskRecordResult aboveLimitTask = constrainedStore.createTask(std::move(aboveLimit));
  REQUIRE(aboveLimitTask.error == mcp::util::TaskStoreError::kLimitExceeded);
  REQUIRE(aboveLimitTask.errorMessage.has_value());
}

TEST_CASE("Modern tasks extension gates tasks/get on the per-request declaration", "[tasks][modern][capability]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store);
  mcp::jsonrpc::RequestContext context;

  mcp::util::TaskAugmentationRequest augmentation;
  augmentation.requested = true;
  const mcp::util::CreateTaskResult createdTask = receiver.createTask(context, augmentation);

  // A modern tasks/get without the extension declaration is rejected with
  // the modern MissingRequiredClientCapability code and capability data.
  const mcp::jsonrpc::Response undeclearedGet = receiver.handleTasksGetRequestModern(context, makeTaskRequest("tasks/get", 1, createdTask.task.taskId));
  assertMissingTaskExtensionCapability(undeclearedGet);

  const mcp::jsonrpc::Response declaredGet = receiver.handleTasksGetRequestModern(context, makeModernTaskRequest("tasks/get", 2, createdTask.task.taskId));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(declaredGet));
  const auto &declaredResult = std::get<mcp::jsonrpc::SuccessResponse>(declaredGet).result;
  REQUIRE(declaredResult["resultType"].as<std::string_view>() == mcp::util::kTaskResultTypeComplete);
  REQUIRE(declaredResult["taskId"].as<std::string_view>() == createdTask.task.taskId);
}

TEST_CASE("Modern tasks extension create/get/update/complete flow is schema-correct", "[tasks][modern][flow]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store, 150);
  mcp::jsonrpc::RequestContext context;

  mcp::util::TaskAugmentationRequest augmentation;
  augmentation.requested = true;
  augmentation.ttlProvided = true;
  augmentation.ttl = 60000;
  const mcp::util::CreateTaskResult createdTask = receiver.createTask(context, augmentation);
  REQUIRE(createdTask.task.status == mcp::util::TaskStatus::kWorking);

  // Modern CreateTaskResult serialization: flat task fields + resultType
  // "task" (CreateTaskResult = Result & Task), ttlMs/pollIntervalMs names.
  const mcp::jsonrpc::JsonValue modernCreateJson = mcp::util::createTaskResultToJsonModern(createdTask);
  REQUIRE(modernCreateJson["resultType"].as<std::string_view>() == mcp::util::kTaskResultTypeTask);
  REQUIRE(modernCreateJson["taskId"].as<std::string_view>() == createdTask.task.taskId);
  REQUIRE(modernCreateJson["status"].as<std::string_view>() == "working");
  REQUIRE(modernCreateJson["ttlMs"].as<std::int64_t>() == 60000);
  REQUIRE(modernCreateJson["pollIntervalMs"].as<std::int64_t>() == 150);
  REQUIRE_FALSE(modernCreateJson.contains("task"));

  // Polling: working task with pollIntervalMs persisted across requests.
  const mcp::jsonrpc::Response workingGet = receiver.handleTasksGetRequestModern(context, makeModernTaskRequest("tasks/get", 10, createdTask.task.taskId));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(workingGet));
  const auto &workingResult = std::get<mcp::jsonrpc::SuccessResponse>(workingGet).result;
  REQUIRE(workingResult["resultType"].as<std::string_view>() == mcp::util::kTaskResultTypeComplete);
  REQUIRE(workingResult["status"].as<std::string_view>() == "working");
  REQUIRE(workingResult["ttlMs"].as<std::int64_t>() == 60000);
  REQUIRE(workingResult["pollIntervalMs"].as<std::int64_t>() == 150);

  // Server moves the task to input_required with an opaque requestState and
  // outstanding inputRequests; polling surfaces them.
  mcp::jsonrpc::JsonValue inputRequests = makeElicitationInputRequests();
  const mcp::util::TaskRecordResult inputRequired = receiver.requestTaskInput(context, createdTask.task.taskId, inputRequests, std::string("opaque-state-blob"));
  REQUIRE(inputRequired.error == mcp::util::TaskStoreError::kNone);
  REQUIRE(inputRequired.task.status == mcp::util::TaskStatus::kInputRequired);
  REQUIRE(inputRequired.task.inputRequests.has_value());

  const mcp::jsonrpc::Response inputGet = receiver.handleTasksGetRequestModern(context, makeModernTaskRequest("tasks/get", 11, createdTask.task.taskId));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(inputGet));
  const auto &inputGetResult = std::get<mcp::jsonrpc::SuccessResponse>(inputGet).result;
  REQUIRE(inputGetResult["status"].as<std::string_view>() == "input_required");
  REQUIRE(inputGetResult.contains("inputRequests"));
  REQUIRE(inputGetResult["inputRequests"].contains("name"));

  // A worker waits for input; the client answers via tasks/update.
  auto inputFuture =
    std::async(std::launch::async, [&receiver, &context, taskId = createdTask.task.taskId]() -> mcp::util::TaskInputResult { return receiver.waitForTaskInput(context, taskId); });
  REQUIRE(inputFuture.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);

  mcp::jsonrpc::Request updateRequest = makeModernTaskRequest("tasks/update", 12, createdTask.task.taskId);
  (*updateRequest.params)["inputResponses"] = mcp::jsonrpc::JsonValue::object();
  (*updateRequest.params)["inputResponses"]["name"] = mcp::jsonrpc::JsonValue::object();
  (*updateRequest.params)["inputResponses"]["name"]["action"] = "accept";
  (*updateRequest.params)["inputResponses"]["name"]["content"] = mcp::jsonrpc::JsonValue::object();
  (*updateRequest.params)["inputResponses"]["name"]["content"]["input"] = "Luca";

  const mcp::jsonrpc::Response updateResponse = receiver.handleTasksUpdateRequest(context, updateRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateResponse));
  const auto &updateResult = std::get<mcp::jsonrpc::SuccessResponse>(updateResponse).result;
  REQUIRE(updateResult["resultType"].as<std::string_view>() == mcp::util::kTaskResultTypeComplete);

  const mcp::util::TaskInputResult inputResult = inputFuture.get();
  REQUIRE(inputResult.error == mcp::util::TaskStoreError::kNone);
  REQUIRE(inputResult.requestState.has_value());
  REQUIRE(*inputResult.requestState == "opaque-state-blob");
  REQUIRE(inputResult.inputResponses.has_value());
  REQUIRE(inputResult.inputResponses->contains("name"));

  // Worker resumes the task and completes it; the final result is inlined.
  const mcp::util::TaskRecordResult resumed = receiver.updateTaskStatus(context, createdTask.task.taskId, mcp::util::TaskStatus::kWorking);
  REQUIRE(resumed.error == mcp::util::TaskStoreError::kNone);

  mcp::jsonrpc::SuccessResponse toolResult;
  toolResult.id = std::int64_t {0};
  toolResult.result = mcp::jsonrpc::JsonValue::object();
  toolResult.result["content"] = mcp::jsonrpc::JsonValue::array();
  toolResult.result["isError"] = false;
  static_cast<void>(receiver.completeTaskWithResponse(context, createdTask.task.taskId, mcp::jsonrpc::Response {std::move(toolResult)}));

  const mcp::jsonrpc::Response completedGet = receiver.handleTasksGetRequestModern(context, makeModernTaskRequest("tasks/get", 13, createdTask.task.taskId));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(completedGet));
  const auto &completedResult = std::get<mcp::jsonrpc::SuccessResponse>(completedGet).result;
  REQUIRE(completedResult["status"].as<std::string_view>() == "completed");
  REQUIRE(completedResult.contains("result"));
  REQUIRE(completedResult["result"]["isError"].as<bool>() == false);
}

TEST_CASE("Modern tasks complete with isError:true tool results instead of failing", "[tasks][modern][flow]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store);
  mcp::jsonrpc::RequestContext context;

  mcp::util::TaskAugmentationRequest augmentation;
  augmentation.requested = true;
  const mcp::util::CreateTaskResult createdTask = receiver.createTask(context, augmentation);

  // A CallToolResult that completed with isError:true is still a JSON-RPC
  // success; the extension reserves `failed` for JSON-RPC errors only.
  mcp::jsonrpc::SuccessResponse toolError;
  toolError.id = std::int64_t {0};
  toolError.result = mcp::jsonrpc::JsonValue::object();
  toolError.result["content"] = mcp::jsonrpc::JsonValue::array();
  toolError.result["isError"] = true;
  static_cast<void>(receiver.completeTaskWithResponse(context, createdTask.task.taskId, mcp::jsonrpc::Response {std::move(toolError)}));

  const mcp::jsonrpc::Response completedGet = receiver.handleTasksGetRequestModern(context, makeModernTaskRequest("tasks/get", 1, createdTask.task.taskId));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(completedGet));
  const auto &completedResult = std::get<mcp::jsonrpc::SuccessResponse>(completedGet).result;
  REQUIRE(completedResult["status"].as<std::string_view>() == "completed");
  REQUIRE(completedResult.contains("result"));
  REQUIRE(completedResult["result"]["isError"].as<bool>() == true);
  REQUIRE_FALSE(completedResult.contains("error"));

  // A genuine JSON-RPC error response fails the task with the error inlined.
  const mcp::util::CreateTaskResult failingTask = receiver.createTask(context, augmentation);
  mcp::jsonrpc::ErrorResponse toolFailure;
  toolFailure.id = std::int64_t {0};
  toolFailure.error.code = static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInternalError);
  toolFailure.error.message = "boom";
  static_cast<void>(receiver.completeTaskWithResponse(context, failingTask.task.taskId, mcp::jsonrpc::Response {std::move(toolFailure)}));

  const mcp::jsonrpc::Response failedGet = receiver.handleTasksGetRequestModern(context, makeModernTaskRequest("tasks/get", 2, failingTask.task.taskId));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(failedGet));
  const auto &failedResult = std::get<mcp::jsonrpc::SuccessResponse>(failedGet).result;
  REQUIRE(failedResult["status"].as<std::string_view>() == "failed");
  REQUIRE(failedResult.contains("error"));
  REQUIRE(failedResult["error"]["message"].as<std::string_view>() == "boom");
  REQUIRE_FALSE(failedResult.contains("result"));
}

TEST_CASE("Modern tasks/update ignores unknown keys and accepts partial responses", "[tasks][modern][update]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store);
  mcp::jsonrpc::RequestContext context;

  mcp::util::TaskAugmentationRequest augmentation;
  augmentation.requested = true;
  const mcp::util::CreateTaskResult createdTask = receiver.createTask(context, augmentation);

  mcp::jsonrpc::JsonValue inputRequests = makeElicitationInputRequests();
  inputRequests["second"] = mcp::jsonrpc::JsonValue::object();
  inputRequests["second"]["method"] = "elicitation/create";
  inputRequests["second"]["params"] = mcp::jsonrpc::JsonValue::object();
  static_cast<void>(receiver.requestTaskInput(context, createdTask.task.taskId, inputRequests));

  // Partial: answer only "name", leave "second" outstanding; unknown key
  // "ghost" is ignored.
  mcp::jsonrpc::Request partialUpdate = makeModernTaskRequest("tasks/update", 1, createdTask.task.taskId);
  (*partialUpdate.params)["inputResponses"] = mcp::jsonrpc::JsonValue::object();
  (*partialUpdate.params)["inputResponses"]["name"] = mcp::jsonrpc::JsonValue::object();
  (*partialUpdate.params)["inputResponses"]["name"]["action"] = "accept";
  (*partialUpdate.params)["inputResponses"]["ghost"] = mcp::jsonrpc::JsonValue::object();

  const mcp::jsonrpc::Response partialResponse = receiver.handleTasksUpdateRequest(context, partialUpdate);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(partialResponse));
  const auto &partialSuccess = std::get<mcp::jsonrpc::SuccessResponse>(partialResponse).result;
  REQUIRE(partialSuccess["resultType"].as<std::string_view>() == mcp::util::kTaskResultTypeComplete);

  // The task must still be input_required with "second" outstanding.
  const mcp::util::TaskRecordResult stillAwaiting = store->getTask(createdTask.task.taskId, std::nullopt);
  REQUIRE(stillAwaiting.task.status == mcp::util::TaskStatus::kInputRequired);
  REQUIRE(stillAwaiting.task.inputRequests.has_value());
  REQUIRE_FALSE(stillAwaiting.task.inputRequests->contains("name"));
  REQUIRE(stillAwaiting.task.inputRequests->contains("second"));

  // Completing the remaining key satisfies the task. The value of an
  // outstanding key must be an InputResponse (here an ElicitResult).
  mcp::jsonrpc::Request finishUpdate = makeModernTaskRequest("tasks/update", 2, createdTask.task.taskId);
  (*finishUpdate.params)["inputResponses"] = mcp::jsonrpc::JsonValue::object();
  (*finishUpdate.params)["inputResponses"]["second"] = mcp::jsonrpc::JsonValue::object();
  (*finishUpdate.params)["inputResponses"]["second"]["action"] = "decline";
  static_cast<void>(receiver.handleTasksUpdateRequest(context, finishUpdate));

  const mcp::util::TaskRecordResult satisfied = store->getTask(createdTask.task.taskId, std::nullopt);
  REQUIRE(satisfied.task.status == mcp::util::TaskStatus::kInputRequired);
  if (satisfied.task.inputRequests.has_value())
  {
    REQUIRE(satisfied.task.inputRequests->empty());
  }
}

TEST_CASE("Modern tasks/cancel acknowledges with an empty result", "[tasks][modern][cancel]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store);
  mcp::jsonrpc::RequestContext context;

  mcp::util::TaskAugmentationRequest augmentation;
  augmentation.requested = true;
  const mcp::util::CreateTaskResult createdTask = receiver.createTask(context, augmentation);

  const mcp::jsonrpc::Response cancelResponse = receiver.handleTasksCancelRequestModern(context, makeModernTaskRequest("tasks/cancel", 1, createdTask.task.taskId));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(cancelResponse));
  const auto &cancelSuccess = std::get<mcp::jsonrpc::SuccessResponse>(cancelResponse).result;
  REQUIRE(cancelSuccess["resultType"].as<std::string_view>() == mcp::util::kTaskResultTypeComplete);
  REQUIRE_FALSE(cancelSuccess.contains("taskId"));

  // The task itself is cancelled and observable via tasks/get.
  const mcp::jsonrpc::Response getResponse = receiver.handleTasksGetRequestModern(context, makeModernTaskRequest("tasks/get", 2, createdTask.task.taskId));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(getResponse));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(getResponse).result["status"].as<std::string_view>() == "cancelled");

  // Cancelling an unknown task returns -32602.
  assertInvalidParams(receiver.handleTasksCancelRequestModern(context, makeModernTaskRequest("tasks/cancel", 3, "missing")));

  // Without the declaration the gate rejects the request.
  assertMissingTaskExtensionCapability(receiver.handleTasksCancelRequestModern(context, makeTaskRequest("tasks/cancel", 4, createdTask.task.taskId)));
}

TEST_CASE("Modern detailed task serialization round-trips and preserves opaque fields", "[tasks][modern][serialization]")
{
  auto store = std::make_shared<mcp::util::InMemoryTaskStore>();
  mcp::util::TaskReceiver receiver(store);
  mcp::jsonrpc::RequestContext context;

  mcp::util::TaskAugmentationRequest augmentation;
  augmentation.requested = true;
  augmentation.ttlProvided = true;
  augmentation.ttl = 30000;
  const mcp::util::CreateTaskResult createdTask = receiver.createTask(context, augmentation);

  const mcp::jsonrpc::JsonValue encoded = mcp::util::detailedTaskToJson(createdTask.task);
  REQUIRE(encoded["ttlMs"].as<std::int64_t>() == 30000);
  // The receiver applies its default poll interval (kDefaultTaskPollIntervalMs)
  // at creation, so pollIntervalMs is present and round-trips.
  REQUIRE(encoded["pollIntervalMs"].as<std::int64_t>() == mcp::util::kDefaultTaskPollIntervalMs);

  const std::optional<mcp::util::Task> decoded = mcp::util::parseDetailedTask(encoded);
  REQUIRE(decoded.has_value());
  REQUIRE(decoded->taskId == createdTask.task.taskId);
  REQUIRE(decoded->status == mcp::util::TaskStatus::kWorking);
  REQUIRE(decoded->ttl.has_value());
  REQUIRE(*decoded->ttl == 30000);
  REQUIRE(decoded->pollInterval.has_value());
  REQUIRE(*decoded->pollInterval == mcp::util::kDefaultTaskPollIntervalMs);

  // A task with no TTL encodes ttlMs as null and round-trips to no TTL.
  mcp::util::TaskAugmentationRequest noTtlAugmentation;
  noTtlAugmentation.requested = true;
  const mcp::util::CreateTaskResult noTtlTask = receiver.createTask(context, noTtlAugmentation);
  const mcp::jsonrpc::JsonValue noTtlEncoded = mcp::util::detailedTaskToJson(noTtlTask.task);
  REQUIRE(noTtlEncoded["ttlMs"].is_null());

  const std::optional<mcp::util::Task> noTtlDecoded = mcp::util::parseDetailedTask(noTtlEncoded);
  REQUIRE(noTtlDecoded.has_value());
  REQUIRE_FALSE(noTtlDecoded->ttl.has_value());

  // Legacy serialization keeps the 2025-11-25 field names and never leaks
  // modern payloads.
  const mcp::jsonrpc::JsonValue legacyJson = mcp::util::taskToJson(createdTask.task);
  REQUIRE(legacyJson.contains("ttl"));
  REQUIRE(legacyJson["ttl"].as<std::int64_t>() == 30000);
  REQUIRE_FALSE(legacyJson.contains("ttlMs"));
  REQUIRE_FALSE(legacyJson.contains("pollIntervalMs"));
  REQUIRE_FALSE(legacyJson.contains("resultType"));
}

TEST_CASE("makeTasksExtensionSettings declares the tasks extension with no settings", "[tasks][modern][capability]")
{
  const mcp::sdk::ExtensionsMap settings = mcp::util::makeTasksExtensionSettings();
  REQUIRE(settings.size() == 1);
  REQUIRE(settings.count(std::string(mcp::util::kTasksExtensionId)) == 1);
  REQUIRE(settings.at(std::string(mcp::util::kTasksExtensionId)).is_object());
  REQUIRE(settings.at(std::string(mcp::util::kTasksExtensionId)).empty());
}

TEST_CASE("TaskReceiver never delivers an older task state after a newer mutation has been notified", "[tasks][notifications][TSK-N-464]")
{
  // Gated store wrapper pauses updateTaskStatus AFTER the store mutation so a
  // concurrent completion (and subsequent TTL expiry) notifies first; when the
  // delayed status update then enters notifyStatusObserver, the older
  // input_required state must NOT be delivered after completed.
  struct StaleRaceStore final : public mcp::util::TaskStore
  {
    explicit StaleRaceStore(std::shared_ptr<mcp::util::InMemoryTaskStore> innerIn)
      : inner(std::move(innerIn))
    {
    }

    auto createTask(mcp::util::TaskCreateOptions options) -> mcp::util::TaskRecordResult override { return inner->createTask(std::move(options)); }
    auto getTask(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override { return inner->getTask(taskId, authContext); }
    auto listTasks(const std::optional<std::string> &authContext) -> std::vector<mcp::util::Task> override { return inner->listTasks(authContext); }
    auto updateTaskStatus(std::string_view taskId, mcp::util::TaskStatus status, std::optional<std::string> statusMessage, const std::optional<std::string> &authContext)
      -> mcp::util::TaskRecordResult override
    {
      mcp::util::TaskRecordResult res = inner->updateTaskStatus(taskId, status, std::move(statusMessage), authContext);
      if (pauseStatusUpdate && status == mcp::util::TaskStatus::kInputRequired)
      {
        statusMutated.set_value();
        static_cast<void>(releaseStatusFuture.wait_for(std::chrono::seconds {10}));
      }
      return res;
    }
    auto setTaskResult(std::string_view taskId,
                       mcp::util::TaskStatus terminalStatus,
                       std::optional<std::string> statusMessage,
                       mcp::jsonrpc::JsonValue result,
                       const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      return inner->setTaskResult(taskId, terminalStatus, std::move(statusMessage), std::move(result), authContext);
    }
    auto setTaskError(std::string_view taskId,
                      mcp::util::TaskStatus terminalStatus,
                      std::optional<std::string> statusMessage,
                      mcp::JsonRpcError error,
                      const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      return inner->setTaskError(taskId, terminalStatus, std::move(statusMessage), std::move(error), authContext);
    }
    auto cancelTask(std::string_view taskId, std::optional<std::string> statusMessage, mcp::JsonRpcError cancellationError, const std::optional<std::string> &authContext)
      -> mcp::util::TaskRecordResult override
    {
      return inner->cancelTask(taskId, std::move(statusMessage), std::move(cancellationError), authContext);
    }
    auto waitForTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskTerminalResult override
    {
      return inner->waitForTaskTerminal(taskId, authContext);
    }

    auto release() -> void
    {
      std::call_once(releaseOnce, [this]() -> void { releaseStatus.set_value(); });
    }

    std::shared_ptr<mcp::util::InMemoryTaskStore> inner;
    bool pauseStatusUpdate = true;
    std::promise<void> statusMutated;
    std::promise<void> releaseStatus;
    std::shared_future<void> releaseStatusFuture = releaseStatus.get_future().share();
    std::once_flag releaseOnce;
  };

  std::mutex clockMutex;
  auto currentTime = std::chrono::system_clock::time_point {std::chrono::seconds {1785232800}};
  mcp::util::InMemoryTaskStoreOptions storeOptions;
  storeOptions.clock = [&clockMutex, &currentTime]() -> std::chrono::system_clock::time_point
  {
    const std::scoped_lock lock(clockMutex);
    return currentTime;
  };

  auto innerStore = std::make_shared<mcp::util::InMemoryTaskStore>(std::move(storeOptions));
  auto store = std::make_shared<StaleRaceStore>(innerStore);
  struct ReleaseGuard
  {
    std::shared_ptr<StaleRaceStore> store;
    ~ReleaseGuard() { store->release(); }
  } guard {store};

  mcp::util::TaskReceiver receiver(store);

  std::mutex observedMutex;
  std::vector<mcp::util::TaskStatus> observedStatuses;
  receiver.setStatusObserver(
    [&observedMutex, &observedStatuses](const mcp::jsonrpc::RequestContext &, const mcp::util::Task &task) -> void
    {
      const std::scoped_lock lock(observedMutex);
      observedStatuses.push_back(task.status);
    });

  mcp::jsonrpc::RequestContext context;
  mcp::util::TaskCreateOptions createOptions;
  createOptions.ttl = 500;
  const mcp::util::CreateTaskResult created = receiver.createTask(context, std::move(createOptions));
  const std::string taskId = created.task.taskId;

  // Thread A mutates to input_required, then pauses before notifyStatusObserver.
  std::future<mcp::util::TaskRecordResult> staleUpdateFuture =
    std::async(std::launch::async,
               [&receiver, context, taskId]() -> mcp::util::TaskRecordResult
               { return receiver.updateTaskStatus(context, taskId, mcp::util::TaskStatus::kInputRequired, std::string("need input")); });

  REQUIRE(store->statusMutated.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);

  // Thread B completes the task and notifies completed within the same clock second.
  mcp::jsonrpc::SuccessResponse doneResponse;
  doneResponse.id = std::int64_t {1};
  doneResponse.result = mcp::jsonrpc::JsonValue::object();
  const mcp::util::TaskRecordResult completed = receiver.completeTaskWithResponse(context, taskId, mcp::jsonrpc::Response {doneResponse});
  REQUIRE(completed.error == mcp::util::TaskStoreError::kNone);

  // Expire the completed task so getTask in the delayed notifyStatusObserver returns kNotFound
  // and must rely on the revision rather than falling back blindly to the stale result.
  {
    const std::scoped_lock lock(clockMutex);
    currentTime += std::chrono::seconds {2};
  }

  store->release();
  REQUIRE(staleUpdateFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
  static_cast<void>(staleUpdateFuture.get());

  const std::scoped_lock lock(observedMutex);
  REQUIRE(observedStatuses == std::vector<mcp::util::TaskStatus> {mcp::util::TaskStatus::kCompleted});
}

TEST_CASE("TaskReceiver never emits a stale non-terminal state after terminal notification when store leaves revision at zero", "[tasks][notifications][TSK-N-788]")
{
  struct ZeroRevisionRaceStore final : public mcp::util::TaskStore
  {
    explicit ZeroRevisionRaceStore(std::shared_ptr<mcp::util::InMemoryTaskStore> innerIn)
      : inner(std::move(innerIn))
    {
    }

    static auto clearRevision(mcp::util::TaskRecordResult result) -> mcp::util::TaskRecordResult
    {
      result.revision = 0;
      return result;
    }

    auto createTask(mcp::util::TaskCreateOptions options) -> mcp::util::TaskRecordResult override { return clearRevision(inner->createTask(std::move(options))); }
    auto getTask(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      return clearRevision(inner->getTask(taskId, authContext));
    }
    auto listTasks(const std::optional<std::string> &authContext) -> std::vector<mcp::util::Task> override { return inner->listTasks(authContext); }
    auto updateTaskStatus(std::string_view taskId, mcp::util::TaskStatus status, std::optional<std::string> statusMessage, const std::optional<std::string> &authContext)
      -> mcp::util::TaskRecordResult override
    {
      mcp::util::TaskRecordResult res = clearRevision(inner->updateTaskStatus(taskId, status, std::move(statusMessage), authContext));
      if (status == mcp::util::TaskStatus::kInputRequired)
      {
        statusMutated.set_value();
        static_cast<void>(releaseStatusFuture.wait_for(std::chrono::seconds {10}));
      }
      return res;
    }
    auto setTaskResult(std::string_view taskId,
                       mcp::util::TaskStatus terminalStatus,
                       std::optional<std::string> statusMessage,
                       mcp::jsonrpc::JsonValue result,
                       const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      return clearRevision(inner->setTaskResult(taskId, terminalStatus, std::move(statusMessage), std::move(result), authContext));
    }
    auto setTaskError(std::string_view taskId,
                      mcp::util::TaskStatus terminalStatus,
                      std::optional<std::string> statusMessage,
                      mcp::JsonRpcError error,
                      const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      return clearRevision(inner->setTaskError(taskId, terminalStatus, std::move(statusMessage), std::move(error), authContext));
    }
    auto cancelTask(std::string_view taskId, std::optional<std::string> statusMessage, mcp::JsonRpcError cancellationError, const std::optional<std::string> &authContext)
      -> mcp::util::TaskRecordResult override
    {
      return clearRevision(inner->cancelTask(taskId, std::move(statusMessage), std::move(cancellationError), authContext));
    }
    auto waitForTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskTerminalResult override
    {
      return inner->waitForTaskTerminal(taskId, authContext);
    }

    auto release() -> void
    {
      std::call_once(releaseOnce, [this]() -> void { releaseStatus.set_value(); });
    }

    std::shared_ptr<mcp::util::InMemoryTaskStore> inner;
    std::promise<void> statusMutated;
    std::promise<void> releaseStatus;
    std::shared_future<void> releaseStatusFuture = releaseStatus.get_future().share();
    std::once_flag releaseOnce;
  };

  std::mutex clockMutex;
  auto currentTime = std::chrono::system_clock::time_point {std::chrono::seconds {1785232800}};
  mcp::util::InMemoryTaskStoreOptions storeOptions;
  storeOptions.clock = [&clockMutex, &currentTime]() -> std::chrono::system_clock::time_point
  {
    const std::scoped_lock lock(clockMutex);
    return currentTime;
  };

  auto innerStore = std::make_shared<mcp::util::InMemoryTaskStore>(std::move(storeOptions));
  auto store = std::make_shared<ZeroRevisionRaceStore>(innerStore);
  struct ReleaseGuard
  {
    std::shared_ptr<ZeroRevisionRaceStore> store;
    ~ReleaseGuard() { store->release(); }
  } guard {store};

  mcp::util::TaskReceiver receiver(store);

  std::mutex observedMutex;
  std::vector<mcp::util::TaskStatus> observedStatuses;
  receiver.setStatusObserver(
    [&observedMutex, &observedStatuses](const mcp::jsonrpc::RequestContext &, const mcp::util::Task &task) -> void
    {
      const std::scoped_lock lock(observedMutex);
      observedStatuses.push_back(task.status);
    });

  mcp::jsonrpc::RequestContext context;
  mcp::util::TaskCreateOptions createOptions;
  createOptions.ttl = 500;
  const mcp::util::CreateTaskResult created = receiver.createTask(context, std::move(createOptions));
  const std::string taskId = created.task.taskId;

  std::future<mcp::util::TaskRecordResult> staleUpdateFuture =
    std::async(std::launch::async,
               [&receiver, context, taskId]() -> mcp::util::TaskRecordResult
               { return receiver.updateTaskStatus(context, taskId, mcp::util::TaskStatus::kInputRequired, std::string("need input")); });

  REQUIRE(store->statusMutated.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);

  mcp::jsonrpc::SuccessResponse doneResponse;
  doneResponse.id = std::int64_t {1};
  doneResponse.result = mcp::jsonrpc::JsonValue::object();
  const mcp::util::TaskRecordResult completed = receiver.completeTaskWithResponse(context, taskId, mcp::jsonrpc::Response {doneResponse});
  REQUIRE(completed.error == mcp::util::TaskStoreError::kNone);

  {
    const std::scoped_lock lock(clockMutex);
    currentTime += std::chrono::seconds {2};
  }

  store->release();
  REQUIRE(staleUpdateFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
  static_cast<void>(staleUpdateFuture.get());

  const std::scoped_lock lock(observedMutex);
  REQUIRE(observedStatuses == std::vector<mcp::util::TaskStatus> {mcp::util::TaskStatus::kCompleted});
}
